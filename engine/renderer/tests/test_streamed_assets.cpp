// A streamed world's chunk assets (manual 15, "Streamed chunk assets"): finished beside the frames, handed over in the time a frame has left,
// freed once no chunk names them, and never an asset the caller bound.
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "../../rhi/tests/forwarding_device.hpp"
#include "scenes/light_functions_scene.hpp"
#include "../src/material_steps.hpp"
#include "../src/load_heads.hpp"
#include "../src/loader_threads.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/extract.hpp"
#include "jage/scene/ecs_bridge.hpp"
#include "free_memory.hpp"
#include "mesh_census.hpp"
#include "jage/assets/assets.hpp"
#include "jage/assets/hlod.hpp"
#include "jage/assets/image.hpp"
#include "jage/assets/model.hpp"
#include "jage/assets/model_material.hpp"
#include "jage/assets/texture.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/core/profiler.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/physics/physics.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/renderer/derived_textures.hpp"
#include "jage/renderer/environment.hpp"
#include "jage/renderer/impostor.hpp"
#include "jage/renderer/light_functions.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/runtime_texture.hpp"
#include "jage/renderer/streamed_assets.hpp"
#include "jage/renderer/tool_textures.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/streaming/builder.hpp"
#include "jage/streaming/client_package.hpp"
#include "jage/streaming/index.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/asset_users.hpp"
#include "jage/scene/components.hpp"
#include "jage/core/hash.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/synthetic.hpp"
#include "jage/scene/transform.hpp"
#include "jage/schema/schema.hpp"
#include "jage/shadergraph/library.hpp"
#include "jage/shadergraph/material.hpp"
#include "jage/shadergraph/tools.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"
#include "texture_texels.hpp"

namespace rn = jage::renderer;
namespace sc = jage::scene;

namespace {

// A device whose copy queue does what the test says for every thread but the one that made it.
class CopyQueueDevice final : public jage::rhi::testing::ForwardingDevice {
public:
    CopyQueueDevice(std::unique_ptr<jage::rhi::Device> inner, jage::rhi::Capabilities caps) : ForwardingDevice(std::move(inner), "copy-queue"), caps_(std::move(caps)) {}
    const jage::rhi::Capabilities& capabilities() const noexcept override { return caps_; }
    // The same as a card with memory of its own, so meshes are copied too.
    [[nodiscard]] static std::unique_ptr<jage::rhi::Device> wrap_card(std::unique_ptr<jage::rhi::Device> inner) {
        jage::rhi::Capabilities caps = inner->capabilities();
        caps.unified_memory = false;
        return std::make_unique<CopyQueueDevice>(std::move(inner), std::move(caps));
    }
    bool try_submit(jage::rhi::QueueType q, std::span<jage::rhi::CommandList* const> lists, std::uint64_t& value) override {
        const bool loads = q == jage::rhi::QueueType::Copy && std::this_thread::get_id() != owner_;
        if (!loads || (!gone.load() && !refuse_one())) return ForwardingDevice::try_submit(q, lists, value);
        value = submitted_value(q);
        return false;
    }
    jage::rhi::SubmitState submit_state(jage::rhi::QueueType q, std::uint64_t v) const noexcept override {
        if (q == jage::rhi::QueueType::Copy && gone.load()) return jage::rhi::SubmitState::Failed;
        return q == jage::rhi::QueueType::Copy && hold.load() && v > waited_.load() ? jage::rhi::SubmitState::Pending : ForwardingDevice::submit_state(q, v);
    }
    void wait(jage::rhi::QueueType q, std::uint64_t v) override {
        ForwardingDevice::wait(q, v);
        if (q == jage::rhi::QueueType::Copy && std::this_thread::get_id() == owner_ && step) waited_.store(std::max(waited_.load(), v));
    }
    std::string lost_reason() const override { return gone.load() ? "gone" : ForwardingDevice::lost_reason(); }
    [[nodiscard]] static std::unique_ptr<jage::rhi::Device> wrap(std::unique_ptr<jage::rhi::Device> inner) {
        jage::rhi::Capabilities caps = inner->capabilities();
        return std::make_unique<CopyQueueDevice>(std::move(inner), std::move(caps));
    }
    std::atomic<std::uint32_t> refuse{0};  // so many submits
    std::atomic<bool> hold{false};         // no copy ends
    bool step = false;                     // the owner's: with `hold`, a copy ends once the owner waits for it
    std::atomic<bool> gone{false};         // the loaders find the device lost

private:
    // Takes one off with any number of loaders at once.
    [[nodiscard]] bool refuse_one() {
        std::uint32_t left = refuse.load();
        while (left != 0 && !refuse.compare_exchange_weak(left, left - 1)) {}
        return left != 0;
    }
    const std::thread::id owner_ = std::this_thread::get_id();
    std::atomic<std::uint64_t> waited_{0};
    jage::rhi::Capabilities caps_;
};
using WrapDevice = std::unique_ptr<jage::rhi::Device> (*)(std::unique_ptr<jage::rhi::Device>);

struct Env {
    jage::test::TempDir folder_dir{"streamed-assets", false};
    std::unique_ptr<jage::rhi::Device> device;
    std::unique_ptr<rn::Renderer> renderer;
    sc::Project project;
    sc::WorldReport report;
    explicit Env(bool flight = false, const std::string& texture = {}, bool mixed = false, WrapDevice wrap = nullptr) {
        device = jage::test::try_create_native_device("renderer-streamed-assets-tests", true);
        if (!device) return;
        if (wrap != nullptr) device = wrap(std::move(device));
        if (!jage::jobs::started()) jage::jobs::start();
        renderer = std::make_unique<rn::Renderer>(*device);
        std::string error;
        if (!renderer->init(error)) { std::printf("    %s\n", error.c_str()); renderer.reset(); return; }
        jage::physics::link_physics_components();
        // a 2 x 2 world with a palette of two models and two images, each copied twice
        const std::string& folder = folder_dir.path();
        sc::WorldSpec spec;
        spec.count_x = spec.count_z = 2;
        spec.cell = 64;
        spec.entities = sc::Distribution{20, 20, 20, 20, 61};
        spec.colliders = sc::Distribution{10, 10, 10, 10, 31};
        spec.render = {std::string(JAGE_ASSET_FIXTURES) + "/model/scene.glb", std::string(JAGE_ASSET_FIXTURES) + "/model/meshopt_plain.glb",
                       std::string(JAGE_ASSET_FIXTURES) + "/model/crate_albedo.png", std::string(JAGE_ASSET_FIXTURES) + "/gray.png"};
        if (flight) {
            spec.count_x = spec.count_z = 8;
            spec.entities = sc::Distribution{4, 12, 20, 20, 400};
            spec.colliders = sc::Distribution{2, 6, 10, 10, 200};
            spec.render = {spec.render[0], spec.render[2]};
        }
        spec.render_copies = 2;
        if (mixed) {
            spec.render = {spec.render[0], std::string(JAGE_SOURCE_ROOT) + "/engine/animation/tests/fixtures/adventurer.glb",
                           std::string(JAGE_SOURCE_ROOT) + "/engine/platform/icon/png/jage-1024.png", spec.render[2]};
            spec.render_copies = 48;
        } else if (!texture.empty()) {
            spec.render = {spec.render[1], texture};
            spec.render_copies = 48;
        }
        { const bool held = sc::generate_synthetic_world(folder, spec, report, error); JAGE_CHECK(held); if (!held) { std::printf("    generate: %s\n", error.c_str()); renderer.reset(); return; } }
        // the importers are the CLI's
        jage::platform::ProcessResult res;
        const std::string_view scan[] = {"assets", "scan", "--project", folder};
        JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, scan, res));
        { const bool held = project.open(folder, error); JAGE_CHECK(held); if (!held) renderer.reset(); }
    }
    [[nodiscard]] bool ok() const { return renderer != nullptr; }
    std::vector<std::uint64_t> ids() const {
        std::vector<std::uint64_t> v(report.meshes.begin(), report.meshes.end());
        v.insert(v.end(), report.materials.begin(), report.materials.end());
        return v;
    }
    // upload steps until the chunk is ready; each step's bytes into `steps`
    void drain(rn::StreamedAssets& sa, std::uint32_t chunk, const rn::FrameTime& time, std::vector<std::uint64_t>& steps) const {
        const std::int64_t t0 = jage::platform::monotonic_ns();
        while (!sa.ready(chunk) && jage::platform::monotonic_ns() - t0 < 30'000'000'000LL) {
            sa.upload(time);
            steps.push_back(sa.counters().frame_bytes);
            jage::platform::sleep_ns(200'000);
        }
        JAGE_CHECK(sa.ready(chunk));
    }
};


// As a built game does with the list of its build (Renderer::set_listed_forms).
void take_forms(rn::Renderer& renderer, std::span<const std::uint8_t> list) {
    std::vector<std::string> features;
    JAGE_CHECK(jage::rhi::pipeline_list_features(list, features));
    renderer.set_listed_forms(features);
}

}  // namespace

JAGE_TEST(streamedassets, a_chunk_is_ready_once_every_asset_has_arrived_however_little_time_a_step_has) {
    Env env;
    if (!jage::test::require_graphics_device(env.ok(), "streamed assets")) return;
    rn::StreamedAssets sa(*env.renderer, env.project);
    std::string error;
    JAGE_CHECK(sa.start(error));
    const std::vector<std::uint64_t> ids = env.ids();
    sa.want(1, ids);
    // a step without time takes one asset
    std::vector<std::uint64_t> steps;
    env.drain(sa, 1, {.left_ns = 0}, steps);
    JAGE_CHECK(steps.size() >= ids.size());
    const rn::StreamedAssetCounters c = sa.counters();
    JAGE_CHECK((c.bound) == (ids.size()));
    JAGE_CHECK(sa.bound_count() == c.bound);
    JAGE_CHECK((c.failed) == (std::uint64_t{0}));
    JAGE_CHECK((c.in_flight) == (0u));
    for (const std::uint64_t id : env.report.meshes) JAGE_CHECK(env.renderer->streamed_asset(id) && env.renderer->bound_mesh(id) != 0);
    for (const std::uint64_t id : env.report.materials) JAGE_CHECK(env.renderer->streamed_asset(id));
    std::size_t uploading = 0;
    for (const std::uint64_t b : steps) uploading += b != 0 ? 1u : 0u;
    std::printf("    %zu steps, %zu of them with bytes of the frame's\n", steps.size(), uploading);
    // every mesh and every texture came from the loader threads, or went in a step of its own
    const bool loaders = env.device->capabilities().binding != jage::rhi::BindingModel::TextureSlots;
    JAGE_CHECK(loaders ? uploading == 0 : uploading >= env.report.meshes.size());
    JAGE_CHECK((c.frame_bytes_peak) == (*std::max_element(steps.begin(), steps.end())));
    // one with all the time takes what is there
    rn::StreamedAssets wide(*env.renderer, env.project);
    JAGE_CHECK(wide.start(error));
    sa.release(1);
    sa.upload({.left_ns = 0});
    wide.want(2, ids);
    std::vector<std::uint64_t> wide_steps;
    env.drain(wide, 2, {}, wide_steps);
    JAGE_CHECK(!loaders || *std::max_element(wide_steps.begin(), wide_steps.end()) == 0);
}

namespace {
struct SlowDerivations {
    explicit SlowDerivations(std::int64_t ns) { rn::StreamedAssets::slow_derivations(ns); }
    ~SlowDerivations() { rn::StreamedAssets::slow_derivations(0); }
    SlowDerivations(const SlowDerivations&) = delete;
    SlowDerivations& operator=(const SlowDerivations&) = delete;
};

// Hills of 3200 triangles as models of the project, each another, so none finds its levels in the cache.
std::vector<std::uint64_t> add_hills(const Env& env, int count) {
    constexpr int kSide = 40;
    for (int h = 0; h < count; ++h) {
        std::string obj = "o hill\n";
        char line[96];
        for (int y = 0; y <= kSide; ++y) for (int x = 0; x <= kSide; ++x) {
            const double high = 0.4 * std::sin(x * 0.31 + h) + 0.05 * std::sin(y * 1.7);
            std::snprintf(line, sizeof line, "v %.4f %.4f %.4f\n", x * 0.25, high, y * 0.25);
            obj += line;
        }
        for (int y = 0; y < kSide; ++y) for (int x = 0; x < kSide; ++x) {
            const int a = y * (kSide + 1) + x + 1, b = a + kSide + 1;
            std::snprintf(line, sizeof line, "f %d %d %d\nf %d %d %d\n", a, b, a + 1, a + 1, b, b + 1);
            obj += line;
        }
        JAGE_CHECK(jage::platform::write_file(env.folder_dir.path() + "/assets/hill" + std::to_string(h) + ".obj", std::span(reinterpret_cast<const std::uint8_t*>(obj.data()), obj.size())));
    }
    jage::platform::ProcessResult res;
    const std::string_view scan[] = {"assets", "scan", "--project", env.folder_dir.path()};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, scan, res));
    jage::assets::Database db(env.folder_dir.path());
    JAGE_CHECK(db.open());
    std::vector<std::uint64_t> ids;
    for (int h = 0; h < count; ++h) {
        const jage::assets::ManifestEntry* e = db.manifest().find_path("hill" + std::to_string(h) + ".obj");
        ids.push_back(e != nullptr ? e->id.value : 0);
        JAGE_CHECK(ids.back() != 0);
    }
    return ids;
}

struct Level { float fraction = 0; std::vector<float> positions; std::vector<std::uint32_t> indices; bool operator==(const Level&) const = default; };
std::vector<Level> levels_of(rn::Renderer& r, std::uint64_t mesh) {
    std::vector<Level> out;
    const std::uint32_t index = r.bound_mesh(mesh);
    const rn::GpuMesh* m = r.meshes().mesh(index);
    for (std::uint32_t l = 0; m != nullptr && l < m->lods.size(); ++l) {
        out.emplace_back().fraction = m->lods[l].screen_fraction;
        JAGE_CHECK(r.meshes().read_lod_triangles(index, l, out.back().positions, out.back().indices, true) == rn::MeshStore::LodRead::Ready);
    }
    return out;
}

// Upload steps until no level is left to come.
void drain_levels(rn::Renderer& r, rn::StreamedAssets& sa) {
    const std::int64_t t0 = jage::platform::monotonic_ns();
    while (r.levels_left() != 0 && jage::platform::monotonic_ns() - t0 < 60'000'000'000LL) {
        sa.upload();
        jage::platform::sleep_ns(200'000);
    }
    JAGE_CHECK(r.levels_left() == 0);
}
}  // namespace

JAGE_TEST(streamedassets, a_mesh_draws_at_its_full_level_while_its_levels_are_derived) {
    Env env;
    if (!jage::test::require_graphics_device(env.ok(), "streamed assets")) return;
    const std::vector<std::uint64_t> hills = add_hills(env, 3);
    rn::Renderer& r = *env.renderer;
    r.set_levels_beside(true);
    rn::StreamedAssets sa(r, env.project);
    std::string error;
    JAGE_CHECK(sa.start(error));
    std::vector<std::uint64_t> steps;
    std::optional<SlowDerivations> slow(std::in_place, 2'000'000'000);
    // both are ready with no derivation behind them; one leaves while its levels are in the making
    sa.want(1, std::span(hills).first(1));
    sa.want(2, std::span(hills).subspan(1, 1));
    env.drain(sa, 1, {}, steps);
    env.drain(sa, 2, {}, steps);
    const std::uint32_t first = r.bound_mesh(hills[0]);
    const std::vector<Level> full = levels_of(r, hills[0]);
    std::printf("    ready with %zu level, %zu meshes wait for theirs, %llu derivations ended\n", full.size(), r.levels_left(), static_cast<unsigned long long>(sa.counters().derivations_ended));
    JAGE_CHECK(full.size() == 1 && r.levels_left() == 2 && sa.counters().derivations_ended == 0);
    slow.reset();
    sa.release(2);
    sa.upload();
    JAGE_CHECK(r.bound_mesh(hills[1]) == 0);
    const std::size_t live = r.meshes().live_count();
    drain_levels(r, sa);
    const std::vector<Level> added = levels_of(r, hills[0]);
    std::printf("    %zu levels afterwards, %llu meshes got theirs later\n", added.size(), static_cast<unsigned long long>(sa.counters().levels_added));
    JAGE_CHECK(added.size() > 2 && added[0] == full[0] && r.bound_mesh(hills[0]) == first);
    JAGE_CHECK(r.bound_mesh(hills[1]) == 0 && r.meshes().live_count() == live);
    // with a filled cache the same mesh comes with all of them at once
    sa.release(1);
    sa.upload();
    JAGE_CHECK(r.bound_mesh(hills[0]) == 0);
    sa.want(3, std::span(hills).first(1));
    env.drain(sa, 3, {}, steps);
    JAGE_CHECK(r.levels_left() == 0 && levels_of(r, hills[0]) == added);
    // a run that waits for loading waits for the levels as well
    r.set_levels_beside(false);
    sa.want(4, std::span(hills).subspan(2, 1));
    env.drain(sa, 4, {}, steps);
    JAGE_CHECK(r.levels_left() == 0 && levels_of(r, hills[2]).size() == added.size());
}

// Bug: a chunk that left had the levels of all its meshes derived, and the meshes of the next one waited behind them.
JAGE_TEST(streamedassets, a_mesh_released_before_its_turn_derives_no_levels) {
    Env env;
    if (!jage::test::require_graphics_device(env.ok(), "streamed assets")) return;
    const std::size_t most = std::max<std::size_t>(1, jage::jobs::worker_count() / 4);
    const std::vector<std::uint64_t> hills = add_hills(env, static_cast<int>(most) + 3);
    rn::Renderer& r = *env.renderer;
    r.set_levels_beside(true);
    rn::StreamedAssets sa(r, env.project);
    std::string error;
    JAGE_CHECK(sa.start(error));
    std::vector<std::uint64_t> steps;
    std::optional<SlowDerivations> slow(std::in_place, 2'000'000'000);
    sa.want(1, std::span(hills).first(hills.size() - 1));
    env.drain(sa, 1, {}, steps);
    sa.want(2, std::span(hills).last(1));
    env.drain(sa, 2, {}, steps);
    JAGE_CHECK(r.levels_left() == hills.size() && sa.counters().derivations_ended == 0);
    slow.reset();
    sa.release(1);
    drain_levels(r, sa);
    const std::uint64_t derived = sa.counters().derivations_started;
    std::printf("    %llu of %zu meshes derived their levels, %zu at a time\n", static_cast<unsigned long long>(derived), hills.size(), most);
    JAGE_CHECK(derived <= most + 1 && levels_of(r, hills.back()).size() > 2 && sa.counters().levels_added == 1 && sa.counters().levels_pending == 0);
}

JAGE_TEST(streamedassets, a_scene_bound_whole_leaves_its_levels_to_the_streamer_and_the_next_one) {
    Env env;
    if (!jage::test::require_graphics_device(env.ok(), "streamed assets")) return;
    const std::vector<std::uint64_t> hills = add_hills(env, 2);
    rn::Renderer& r = *env.renderer;
    r.set_levels_beside(true);
    sc::Document doc;
    for (const std::uint64_t id : hills) {
        char hex[17];
        std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(id));
        doc.create(hex, sc::LocalId{}).components["MeshRenderer"] = jage::core::json::Value(jage::core::json::Object{{"mesh", jage::core::json::Value(std::string(hex))}});
    }
    std::string error;
    JAGE_CHECK(rn::bind_project_assets(r, env.project, doc, error));
    JAGE_CHECK(levels_of(r, hills[0]).size() == 1 && levels_of(r, hills[1]).size() == 1 && r.levels_left() == 2);
    {
        rn::StreamedAssets ends(r, env.project);
        JAGE_CHECK(ends.start(error));
        ends.upload();
    }
    JAGE_CHECK(r.levels_left() == 2);
    rn::StreamedAssets sa(r, env.project);
    JAGE_CHECK(sa.start(error));
    drain_levels(r, sa);
    JAGE_CHECK(levels_of(r, hills[0]).size() > 2 && levels_of(r, hills[1]).size() > 2);
}

// A flat first part and a hilly second: the levels that come later hold the first back as those of a filled cache do.
JAGE_TEST(streamedassets, the_levels_of_a_mesh_in_parts_are_joined_when_they_come_later) {
    namespace a = jage::assets;
    Env env;
    if (!jage::test::require_graphics_device(env.ok(), "streamed assets")) return;
    constexpr std::uint32_t kSide = 40;
    const auto sheet = [](float high) {
        a::MeshPrimitive p;
        for (std::uint32_t y = 0; y <= kSide; ++y) for (std::uint32_t x = 0; x <= kSide; ++x) {
            p.positions.push_back({static_cast<float>(x) * 0.25f, high * std::sin(static_cast<float>(x) * 0.31f) * std::cos(static_cast<float>(y) * 0.37f), static_cast<float>(y) * 0.25f});
            p.normals.push_back({0, 1, 0});
        }
        for (std::uint32_t y = 0; y < kSide; ++y) for (std::uint32_t x = 0; x < kSide; ++x) {
            const std::uint32_t c = y * (kSide + 1) + x, d = c + kSide + 1;
            p.indices.insert(p.indices.end(), {c, d, c + 1, c + 1, d, d + 1});
        }
        p.bounds_min = {0, -high, 0};
        p.bounds_max = {10, high, 10};
        return p;
    };
    a::Model model;
    model.meshes = {a::MeshData{"Pair", {sheet(0), sheet(4)}}, a::MeshData{"Flat", {sheet(0)}}};
    a::NodeData pair, flat;
    pair.name = "Pair";
    pair.mesh = 0;
    flat.name = "Flat";
    flat.mesh = 1;
    model.nodes = {pair, flat};
    model.roots = {0, 1};
    const std::string folder(env.project.folder());
    JAGE_CHECK(jage::platform::write_file(folder + "/assets/pair.glb", a::save_glb(model)));
    jage::platform::ProcessResult res;
    const std::string_view scan[] = {"assets", "scan", "--project", folder};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, scan, res));
    a::Database db(folder);
    JAGE_CHECK(db.open());
    const auto rec = db.find_path("pair.glb");
    JAGE_CHECK(rec != nullptr);
    if (rec == nullptr) return;
    std::vector<std::uint64_t> ids(2);
    for (const a::SubAsset& sub : rec->subassets) { if (sub.name == "mesh:Pair") ids[0] = sub.id.value; if (sub.name == "mesh:Flat") ids[1] = sub.id.value; }
    JAGE_CHECK(rn::mesh_source(db, ids[1]) == "pair.glb (mesh:Flat)");
    rn::Renderer& r = *env.renderer;
    r.set_levels_beside(true);
    rn::StreamedAssets sa(r, env.project);
    std::string error;
    JAGE_CHECK(sa.start(error));
    std::vector<std::uint64_t> steps;
    sa.want(1, ids);
    env.drain(sa, 1, {}, steps);
    drain_levels(r, sa);
    const std::vector<Level> later = levels_of(r, ids[0]), alone = levels_of(r, ids[1]);
    JAGE_CHECK(later.size() > 2 && alone.size() > 2 && sa.counters().levels_added == 2);
    if (later.size() < 2 || alone.size() < 2) return;
    std::printf("    level 1 of the flat part from %.4f of the screen alone, from %.4f beside the hills\n", static_cast<double>(alone[1].fraction), static_cast<double>(later[1].fraction));
    JAGE_CHECK(later[1].fraction < alone[1].fraction);
    sa.release(1);
    sa.upload();
    JAGE_CHECK(r.bound_mesh(ids[0]) == 0);
    sa.want(2, ids);
    env.drain(sa, 2, {}, steps);
    JAGE_CHECK(r.levels_left() == 0 && levels_of(r, ids[0]) == later);
}

namespace {
// A cloak with a skin, or with a shape and no skin: bound at its full level, then its levels come beside the frames.
void deformed_levels_come_later(bool skin_too) {
    namespace a = jage::assets;
    Env env;
    if (!jage::test::require_graphics_device(env.ok(), "streamed assets")) return;
    constexpr std::uint32_t kSide = 40;
    a::Model model;
    a::MeshPrimitive cloak;
    for (std::uint32_t y = 0; y <= kSide; ++y) for (std::uint32_t x = 0; x <= kSide; ++x) {
        cloak.positions.push_back({static_cast<float>(x) * 0.25f, 0.4f * std::sin(static_cast<float>(x) * 0.31f), static_cast<float>(y) * 0.25f});
        cloak.normals.push_back({0, 1, 0});
        if (!skin_too) continue;
        cloak.joints.insert(cloak.joints.end(), {0, 0, 0, 0});
        cloak.weights.insert(cloak.weights.end(), {1, 0, 0, 0});
    }
    for (std::uint32_t y = 0; y < kSide; ++y) for (std::uint32_t x = 0; x < kSide; ++x) {
        const std::uint32_t c = y * (kSide + 1) + x, d = c + kSide + 1;
        cloak.indices.insert(cloak.indices.end(), {c, d, c + 1, c + 1, d, d + 1});
    }
    if (!skin_too) {
        a::ShapeFrame& lift = cloak.shapes.emplace_back();
        lift.name = "Lift";
        for (std::uint32_t v = 0; v < cloak.positions.size(); ++v) lift.deltas.push_back({v, {0, 0.2f, 0}, {}, {}});
    }
    cloak.bounds_min = {0, -0.4f, 0};
    cloak.bounds_max = {10, 0.4f, 10};
    model.meshes = {a::MeshData{"Cloak", {cloak}}};
    a::NodeData root, hip, body;
    root.name = "Armature";
    root.children = {1, 2};
    hip.name = "hip";
    hip.parent = 0;
    body.name = "Body";
    body.parent = 0;
    body.mesh = 0;
    if (skin_too) body.skin = 0;
    model.nodes = {root, hip, body};
    model.roots = {0};
    a::SkinData skin;
    skin.joints = {1};
    skin.inverse_bind.resize(1);
    skin.skeleton_root = 1;
    if (skin_too) model.skins = {skin};
    const std::string folder(env.project.folder());
    JAGE_CHECK(jage::platform::write_file(folder + "/assets/cloak.glb", a::save_glb(model)));
    jage::platform::ProcessResult res;
    const std::string_view scan[] = {"assets", "scan", "--project", folder};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, scan, res));
    a::Database db(folder);
    JAGE_CHECK(db.open());
    const auto rec = db.find_path("cloak.glb");
    JAGE_CHECK(rec != nullptr);
    if (rec == nullptr) return;
    std::uint64_t mesh = 0;
    for (const a::SubAsset& sub : rec->subassets) if (sub.name == "mesh:Cloak") mesh = sub.id.value;
    rn::Renderer& r = *env.renderer;
    r.set_levels_beside(true);
    char hex[17];
    std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(mesh));
    sc::Document doc;
    for (const bool skinned : {false, true}) {
        sc::Entity& e = doc.create(skinned ? "worn" : "folded", sc::LocalId{});
        e.components["MeshRenderer"] = jage::core::json::Value(jage::core::json::Object{{"mesh", jage::core::json::Value(std::string(hex))}});
        if (skinned && skin_too) e.components["SkinnedMesh"] = jage::core::json::Value(jage::core::json::Object{});
    }
    std::string error;
    JAGE_CHECK(rn::bind_project_assets(r, env.project, doc, error));
    if (!error.empty()) std::printf("    %s\n", error.c_str());
    const std::uint64_t part = rn::mesh_part_key(mesh, 0);
    const std::size_t first = r.skin_levels(part);
    rn::StreamedAssets sa(r, env.project);
    JAGE_CHECK(sa.start(error));
    drain_levels(r, sa);
    std::printf("    the %s deforms %zu level first, %zu of %zu later\n", skin_too ? "skin" : "shape", first, r.skin_levels(part), levels_of(r, mesh).size());
    JAGE_CHECK(r.has_skin(part) == skin_too);
    JAGE_CHECK(first == 1 && levels_of(r, mesh).size() > 2 && r.skin_levels(part) == levels_of(r, mesh).size());
}
}  // namespace

// Bug: a mesh drawn plain and skinned was wanted twice, and the skin kept the one level the second want bound it with.
JAGE_TEST(streamedassets, a_skin_deforms_the_levels_that_come_after_it) { deformed_levels_come_later(true); }
// Bug: only a skin took the late levels, so a mesh with shapes and no skin drew its full level at every distance while a weight was on.
JAGE_TEST(streamedassets, shapes_without_a_skin_deform_the_levels_that_come_after_them) { deformed_levels_come_later(false); }

namespace {
// A folder answered from disk that counts how often each of its files is read, and lets no read through while it is shut.
class CountedFolder final : public jage::platform::MountedTree {
public:
    explicit CountedFolder(std::string root) : root_(std::move(root)) {}
    bool read(std::string_view relative, std::vector<std::uint8_t>& out) const override {
        reads_.fetch_add(1);
        while (shut_.load()) jage::platform::sleep_ns(1'000'000);
        return jage::platform::read_disk_file(jage::platform::join(root_, relative), out);
    }
    bool stat(std::string_view relative, jage::platform::FileInfo& out) const override { return jage::platform::stat_beneath(jage::platform::join(root_, relative), root_, out); }
    bool list(std::string_view relative, std::vector<jage::platform::FileInfo>& out) const override {
        return jage::platform::list_directory_beneath(jage::platform::join(root_, relative), root_, out);
    }
    [[nodiscard]] int reads() const { return reads_.load(); }
    void shut(bool on) { shut_.store(on); }

private:
    std::string root_;
    mutable std::atomic<int> reads_{0};
    std::atomic<bool> shut_{false};
};

// Hills, every fourth with a skin of the model's one bone, as the meshes of one file.
jage::assets::Model many_meshes(int count) {
    namespace a = jage::assets;
    constexpr std::uint32_t kSide = 24;
    a::Model model;
    a::NodeData root, hip;
    root.name = "Armature";
    root.children = {1};
    hip.name = "hip";
    hip.parent = 0;
    model.nodes = {root, hip};
    model.roots = {0};
    a::SkinData skin;
    skin.joints = {1};
    skin.inverse_bind.resize(1);
    skin.skeleton_root = 1;
    model.skins = {skin};
    for (int m = 0; m < count; ++m) {
        const bool skinned = m % 4 == 0;
        const float high = 0.3f + 0.02f * static_cast<float>(m);
        a::MeshPrimitive hill;
        for (std::uint32_t y = 0; y <= kSide; ++y) for (std::uint32_t x = 0; x <= kSide; ++x) {
            hill.positions.push_back({static_cast<float>(x) * 0.25f, high * std::sin(static_cast<float>(x) * 0.31f) * std::cos(static_cast<float>(y) * 0.37f), static_cast<float>(y) * 0.25f});
            hill.normals.push_back({0, 1, 0});
            if (!skinned) continue;
            hill.joints.insert(hill.joints.end(), {0, 0, 0, 0});
            hill.weights.insert(hill.weights.end(), {1, 0, 0, 0});
        }
        for (std::uint32_t y = 0; y < kSide; ++y) for (std::uint32_t x = 0; x < kSide; ++x) {
            const std::uint32_t c = y * (kSide + 1) + x, d = c + kSide + 1;
            hill.indices.insert(hill.indices.end(), {c, d, c + 1, c + 1, d, d + 1});
        }
        hill.bounds_min = {0, -high, 0};
        hill.bounds_max = {6, high, 6};
        model.meshes.push_back(a::MeshData{"Hill" + std::to_string(m), {hill}});
        a::NodeData body;
        body.name = "Body" + std::to_string(m);
        body.parent = 0;
        body.mesh = m;
        if (skinned) body.skin = 0;
        model.nodes[0].children.push_back(static_cast<int>(model.nodes.size()));
        model.nodes.push_back(body);
    }
    return model;
}
}  // namespace

// Bug: each mesh of a file read and parsed the whole file, once more for its skin and once more for its levels: 200 meshes, 50 s.
JAGE_TEST(streamedassets, a_model_file_is_read_once_for_all_its_meshes_their_skins_and_their_levels) {
    namespace a = jage::assets;
    Env env;
    if (!jage::test::require_graphics_device(env.ok(), "streamed assets")) return;
    const std::string folder(env.project.folder());
    JAGE_CHECK(jage::platform::write_file(folder + "/assets/all.glb", a::save_glb(many_meshes(24))));
    jage::platform::ProcessResult res;
    const std::string_view scan[] = {"assets", "scan", "--project", folder};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, scan, res));
    a::Database db(folder);
    JAGE_CHECK(db.open());
    const auto rec = db.find_path("all.glb");
    JAGE_CHECK(rec != nullptr);
    if (rec == nullptr) return;
    std::vector<std::uint64_t> ids;
    for (const a::SubAsset& sub : rec->subassets) if (sub.name.starts_with("mesh:")) ids.push_back(sub.id.value);
    JAGE_CHECK(ids.size() == 24);
    const auto files = std::make_shared<CountedFolder>(rec->intermediate_dir);
    jage::platform::mount(rec->intermediate_dir, files);
    {
        rn::Renderer& r = *env.renderer;
        r.set_levels_beside(true);
        rn::StreamedAssets sa(r, env.project);
        std::string error;
        JAGE_CHECK(sa.start(error));
        std::vector<std::uint64_t> steps;
        sa.want(1, ids);
        env.drain(sa, 1, {}, steps);
        const int bound = files->reads();
        drain_levels(r, sa);
        const int whole = files->reads();
        std::size_t skins = 0, levels = 0;
        for (const std::uint64_t id : ids) { skins += r.has_skin(rn::mesh_part_key(id, 0)) ? 1u : 0u; levels += levels_of(r, id).size() > 1 ? 1u : 0u; }
        std::printf("    24 meshes: %d reads bound them, %d with their levels; %zu skins, %zu with levels\n", bound, whole, skins, levels);
        JAGE_CHECK(bound == 1 && whole == 1 && skins == 6 && levels == 24);
        // the last one bound gives the file back, so the next load reads it again, once
        sa.release(1);
        sa.upload();
        jage::platform::sleep_ns(50'000'000);
        sa.want(2, ids);
        env.drain(sa, 2, {}, steps);
        std::printf("    a second load: %d reads more\n", files->reads() - whole);
        JAGE_CHECK(files->reads() - whole == 1);
        drain_levels(r, sa);  // a level still being made holds the file, and the scene would read none
        sa.release(2);
        sa.upload();
        // the same meshes bound whole with a scene
        const int before = files->reads();
        sc::Document doc;
        for (const std::uint64_t id : ids) {
            const std::string hex = a::AssetId{id}.str();
            sc::Entity& e = doc.create(hex, sc::LocalId{});
            e.components["MeshRenderer"] = jage::core::json::Value(jage::core::json::Object{{"mesh", jage::core::json::Value(hex)}});
            e.components["SkinnedMesh"] = jage::core::json::Value(jage::core::json::Object{});
        }
        JAGE_CHECK(rn::bind_project_assets(r, env.project, doc, error) || !error.empty());
        std::printf("    a scene: %d reads\n", files->reads() - before);
        JAGE_CHECK(files->reads() - before == 1);
    }
    jage::platform::unmount(rec->intermediate_dir);
}

// Bug: a mesh read behind a low memory warning kept its model file again until the last mesh was uploaded, which nothing asked for by then.
JAGE_TEST(streamedassets, a_read_behind_a_low_memory_warning_leaves_no_model_file_held) {
    namespace a = jage::assets;
    Env env;
    if (!jage::test::require_graphics_device(env.ok(), "streamed assets")) return;
    const std::string folder(env.project.folder());
    for (const auto& [name, meshes] : {std::pair{"first", 6}, std::pair{"second", 2}}) JAGE_CHECK(jage::platform::write_file(folder + "/assets/" + name + ".glb", a::save_glb(many_meshes(meshes))));
    jage::platform::ProcessResult res;
    const std::string_view scan[] = {"assets", "scan", "--project", folder};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, scan, res));
    a::Database db(folder);
    JAGE_CHECK(db.open());
    struct Kit { std::shared_ptr<const a::AssetRecord> record; std::shared_ptr<CountedFolder> files; std::vector<std::uint64_t> ids; } kits[2];
    for (Kit& kit : kits) {
        const auto found = db.find_path(&kit == kits ? "first.glb" : "second.glb");
        JAGE_CHECK(found != nullptr);
        if (found == nullptr) return;
        kit.record = found;
        for (const a::SubAsset& sub : found->subassets) if (sub.name.starts_with("mesh:")) kit.ids.push_back(sub.id.value);
        kit.files = std::make_shared<CountedFolder>(found->intermediate_dir);
        jage::platform::mount(found->intermediate_dir, kit.files);
    }
    JAGE_CHECK(kits[0].ids.size() == 6 && kits[1].ids.size() == 2);
    {
        rn::StreamedAssets sa(*env.renderer, env.project);
        std::string error;
        JAGE_CHECK(sa.start(error));
        const auto loaded = [&](std::size_t meshes) {
            for (const jage::test::HangDeadline deadline; sa.counters().ready < meshes && deadline.open();) jage::platform::sleep_ns(1'000'000);
            return sa.counters().ready == meshes;
        };
        // whoever asks for a file nobody holds reads it
        const auto given_back = [&](const Kit& kit) {
            const int before = kit.files->reads();
            for (const jage::test::HangDeadline deadline(10.0); kit.files->reads() == before && deadline.open(); jage::platform::sleep_ns(1'000'000)) JAGE_CHECK(a::read_model(*kit.record, error) != nullptr);
            return kit.files->reads() == before + 1;
        };
        const std::span<const std::uint64_t> first(kits[0].ids);
        sa.want(1, first.first(5));
        JAGE_CHECK(loaded(5));
        // the last mesh of the first file and the second file come behind the warning; nothing is uploaded
        rn::StreamedAssets::hold_reads(true);
        kits[1].files->shut(true);
        sa.want(2, first.last(1));
        for (const jage::test::HangDeadline deadline; sa.counters().reads_held == 0 && deadline.open();) jage::platform::sleep_ns(1'000'000);
        sa.want(3, kits[1].ids);
        const std::size_t given = sa.take_kept_models().size();
        rn::StreamedAssets::hold_reads(false);
        JAGE_CHECK(given == 1 && loaded(6));
        const bool between = given_back(kits[0]);  // the second file is still being read
        kits[1].files->shut(false);
        JAGE_CHECK(loaded(8));
        const bool after = given_back(kits[1]);
        std::printf("    %zu file given back at the warning, the first again %s while the second was read, the second %s\n", given, between ? "went" : "stayed", after ? "went" : "stayed");
        JAGE_CHECK(between && after);
        std::vector<std::uint64_t> steps;
        for (const std::uint32_t chunk : {1u, 2u, 3u}) env.drain(sa, chunk, {}, steps);
        JAGE_CHECK(sa.ready(1) && sa.ready(2) && sa.ready(3));
        // the warning is over with those reads: the next load holds its file for the levels again
        for (const std::uint32_t chunk : {1u, 2u, 3u}) sa.release(chunk);
        sa.upload();
        JAGE_CHECK(given_back(kits[0]));
        const int free = kits[0].files->reads();
        env.renderer->set_levels_beside(true);
        sa.want(4, first);
        env.drain(sa, 4, {}, steps);
        drain_levels(*env.renderer, sa);
        std::printf("    a load after it: %d read for the meshes and their levels\n", kits[0].files->reads() - free);
        JAGE_CHECK(kits[0].files->reads() == free + 1);
    }
    for (const Kit& kit : kits) jage::platform::unmount(kit.record->intermediate_dir);
}

// Bug: kits past the bound of kept files, asked for in turn, pushed each other out: two of 120 and 146 meshes were read up to 149 times.
JAGE_TEST(streamedassets, kits_larger_than_the_bound_are_read_once_each) {
    namespace a = jage::assets;
    Env env;
    if (!jage::test::require_graphics_device(env.ok(), "streamed assets")) return;
    struct Case {
        std::vector<int> meshes;       // of each kit
        bool awaited = false;          // every other kit only the renderer waits for
        bool beside = false;           // the levels come after the meshes
        int most = 1;                  // reads of one file
    };
    const Case cases[] = {{{24, 30}, false, false, 1}, {{20, 22, 26}, true, false, 1}, {{23, 29}, false, true, 2}};
    const std::string folder(env.project.folder());
    for (const Case& c : cases) for (const int n : c.meshes) {
        a::Model kit = many_meshes(n);
        for (int m = 0; m < 8; ++m) {
            kit.materials.emplace_back();
            kit.materials.back().name = "Paint" + std::to_string(m);
        }
        JAGE_CHECK(jage::platform::write_file(folder + "/assets/kit" + std::to_string(n) + ".glb", a::save_glb(kit)));
    }
    jage::platform::ProcessResult res;
    const std::string_view scan[] = {"assets", "scan", "--project", folder};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, scan, res));
    a::Database db(folder);
    JAGE_CHECK(db.open());
    rn::Renderer& r = *env.renderer;
    for (const Case& c : cases) {
        struct Kit { std::string folder; std::shared_ptr<CountedFolder> files; std::vector<std::uint64_t> ids; };
        std::vector<Kit> kits;
        std::uint64_t bytes = 0;
        std::size_t longest = 0;
        for (const int n : c.meshes) {
            const auto rec = db.find_path("kit" + std::to_string(n) + ".glb");
            JAGE_CHECK(rec != nullptr && !rec->intermediate_files.empty());
            if (rec == nullptr || rec->intermediate_files.empty()) return;
            Kit kit{rec->intermediate_dir, std::make_shared<CountedFolder>(rec->intermediate_dir), {}};
            for (const a::SubAsset& s : rec->subassets) if (s.name.starts_with("mesh:")) kit.ids.push_back(s.id.value);
            for (const a::SubAsset& s : rec->subassets) if (s.name.starts_with("material:")) kit.ids.push_back(s.id.value);
            JAGE_CHECK(kit.ids.size() == static_cast<std::size_t>(n) + 8);
            jage::platform::FileInfo info;
            JAGE_CHECK(jage::platform::stat(jage::platform::join(rec->intermediate_dir, rec->intermediate_files[0]), info));
            bytes += info.size;
            longest = std::max(longest, kit.ids.size());
            kits.push_back(std::move(kit));
        }
        for (const Kit& k : kits) jage::platform::mount(k.folder, k.files);
        // one byte too little for all of them
        rn::StreamedAssets::keep_models_to(bytes - 1);
        r.set_levels_beside(c.beside);
        {
            rn::StreamedAssets sa(r, env.project);
            std::string error;
            JAGE_CHECK(sa.start(error));
            std::vector<std::uint64_t> asked, awaited;
            for (std::size_t i = 0; i < longest; ++i) for (std::size_t k = 0; k < kits.size(); ++k)
                if (i < kits[k].ids.size()) (c.awaited && k % 2 == 1 ? awaited : asked).push_back(kits[k].ids[i]);
            sa.want(1, asked);
            sa.want_assets(awaited);
            std::vector<std::uint64_t> steps;
            env.drain(sa, 1, {}, steps);
            for (const jage::test::HangDeadline deadline; sa.assets_pending() != 0 && deadline.open();) { sa.upload(); jage::platform::sleep_ns(200'000); }
            drain_levels(r, sa);
            JAGE_CHECK(sa.assets_pending() == 0 && sa.counters().failed == 0);
        }
        rn::StreamedAssets::keep_models_to(0);
        for (const Kit& k : kits) {
            std::size_t bound = 0;
            for (const std::uint64_t id : k.ids) bound += r.asset_bound_now(id) ? 1u : 0u;
            std::printf("    %zu kits%s%s: %zu of %zu bound, the file read %d times\n", kits.size(), c.awaited ? ", every other one awaited" : "", c.beside ? ", levels after the meshes" : "",
                        bound, k.ids.size(), k.files->reads());
            JAGE_CHECK(bound == k.ids.size() && k.files->reads() <= c.most && k.files->reads() > 0);
            jage::platform::unmount(k.folder);
        }
    }
}

JAGE_TEST(streamedassets, an_asset_goes_when_no_chunk_names_it_and_the_callers_stay) {
    Env env;
    if (!jage::test::require_graphics_device(env.ok(), "streamed assets")) return;
    // the caller binds the first mesh itself, as a scene would
    sc::Document doc;
    char hex[17];
    std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(env.report.meshes[0]));
    doc.create("caller", sc::LocalId{}).components["MeshRenderer"] = jage::core::json::Value(jage::core::json::Object{{"mesh", jage::core::json::Value(std::string(hex))}});
    std::string error;
    JAGE_CHECK(rn::bind_project_assets(*env.renderer, env.project, doc, error));
    JAGE_CHECK(env.renderer->bound_mesh(env.report.meshes[0]) != 0 && !env.renderer->streamed_asset(env.report.meshes[0]));
    rn::StreamedAssets sa(*env.renderer, env.project);
    JAGE_CHECK(sa.start(error));
    const std::vector<std::uint64_t> all = env.ids();
    const std::vector<std::uint64_t> shared{env.report.meshes[1]};
    sa.want(1, all);
    std::vector<std::uint64_t> steps;
    env.drain(sa, 1, {}, steps);
    sa.want(2, shared);
    env.drain(sa, 2, {}, steps);
    const std::size_t meshes_before = env.renderer->asset_counts().meshes;
    sa.release(1);
    sa.upload();
    // chunk 2 still names the second mesh; the caller's first stays; the rest is freed
    JAGE_CHECK(env.renderer->streamed_asset(env.report.meshes[1]) && env.renderer->bound_mesh(env.report.meshes[1]) != 0);
    JAGE_CHECK(env.renderer->bound_mesh(env.report.meshes[0]) != 0);
    for (std::size_t i = 2; i < env.report.meshes.size(); ++i) JAGE_CHECK(!env.renderer->streamed_asset(env.report.meshes[i]));
    JAGE_CHECK(env.renderer->asset_counts().meshes < meshes_before);
    sa.release(2);
    sa.upload();
    JAGE_CHECK(!env.renderer->streamed_asset(env.report.meshes[1]));
    JAGE_CHECK(env.renderer->bound_mesh(env.report.meshes[0]) != 0);
    JAGE_CHECK((sa.counters().released + 1) == (static_cast<std::uint64_t>(all.size())));
}

JAGE_TEST(streamedassets, a_late_mixed_chunk_binds_the_large_world_palette) {
    Env env(false, {}, true);
    if (!jage::test::require_graphics_device(env.ok(), "mixed chunk")) return;
    rn::StreamedAssets sa(*env.renderer, env.project);
    std::string error;
    sa.set_texture_profile("raw");
    JAGE_CHECK(sa.start(error));
    // The 23 pairs of chunk 011_005 in the 32 by 32 world.
    constexpr std::uint64_t k = 5 * 32 + 11;
    const auto seed = sc::WorldSpec{}.seed;
    const auto mesh = jage::core::xxh64(&k, sizeof k, seed + 4);
    const auto material = jage::core::xxh64(&k, sizeof k, seed + 5);
    std::vector<std::uint64_t> ids;
    for (unsigned i = 0; i < 23; ++i) {
        ids.push_back(env.report.meshes[(mesh % 96 + i) % 96]);
        ids.push_back(env.report.materials[(material % 96 + i) % 96]);
    }
    sa.want(k, ids);
    const auto start = jage::platform::monotonic_ns();
    sa.finish(k);
    const double ms = static_cast<double>(jage::platform::monotonic_ns() - start) / 1e6;
    const auto c = sa.counters();
    std::printf("mixed chunk 011_005: %.3f ms, %llu bytes uploaded\n", ms, static_cast<unsigned long long>(c.upload_bytes));
    JAGE_CHECK(sa.ready(k) && c.bound == ids.size() && c.failed == 0);
    JAGE_CHECK(!env.renderer->textures().has_staged());
}

JAGE_TEST(streamedassets, a_teleport_streams_the_late_chunk_in_bounded_batches) {
    constexpr std::uint64_t kFree = std::uint64_t{64} << 20;
    const jage::test::FreeMemory free(kFree);
    jage::test::TempDir source{"teleport-texture"};
    const std::string path = jage::platform::join(source.path(), "map.png");
    jage::assets::Image img;
    img.width = img.height = 1024;
    img.format = jage::assets::PixelFormat::RGBA8;
    img.pixels.resize(1024 * 1024 * 4, 201);
    JAGE_CHECK(jage::platform::write_file(path, jage::assets::encode_png(img)));
    Env env(false, path);
    if (!jage::test::require_graphics_device(env.ok(), "streamed assets")) return;
    rn::StreamedAssets sa(*env.renderer, env.project);
    std::string error;
    sa.set_texture_profile("raw");
    JAGE_CHECK(sa.start(error));
    const std::vector<std::uint64_t> ids(env.report.materials.begin(), env.report.materials.end());
    sa.want(7, ids);
    const auto start = jage::platform::monotonic_ns();
    sa.finish(7);
    const double ms = static_cast<double>(jage::platform::monotonic_ns() - start) / 1e6;
    const auto c = sa.counters();
    const auto& store = env.renderer->textures();
    const auto staging = store.has_staged() ? c.upload_bytes : store.staging_stats().peak;
    const auto peak = c.prefab_prepared_peak_bytes + staging;
    std::printf("teleport: %zu materials, %.3f ms, %llu bytes uploaded, prepared peak %llu, combined upper bound %llu, staged %d\n",
                ids.size(), ms, static_cast<unsigned long long>(c.upload_bytes), static_cast<unsigned long long>(c.prefab_prepared_peak_bytes),
                static_cast<unsigned long long>(peak), store.has_staged() ? 1 : 0);
    JAGE_CHECK(sa.ready(7) && c.bound == ids.size() && c.failed == 0);
    JAGE_CHECK(c.upload_bytes >= 3 * kFree);
    JAGE_CHECK(!store.has_staged() && peak <= 2 * kFree);
}

JAGE_TEST(streamedassets, finish_binds_a_late_chunk_on_the_calling_thread) {
    Env env;
    if (!jage::test::require_graphics_device(env.ok(), "streamed assets")) return;
    rn::StreamedAssets sa(*env.renderer, env.project);
    std::string error;
    JAGE_CHECK(sa.start(error));
    sa.want(7, env.ids());
    sa.finish(7);
    JAGE_CHECK(sa.ready(7));
    JAGE_CHECK((sa.counters().hurried) == (std::uint64_t{1}));
    JAGE_CHECK((sa.counters().bound) == (static_cast<std::uint64_t>(env.ids().size())));
}

namespace {

// A prefab document of one entity drawing `mesh` with `material`.
sc::Document prefab_of(std::uint64_t mesh, std::uint64_t material) {
    char mesh_hex[17], material_hex[17];
    std::snprintf(mesh_hex, sizeof mesh_hex, "%016llx", static_cast<unsigned long long>(mesh));
    std::snprintf(material_hex, sizeof material_hex, "%016llx", static_cast<unsigned long long>(material));
    sc::Document doc;
    jage::core::json::Object mr;
    mr.emplace_back("mesh", jage::core::json::Value(std::string(mesh_hex)));
    mr.emplace_back("material", jage::core::json::Value(std::string(material_hex)));
    doc.create("part", sc::LocalId{}).components["MeshRenderer"] = jage::core::json::Value(std::move(mr));
    return doc;
}

// Upload steps until no prefab group is pending.
bool drain_prefabs(rn::StreamedAssets& sa) {
    for (const jage::test::HangDeadline deadline; sa.prefabs_pending() != 0 && deadline.open();) {
        sa.upload();
        jage::platform::sleep_ns(200'000);
    }
    return sa.prefabs_pending() == 0;
}

// Error diagnostics that say a thread read a schema definition outside a scope.
struct UnscopedReads {
    std::atomic<int> count{0};
    std::mutex mutex;
    std::vector<std::string> messages;
    jage::core::DiagnosticSink previous = nullptr;
    void* previous_user = nullptr;
    UnscopedReads() {
        previous = jage::core::diagnostic_sink(&previous_user);
        jage::core::set_diagnostic_sink(&UnscopedReads::sink, this);
    }
    ~UnscopedReads() { jage::core::set_diagnostic_sink(previous, previous_user); }
    UnscopedReads(const UnscopedReads&) = delete;
    UnscopedReads& operator=(const UnscopedReads&) = delete;
    static void sink(const jage::core::Diagnostic& d, void* user) {
        auto* self = static_cast<UnscopedReads*>(user);
        if (d.message.find("outside a read scope") != std::string_view::npos) {
            self->count.fetch_add(1);
            const std::lock_guard lock(self->mutex);
            self->messages.push_back(std::string(d.message));
        }
        if (self->previous != nullptr) self->previous(d, self->previous_user);
    }
};

}  // namespace

// A release frees a prefab's assets once nothing uses them: the next want reads them again and holds the group, instead of
// leaving the instances to bind on a frame of play.
JAGE_TEST(streamedassets, a_prefab_asset_the_renderer_released_is_read_again_and_held_on_the_next_want) {
    Env env;
    if (!jage::test::require_graphics_device(env.ok(), "streamed assets")) return;
    JAGE_CHECK(!env.report.meshes.empty() && !env.report.materials.empty());
    if (env.report.meshes.empty() || env.report.materials.empty()) return;
    const std::uint64_t mesh = env.report.meshes.front(), material = env.report.materials.front();
    const sc::Document doc = prefab_of(mesh, material);
    rn::StreamedAssets sa(*env.renderer, env.project);
    std::string error;
    JAGE_CHECK(sa.start(error));
    const bool first = sa.want_prefab_document(1, "part", doc);
    JAGE_CHECK(first && drain_prefabs(sa) && env.renderer->bound_mesh(mesh) != 0);
    // nothing uses them: the frame's release frees both
    const std::vector<std::uint64_t> ids{mesh, material};
    env.renderer->release_unused_assets(sc::AssetUsers(ids));
    jage::ecs::World w;
    rn::RenderSettings rs;
    rs.width = rs.height = 16;
    std::vector<std::uint8_t> px;
    JAGE_CHECK(env.renderer->render_to_image(w, rs, px, error));
    const bool freed = env.renderer->bound_mesh(mesh) == 0;
    const bool again = sa.want_prefab_document(2, "part", doc);
    const std::size_t pending = sa.prefabs_pending();
    const bool bound_again = drain_prefabs(sa) && env.renderer->bound_mesh(mesh) != 0;
    std::printf("    released by the renderer: %d; the second want queued %d with %zu groups pending; bound again off the frame: %d\n", freed ? 1 : 0, again ? 1 : 0, pending, bound_again ? 1 : 0);
    JAGE_CHECK(freed && again && pending == 1 && bound_again);
}

// A chunk naming a prefab's mesh a release freed reads it again and is ready once it is bound off the frame, so its instances
// draw bound and nothing binds it on a frame of play.
JAGE_TEST(streamedassets, a_chunk_naming_a_prefab_asset_the_renderer_released_is_ready_once_it_is_bound_again_off_the_frame) {
    Env env;
    if (!jage::test::require_graphics_device(env.ok(), "streamed assets")) return;
    JAGE_CHECK(!env.report.meshes.empty() && !env.report.materials.empty());
    if (env.report.meshes.empty() || env.report.materials.empty()) return;
    const std::uint64_t mesh = env.report.meshes.front(), material = env.report.materials.front();
    const sc::Document doc = prefab_of(mesh, material);
    rn::StreamedAssets sa(*env.renderer, env.project);
    std::string error;
    JAGE_CHECK(sa.start(error));
    JAGE_CHECK(sa.want_prefab_document(1, "part", doc) && drain_prefabs(sa) && env.renderer->bound_mesh(mesh) != 0);
    std::vector<std::uint64_t> asked;
    env.renderer->set_asset_binder([&](std::uint64_t id, rn::Renderer::MissedAsset) {
        asked.push_back(id);
        std::string berr;
        return rn::bind_project_assets(*env.renderer, env.project, doc, berr);
    });
    const std::vector<std::uint64_t> ids{mesh, material};
    sa.want(2, ids);
    JAGE_CHECK(sa.ready(2));
    env.renderer->release_unused_assets(sc::AssetUsers(ids));
    jage::ecs::World w;
    const jage::ecs::TypeId camera_types[] = {jage::ecs::type_id<sc::Transform>(), jage::ecs::type_id<rn::Camera>()};
    (void)w.create(camera_types);
    rn::RenderSettings rs;
    rs.width = rs.height = 16;
    std::vector<std::uint8_t> px;
    JAGE_CHECK(env.renderer->render_to_image(w, rs, px, error));
    const bool freed = env.renderer->bound_mesh(mesh) == 0;
    JAGE_CHECK(sa.ready(2, rn::LoadDetail::Whole) && sa.ready(2, rn::LoadDetail::Coarse));
    const std::uint64_t chunk_ids[] = {mesh};
    sa.want(3, chunk_ids);
    const bool ready_at_once = sa.ready(3);
    std::vector<std::uint64_t> steps;
    env.drain(sa, 3, {}, steps);
    const bool bound_off_frame = env.renderer->bound_mesh(mesh) != 0;
    // the chunk activates: its instance draws the mesh for two frames
    const jage::ecs::TypeId drawn_types[] = {jage::ecs::type_id<sc::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
    const jage::ecs::Entity drawn = w.create(drawn_types);
    w.get<sc::Transform>(drawn)->position = {0, 0, -4};
    w.get<rn::MeshRenderer>(drawn)->mesh.id = mesh;
    JAGE_CHECK(env.renderer->render_to_image(w, rs, px, error) && env.renderer->render_to_image(w, rs, px, error));
    const std::uint64_t rebound = env.renderer->asset_counts().rebound;
    std::printf("    released by the renderer: %d; chunk ready at its want: %d; bound off the frame: %d; asked of the binder: %zu; rebound: %llu\n",
                freed ? 1 : 0, ready_at_once ? 1 : 0, bound_off_frame ? 1 : 0, asked.size(), static_cast<unsigned long long>(rebound));
    JAGE_CHECK(freed && !ready_at_once && bound_off_frame);
    JAGE_CHECK(asked.empty() && rebound == 0);
    env.renderer->set_asset_binder({});
}

// A prefab mesh wanted with a skin its file lacks binds without one: a chunk naming it later finds it held and reads nothing.
JAGE_TEST(streamedassets, a_mesh_bound_without_the_skin_its_file_lacks_is_not_read_again_by_a_chunk) {
    Env env;
    if (!jage::test::require_graphics_device(env.ok(), "streamed assets")) return;
    JAGE_CHECK(!env.report.meshes.empty());
    if (env.report.meshes.empty()) return;
    const std::uint64_t mesh = env.report.meshes.front();
    char hex[17];
    std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(mesh));
    sc::Document doc;
    sc::Entity& part = doc.create("part", sc::LocalId{});
    part.components["MeshRenderer"] = jage::core::json::Value(jage::core::json::Object{{"mesh", jage::core::json::Value(std::string(hex))}});
    part.components["SkinnedMesh"] = jage::core::json::Value(jage::core::json::Object{});
    rn::StreamedAssets sa(*env.renderer, env.project);
    std::string error;
    JAGE_CHECK(sa.start(error));
    JAGE_CHECK(sa.want_prefab_document(1, "part", doc) && drain_prefabs(sa) && env.renderer->bound_mesh(mesh) != 0);
    const bool skinless = !env.renderer->has_skin(mesh);
    const std::uint64_t requested = sa.counters().requested;
    const std::uint64_t chunk_ids[] = {mesh};
    sa.want(2, chunk_ids);
    const bool ready_at_once = sa.ready(2);
    const std::uint64_t read_again = sa.counters().requested - requested;
    std::vector<std::uint64_t> steps;
    env.drain(sa, 2, {}, steps);
    std::printf("    bound without a skin: %d; chunk ready at its want: %d; reads the want added: %llu\n", skinless ? 1 : 0, ready_at_once ? 1 : 0, static_cast<unsigned long long>(read_again));
    JAGE_CHECK(skinless && ready_at_once && read_again == 0);
}

namespace {

// the id of the first mesh of a skinned model that the project gets, 0 when it does not import
std::uint64_t add_rig_mesh(const std::string& folder) {
    namespace p = jage::platform;
    std::vector<std::uint8_t> fbx;
    if (!p::read_file(std::string(JAGE_ASSET_FIXTURES) + "/model/blender_rig_yup.fbx", fbx) || !p::write_file(p::join(folder, "assets/rig.fbx"), fbx)) return 0;
    p::ProcessResult res;
    const std::string_view scan[] = {"assets", "scan", "--project", folder};
    if (!jage::test::run_process(JAGE_CLI_BINARY, scan, res)) return 0;
    jage::assets::Database db(folder);
    if (!db.open()) return 0;
    const auto rec = db.find_path("rig.fbx");
    if (rec == nullptr) return 0;
    for (const jage::assets::SubAsset& sub : rec->subassets) if (sub.name.starts_with("mesh:")) return sub.id.value;
    return 0;
}

}  // namespace

// Bug: an Assets.Bind noted its wish for the skin while the reader asked for it in no lock (macos-tsan). A want and a refresh come in the same place.
JAGE_TEST(streamedassets, a_want_a_refresh_and_an_assets_bind_come_while_the_asset_is_read) {
    namespace p = jage::platform;
    Env env;
    if (!jage::test::require_graphics_device(env.ok(), "streamed assets")) return;
    const std::string folder(env.project.folder());
    const std::uint64_t mesh = add_rig_mesh(folder);
    JAGE_CHECK(mesh != 0);
    if (mesh == 0) return;
    char hex[17];
    std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(mesh));
    sc::Document doc;
    sc::Entity& worn = doc.create("worn", sc::LocalId{});
    worn.components["MeshRenderer"] = jage::core::json::Value(jage::core::json::Object{{"mesh", jage::core::json::Value(std::string(hex))}});
    worn.components["SkinnedMesh"] = jage::core::json::Value(jage::core::json::Object{});
    rn::StreamedAssets sa(*env.renderer, env.project);
    std::string error;
    JAGE_CHECK(sa.start(error));
    rn::StreamedAssets::hold_reads(true);
    const std::uint64_t one[1] = {mesh};
    sa.want(1, one);
    for (const jage::test::HangDeadline deadline; sa.counters().reads_held == 0 && deadline.open();) p::sleep_ns(1'000'000);
    JAGE_CHECK(sa.counters().reads_held == 1);
    JAGE_CHECK(sa.want_prefab_document(1, "worn", doc) && sa.refresh(error));
    sa.bind_ahead(2, one);
    rn::StreamedAssets::hold_reads(false);
    JAGE_CHECK(drain_prefabs(sa));
    std::vector<std::uint64_t> steps;
    env.drain(sa, 1, {}, steps);
    std::printf("    bound %d, skin %d, read again for the skin %llu\n", env.renderer->bound_mesh(mesh) != 0, env.renderer->has_skin(mesh), static_cast<unsigned long long>(sa.counters().renewed));
    JAGE_CHECK(sa.ready(1) && env.renderer->bound_mesh(mesh) != 0 && env.renderer->has_skin(mesh));
    JAGE_CHECK(sa.ahead_state(2).pending == 0 && sa.ahead_state(2).failed == 0);
    sa.drop_ahead(2);
}

// An Assets.Bind group on a skinned model's mesh binds its skin, so an entity code made with a SkinnedMesh draws skinned.
JAGE_TEST(streamedassets, an_assets_bind_group_on_a_skinned_models_mesh_binds_its_skin) {
    namespace p = jage::platform;
    Env env;
    if (!jage::test::require_graphics_device(env.ok(), "streamed assets")) return;
    const std::uint64_t mesh = add_rig_mesh(std::string(env.project.folder()));
    JAGE_CHECK(mesh != 0);
    if (mesh == 0) return;
    rn::StreamedAssets sa(*env.renderer, env.project);
    std::string error;
    JAGE_CHECK(sa.start(error));
    const std::uint64_t one[1] = {mesh};
    sa.bind_ahead(1, one);
    rn::StreamedAssets::AheadState st = sa.ahead_state(1);
    for (const jage::test::HangDeadline deadline; st.pending != 0 && deadline.open(); st = sa.ahead_state(1)) {
        sa.upload();
        p::sleep_ns(500'000);
    }
    std::printf("    bound %d, failed %u, skin %d\n", env.renderer->bound_mesh(mesh) != 0 ? 1 : 0, st.failed, env.renderer->has_skin(mesh) ? 1 : 0);
    JAGE_CHECK(st.failed == 0 && env.renderer->bound_mesh(mesh) != 0 && env.renderer->has_skin(mesh));
    sa.drop_ahead(1);
}

// A SkinnedMesh on a bound mesh that has no skin draws in its bind pose: one Warning for the entity, however many frames follow.
JAGE_TEST(streamedassets, a_skinned_mesh_drawing_a_mesh_without_a_skin_warns_once_per_entity) {
    Env env;
    if (!jage::test::require_graphics_device(env.ok(), "streamed assets")) return;
    JAGE_CHECK(!env.report.meshes.empty() && !env.report.materials.empty());
    if (env.report.meshes.empty() || env.report.materials.empty()) return;
    const std::uint64_t mesh = env.report.meshes.front(), material = env.report.materials.front();
    std::string error;
    JAGE_CHECK(rn::bind_project_assets(*env.renderer, env.project, prefab_of(mesh, material), error));
    jage::ecs::World w;
    const jage::ecs::TypeId camera_types[] = {jage::ecs::type_id<sc::Transform>(), jage::ecs::type_id<rn::Camera>()};
    (void)w.create(camera_types);
    const jage::ecs::TypeId types[] = {jage::ecs::type_id<sc::Transform>(), jage::ecs::type_id<rn::MeshRenderer>(), jage::ecs::type_id<rn::SkinnedMesh>()};
    for (int i = 0; i < 2; ++i) {
        const jage::ecs::Entity e = w.create(types);
        w.get<sc::Transform>(e)->position = {0, 0, -4};
        w.get<rn::MeshRenderer>(e)->mesh.id = mesh;
    }
    struct Count { int warnings = 0; } count;
    void* previous_user = nullptr;
    const jage::core::DiagnosticSink previous = jage::core::diagnostic_sink(&previous_user);
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* user) {
        if (d.severity == jage::core::Severity::Warning && d.message.find("SkinnedMesh but its mesh") != std::string::npos) ++static_cast<Count*>(user)->warnings;
    }, &count);
    rn::RenderSettings rs;
    rs.width = rs.height = 16;
    std::vector<std::uint8_t> px;
    bool rendered = true;
    for (int f = 0; f < 3; ++f) rendered = env.renderer->render_to_image(w, rs, px, error) && rendered;
    jage::core::set_diagnostic_sink(previous, previous_user);
    std::printf("    %d warnings for 2 entities over 3 frames\n", count.warnings);
    JAGE_CHECK(rendered && count.warnings == 2);
}

// A material whose bind the renderer refused (an unknown shader) is bound as far as the stream goes: a second chunk reads nothing.
JAGE_TEST(streamedassets, a_material_whose_bind_the_renderer_refused_is_not_read_again_by_a_second_chunk) {
    Env env;
    if (!jage::test::require_graphics_device(env.ok(), "streamed assets")) return;
    const std::string path = jage::platform::join(std::string(env.project.folder()), "assets/refused.material.json");
    JAGE_CHECK(jage::platform::write_text(path, R"({ "format": "jage-material", "shader": "JAGE/NoSuchShader" })"));
    jage::platform::ProcessResult res;
    const std::string_view scan[] = {"assets", "scan", "--project", env.project.folder()};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, scan, res));
    jage::assets::Database db(env.project.folder());
    JAGE_CHECK(db.open());
    const auto rec = db.find_path("refused.material.json");
    JAGE_CHECK(rec != nullptr);
    if (rec == nullptr) return;
    rn::StreamedAssets sa(*env.renderer, env.project);
    std::string error;
    JAGE_CHECK(sa.start(error));
    const std::uint64_t ids[] = {rec->id.value};
    char key[17];
    std::snprintf(key, sizeof key, "%016llx", static_cast<unsigned long long>(rec->id.value));
    sa.want(1, ids);
    std::vector<std::uint64_t> steps;
    env.drain(sa, 1, {}, steps);
    const rn::StreamedAssetCounters first = sa.counters();
    sa.want(2, ids);
    const bool ready_at_once = sa.ready(2);
    const std::uint64_t read_again = sa.counters().requested - first.requested;
    env.drain(sa, 2, {}, steps);
    std::printf("    bound whole: %llu; in a store: %d; chunk ready at its want: %d; reads the want added: %llu\n", static_cast<unsigned long long>(first.synchronous),
                env.renderer->materials().find(key) != 0xFFFFFFFFu ? 1 : 0, ready_at_once ? 1 : 0, static_cast<unsigned long long>(read_again));
    JAGE_CHECK(first.synchronous == 1 && ready_at_once && read_again == 0);
}

// A prefab's shader graph material commits on the thread that uploads (the player's render thread): its material schema type
// is registered by the owner, so with the read check on the upload reads no definition outside a scope.
JAGE_TEST(streamedassets, a_prefab_graph_material_uploaded_off_the_owner_reads_no_schema_definition) {
    namespace p = jage::platform;
    Env env;
    if (!jage::test::require_graphics_device(env.ok(), "streamed assets")) return;
    const std::string assets_dir = p::join(std::string(env.project.folder()), "assets");
    std::string graph_text;
    JAGE_CHECK(p::read_text(p::join(JAGE_GRAPH_FIXTURES, "panel.shadergraph.json"), graph_text));
    JAGE_CHECK(p::create_directories(p::join(assets_dir, "graphs")));
    JAGE_CHECK(p::write_text(p::join(assets_dir, "graphs/panel.shadergraph.json"), graph_text));
    JAGE_CHECK(p::write_text(p::join(assets_dir, "graphs/upload.material.json"),
        R"({"format": "jage-material", "version": 2, "name": "Upload", "shader": "ShaderGraph", "graph": "graphs/panel.shadergraph.json", "properties": {}})"));
    p::ProcessResult res;
    const std::string folder(env.project.folder());
    const std::string_view scan[] = {"assets", "scan", "--project", folder};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, scan, res));
    jage::assets::Database db(folder);
    JAGE_CHECK(db.open());
    const auto grec = db.find_path("graphs/upload.material.json");
    JAGE_CHECK(grec != nullptr && !env.report.meshes.empty());
    if (grec == nullptr || env.report.meshes.empty()) return;
    jage::schema::set_owner_thread();
    rn::StreamedAssets sa(*env.renderer, env.project);
    std::string error;
    JAGE_CHECK(sa.start(error));
    UnscopedReads unscoped;
    JAGE_CHECK(sa.want_prefab_document(3, "graph", prefab_of(env.report.meshes.front(), grec->id.value)));
    bool drained = false;
    std::thread uploader([&] { drained = drain_prefabs(sa); });
    uploader.join();
    sa.register_graph_schemas();
    const bool schema = jage::schema::find_type(jage::shadergraph::material_schema_name("graphs/panel.shadergraph.json")) != nullptr;
    std::printf("    graph material committed off the owner: %d, reads outside a scope: %d, its schema type registered by the owner: %d\n", drained ? 1 : 0,
                unscoped.count.load(), schema ? 1 : 0);
    JAGE_CHECK(drained && env.renderer->graph_material_asset(grec->id.value) != nullptr && unscoped.count.load() == 0 && schema);
}

// What nothing names any more leaves in several steps when they have no time; a material asked for again meanwhile stays bound.
JAGE_TEST(streamedassets, a_release_ends_with_the_time_of_its_step) {
    Env env(false, std::string(JAGE_ASSET_FIXTURES) + "/model/crate_albedo.png");
    if (!jage::test::require_graphics_device(env.ok(), "streamed assets")) return;
    const std::vector<std::uint64_t>& ids = env.report.materials;
    const std::size_t textures = env.renderer->asset_counts().textures;
    rn::StreamedAssets sa(*env.renderer, env.project);
    std::string error;
    JAGE_CHECK(sa.start(error));
    sa.want(1, ids);
    for (const jage::test::HangDeadline deadline; deadline.open() && !sa.ready(1);) sa.upload();
    JAGE_CHECK(sa.ready(1) && env.renderer->asset_counts().textures == textures + ids.size());
    sa.release(1);
    sa.upload({.left_ns = 0});
    const std::uint64_t first = sa.counters().released;
    const auto kept = std::ranges::find_if(ids, [&](std::uint64_t id) { return env.renderer->asset_bound_now(id); });
    JAGE_CHECK(first != 0 && kept != ids.end());
    if (kept == ids.end()) return;
    const std::uint64_t again = *kept, asked = sa.counters().textures_read;
    sa.want(2, std::span(&again, 1));
    std::size_t steps = 1;
    for (; steps < ids.size() && sa.counters().released + 1 < ids.size(); ++steps) sa.upload({.left_ns = 0});
    std::printf("    %zu materials: %llu left in the first step, %llu after %zu\n", ids.size(), static_cast<unsigned long long>(first), static_cast<unsigned long long>(sa.counters().released), steps);
    JAGE_CHECK(sa.counters().released + 1 == ids.size() && sa.ready(2) && sa.counters().textures_read == asked && env.renderer->asset_counts().textures == textures + 1);
}

// The bind compares a graph's sub-graphs and include files with those of the last one: the loader reads them for it.
JAGE_TEST(streamedassets, a_graph_materials_bind_reads_no_file_of_its_graph) {
    namespace p = jage::platform;
    namespace sg = jage::shadergraph;
    namespace json = jage::core::json;
    Env env;
    if (!jage::test::require_graphics_device(env.ok(), "streamed assets")) return;
    const std::string folder(env.project.folder()), graphs = p::join(folder, "assets/graphs");
    JAGE_CHECK(p::create_directories(graphs));
    const auto setting = [](const char* name, json::Value v) { return json::Value(json::Object{{name, std::move(v)}}); };
    const auto port = [](int id, const char* name) { return json::Value(json::Object{{"id", json::Value(id)}, {"name", json::Value(name)}, {"type", json::Value("float")}}); };
    std::string error, prop, in, out, node;
    sg::Graph child, graph;
    child.name = "Channel";
    child.kind = sg::GraphKind::SubGraph;
    json::Value iface = setting("outputs", json::Value(json::Array{port(1, "Out")}));
    JAGE_CHECK(sg::add_property(child, "float", "In", "_In", prop, error) && sg::add_node(child, "Property", 0, 0, setting("property", json::Value(prop)), in, error) &&
               sg::add_node(child, "SubGraphOutput", 0, 0, iface, out, error) && sg::connect(child, in, 0, out, 1, error));
    iface.set("inputs", json::Value(json::Array{port(0, "In")}));
    JAGE_CHECK(sg::load_graph(p::join(JAGE_GRAPH_FIXTURES, "panel.shadergraph.json"), graph, error));
    JAGE_CHECK(sg::add_node(graph, "SubGraph", 0, 0, json::Value(json::Object{{"subgraph", json::Value("channel.shadergraph.json")}, {"interface", iface}, {"property_ports", setting(prop.c_str(), json::Value(0))}}), node, error));
    JAGE_CHECK(sg::save_graph(p::join(graphs, "channel.shadergraph.json"), child, error) && sg::save_graph(p::join(graphs, "panel.shadergraph.json"), graph, error));
    JAGE_CHECK(p::write_text(p::join(graphs, "panel.material.json"), R"({"shader": "ShaderGraph", "graph": "graphs/panel.shadergraph.json", "properties": {}})"));
    p::ProcessResult res;
    const std::string_view scan[] = {"assets", "scan", "--project", folder};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, scan, res));
    jage::assets::Database db(folder);
    JAGE_CHECK(db.open());
    const auto rec = db.find_path("graphs/panel.material.json");
    JAGE_CHECK(rec != nullptr);
    if (rec == nullptr) return;
    const std::string mounted = p::canonical_path(graphs);
    const auto files = std::make_shared<CountedFolder>(mounted);
    p::mount(mounted, files);
    {
        rn::StreamedAssets sa(*env.renderer, env.project);
        JAGE_CHECK(sa.start(error));
        const std::uint64_t id = rec->id.value;
        sa.want(1, std::span(&id, 1));
        for (const jage::test::HangDeadline deadline; deadline.open() && (sa.counters().ready == 0 || sa.counters().copies_in_flight != 0);) p::sleep_ns(200'000);
        const int loaded = files->reads();
        for (const jage::test::HangDeadline deadline; deadline.open() && !sa.ready(1);) sa.upload();
        std::printf("    a graph material: %d reads while it loads, %d while it is bound\n", loaded, files->reads() - loaded);
        JAGE_CHECK(loaded > 1 && files->reads() == loaded && env.renderer->graph_material_asset(id) != nullptr && sa.counters().failed == 0);
    }
    p::unmount(mounted);
}

// A shader graph material is one by its shader, as the scene bind takes it: without a "format" member a prefab's graph
// material is read and bound off the frame with the group, not taken for no material and left to a frame of play.
JAGE_TEST(streamedassets, a_prefab_graph_material_without_a_format_member_binds_off_the_frame) {
    namespace p = jage::platform;
    Env env;
    if (!jage::test::require_graphics_device(env.ok(), "streamed assets")) return;
    const std::string assets_dir = p::join(std::string(env.project.folder()), "assets");
    std::string graph_text;
    JAGE_CHECK(p::read_text(p::join(JAGE_GRAPH_FIXTURES, "panel.shadergraph.json"), graph_text));
    JAGE_CHECK(p::create_directories(p::join(assets_dir, "graphs")));
    JAGE_CHECK(p::write_text(p::join(assets_dir, "graphs/panel.shadergraph.json"), graph_text));
    JAGE_CHECK(p::write_text(p::join(assets_dir, "graphs/plain.material.json"), R"({"shader": "ShaderGraph", "graph": "graphs/panel.shadergraph.json", "properties": {}})"));
    p::ProcessResult res;
    const std::string folder(env.project.folder());
    const std::string_view scan[] = {"assets", "scan", "--project", folder};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, scan, res));
    jage::assets::Database db(folder);
    JAGE_CHECK(db.open());
    const auto grec = db.find_path("graphs/plain.material.json");
    JAGE_CHECK(grec != nullptr && !env.report.meshes.empty());
    if (grec == nullptr || env.report.meshes.empty()) return;
    rn::StreamedAssets sa(*env.renderer, env.project);
    std::string error;
    JAGE_CHECK(sa.start(error));
    const bool wanted = sa.want_prefab_document(4, "plain-graph", prefab_of(env.report.meshes.front(), grec->id.value));
    const bool drained = drain_prefabs(sa);
    const rn::StreamedAssetCounters c = sa.counters();
    const bool bound = env.renderer->graph_material_asset(grec->id.value) != nullptr;
    std::printf("    graph material without format: wanted %d, foreign %llu, bound off the frame %d\n", wanted ? 1 : 0, static_cast<unsigned long long>(c.foreign), bound ? 1 : 0);
    JAGE_CHECK(wanted && drained && c.foreign == 0 && bound);
}

JAGE_TEST(streamedassets, material_reads_keep_the_watch_alive_only_while_they_advance) {
    namespace p = jage::platform;
    constexpr std::size_t count = 3072;
    std::string mode;
    if (p::get_env("TEST_MATERIAL_WATCH_CHILD", mode) && !mode.empty()) {
        std::vector<jage::assets::AssetRecord> records(count);
        for (std::size_t i = 0; i < count; ++i) records[i].path = std::to_string(i) + ".material.json";
        rn::detail::MaterialSteps steps;
        std::size_t reads = 0;
        const auto read = [&](const jage::assets::AssetRecord& rec) {
            p::sleep_ns(mode == "stuck" ? 15'000'000'000 : 1'000'000);
            std::string text;
            if (p::read_text(rec.path, text) && text == "{}") ++reads;
        };
        rn::detail::visit_material_json(std::span<const jage::assets::AssetRecord>(), steps, read);
        JAGE_CHECK(reads == 0);
        rn::detail::visit_material_json(records, steps, read);
        steps.finish();
        JAGE_CHECK(reads == count - 1);
        return;
    }
    const jage::test::TempDir dir("material-watch");
    for (std::size_t i = 0; i < count - 1; ++i)
        JAGE_CHECK(p::write_text(dir.child(std::to_string(i) + ".material.json"), "{}"));
    const std::string_view args[] = {"streamedassets.material_reads_keep_the_watch_alive_only_while_they_advance"};
    for (const std::string_view kind : {"slow", "stuck"}) {
        const std::pair<std::string, std::string> env[] = {{"TEST_MATERIAL_WATCH_CHILD", std::string(kind)}};
        const p::ProcessWatch watch{dir.child(std::string(kind) + ".steps"), 2000};
        p::ProcessResult result;
        JAGE_CHECK(p::run_watched(p::ProgramClass::Engine, p::executable_path(), args, watch, result, dir.path(), env));
        std::printf("    %s: %lld ms, longest gap %lld ms, last %s\n", env[0].second.c_str(),
                    static_cast<long long>(result.ran_ms), static_cast<long long>(result.longest_step_ms), result.last_step.c_str());
        if (kind == "slow") {
            JAGE_CHECK(result.exit_code == 0 && !result.stalled && result.ran_ms > watch.stall_ms);
            JAGE_CHECK(result.last_step == "material bind complete " + std::to_string(count));
        } else {
            JAGE_CHECK(result.stalled && result.last_step == "material bind 1 json 0.material.json");
        }
    }
}

// The shader census binds every material file of the project to make its pipelines: a shader graph material without a
// "format" member is one, as the scene bind and the streamed reader take it, so a built player ships its pipelines.
JAGE_TEST(streamedassets, the_shader_census_binds_a_graph_material_without_a_format_member) {
    namespace p = jage::platform;
    Env env;
    if (!jage::test::require_graphics_device(env.ok(), "streamed assets")) return;
    const std::string assets_dir = p::join(std::string(env.project.folder()), "assets");
    std::string graph_text;
    JAGE_CHECK(p::read_text(p::join(JAGE_GRAPH_FIXTURES, "panel.shadergraph.json"), graph_text));
    JAGE_CHECK(p::create_directories(p::join(assets_dir, "graphs")));
    JAGE_CHECK(p::write_text(p::join(assets_dir, "graphs/panel.shadergraph.json"), graph_text));
    JAGE_CHECK(p::write_text(p::join(assets_dir, "graphs/census.material.json"), R"({"shader": "ShaderGraph", "graph": "graphs/panel.shadergraph.json", "properties": {}})"));
    p::ProcessResult res;
    const std::string folder(env.project.folder());
    const std::string_view scan[] = {"assets", "scan", "--project", folder};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, scan, res));
    jage::assets::Database db(folder);
    JAGE_CHECK(db.open());
    const auto grec = db.find_path("graphs/census.material.json");
    JAGE_CHECK(grec != nullptr);
    if (grec == nullptr) return;
    std::string error;
    const bool bound = rn::bind_material_assets(*env.renderer, env.project, error);
    const bool graph = env.renderer->graph_material_asset(grec->id.value) != nullptr;
    std::printf("    census bind: %d, the graph material without format bound for its pipelines: %d\n", bound ? 1 : 0, graph ? 1 : 0);
    JAGE_CHECK(graph);
}

// Bug: the reader opened the changed asset index again under its lock, and a frame that asked it anything meanwhile stood for as long.
JAGE_TEST(streamedassets, no_frame_waits_while_the_reader_opens_the_changed_index) {
    namespace p = jage::platform;
    Env env;
    if (!jage::test::require_graphics_device(env.ok(), "streamed assets")) return;
    JAGE_CHECK(!env.report.materials.empty());
    if (env.report.materials.empty()) return;
    rn::StreamedAssets sa(*env.renderer, env.project);
    std::string error;
    JAGE_CHECK(sa.start(error));
    const std::uint64_t opened_before = rn::StreamedAssets::index_opens_held();
    rn::StreamedAssets::hold_index_opens(2'000'000'000);  // the index opens for that long, and no read is held
    sa.refresh_beside();
    const std::vector<std::uint64_t> ids{env.report.materials.front()};
    sa.want(1, ids);
    std::int64_t longest = 0;
    bool opened = true, held = false;
    const jage::test::HangDeadline deadline;
    while (!sa.ready(1) && deadline.open()) {
        const std::int64_t t0 = p::monotonic_ns();
        opened = sa.poll(error) && opened;
        sa.upload();
        held = held || rn::StreamedAssets::index_opens_held() != opened_before;
        longest = std::max(longest, p::monotonic_ns() - t0);
        p::sleep_ns(1'000'000);
    }
    rn::StreamedAssets::hold_index_opens(0);
    JAGE_CHECK(sa.ready(1) && opened && held && sa.counters().reads_held == 0);
    JAGE_CHECK(jage::test::hang_guard("the longest frame's part while the index opens for 2,000 ms", static_cast<double>(longest) / 1e6, 1'000.0, "ms"));
}

namespace {

// `ask` runs on a thread of its own while the reader opens the index for the first time. The reader parks the first id, the others stay queued.
template <class Ask>
void during_the_first_opening(const Ask& ask) {
    namespace p = jage::platform;
    Env env;
    if (!jage::test::require_graphics_device(env.ok(), "streamed assets")) return;
    JAGE_CHECK(env.report.materials.size() >= 2 && !env.report.meshes.empty());
    if (env.report.materials.size() < 2 || env.report.meshes.empty()) return;
    rn::StreamedAssets sa(*env.renderer, env.project);
    rn::StreamedAssets::hold_index_opens(60'000'000'000, false, true);
    std::string error;
    JAGE_CHECK(sa.start_beside(error));
    for (const jage::test::HangDeadline deadline; !rn::StreamedAssets::index_open_waits() && deadline.open();) p::sleep_ns(1'000'000);
    JAGE_CHECK(rn::StreamedAssets::index_open_waits());
    rn::StreamedAssets::hold_reads(true);
    const std::vector<std::uint64_t> ids{env.report.materials[0], env.report.materials[1], env.report.meshes.front()};
    sa.want(1, ids);
    bool answered = false;
    std::thread script([&] { answered = ask(sa, ids[1], ids[2]); });
    p::sleep_ns(100'000'000);
    rn::StreamedAssets::hold_index_opens(0);
    script.join();
    rn::StreamedAssets::hold_reads(false);
    JAGE_CHECK(answered && sa.poll(error));
}

}  // namespace

// Bug: these read the project before the first opening of the index had brought it, and the process ended: a script's first step in the editor's Play.
JAGE_TEST(streamedassets, a_material_asked_for_during_the_first_opening_waits_for_it) {
    during_the_first_opening([](rn::StreamedAssets& sa, std::uint64_t material, std::uint64_t) { return sa.hurry_material_metadata(material); });
}
JAGE_TEST(streamedassets, the_bounds_of_a_mesh_asked_for_during_the_first_opening_wait_for_it) {
    during_the_first_opening([](rn::StreamedAssets& sa, std::uint64_t, std::uint64_t mesh) {
        jage::schema::Vec3 lo, hi;
        return sa.hurry_mesh_bounds(mesh, lo, hi) && hi.x > lo.x;
    });
}
JAGE_TEST(streamedassets, a_refresh_during_the_first_opening_waits_for_it) {
    during_the_first_opening([](rn::StreamedAssets& sa, std::uint64_t, std::uint64_t) {
        std::string error;
        return sa.refresh(error);
    });
}

// Bug: a refresh during the first opening of the index reached the reader's own index alone: a script that hurried what was new did not find it.
JAGE_TEST(streamedassets, a_refresh_during_the_first_opening_reaches_the_index_of_the_hurries) {
    namespace p = jage::platform;
    Env env;
    if (!jage::test::require_graphics_device(env.ok(), "streamed assets")) return;
    JAGE_CHECK(!env.report.materials.empty());
    if (env.report.materials.empty()) return;
    const std::string folder(env.project.folder());
    std::string text, error;
    {
        jage::assets::Database db(folder);
        JAGE_CHECK(db.open());
        const auto rec = db.find(jage::assets::AssetId{env.report.materials.front()});
        JAGE_CHECK(rec != nullptr && p::read_text(p::join(p::join(folder, "assets"), rec->path), text));
    }
    rn::StreamedAssets sa(*env.renderer, env.project);
    rn::StreamedAssets::hold_index_opens(60'000'000'000, false, true);
    JAGE_CHECK(sa.start_beside(error));
    for (const jage::test::HangDeadline deadline; !rn::StreamedAssets::index_open_waits() && deadline.open();) p::sleep_ns(1'000'000);
    // both indexes are read and wait: now a material comes
    JAGE_CHECK(rn::StreamedAssets::index_open_waits() && p::write_text(p::join(folder, "assets/late.material.json"), text));
    p::ProcessResult res;
    const std::string_view scan[] = {"assets", "scan", "--project", folder};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, scan, res));
    std::uint64_t late = 0;
    {
        jage::assets::Database db(folder);
        JAGE_CHECK(db.open());
        if (const auto rec = db.find_path("late.material.json"); rec != nullptr) late = rec->id.value;
    }
    JAGE_CHECK(late != 0 && late != env.report.materials.front());
    sa.refresh_beside();
    rn::StreamedAssets::hold_reads(true);
    const std::vector<std::uint64_t> ids{env.report.materials.front(), late};
    sa.want(1, std::span(ids).first(1));  // the only reader parks it, so what is wanted after it stays queued
    rn::StreamedAssets::hold_index_opens(0);
    bool opened = true;
    for (const jage::test::HangDeadline deadline; sa.counters().reads_held == 0 && deadline.open();) {
        opened = sa.poll(error) && opened;
        p::sleep_ns(1'000'000);
    }
    sa.want(2, std::span(ids).last(1));
    opened = sa.poll(error) && opened;
    const bool hurried = sa.hurry_material_metadata(late);
    rn::StreamedAssets::hold_reads(false);
    std::printf("    opened %d, the new material hurried %d\n", opened ? 1 : 0, hurried ? 1 : 0);
    JAGE_CHECK(opened && sa.counters().reads_held >= 1 && hurried);
}

// A hurry reads a .material.json still queued on the frame thread's behalf from any thread: with the read check on, its
// parse is inside a schema read scope.
JAGE_TEST(streamedassets, a_hurry_off_the_owner_reads_a_queued_material_inside_a_read_scope) {
    Env env;
    if (!jage::test::require_graphics_device(env.ok(), "streamed assets")) return;
    JAGE_CHECK(env.report.materials.size() >= 2);
    if (env.report.materials.size() < 2) return;
    jage::schema::set_owner_thread();
    rn::StreamedAssets sa(*env.renderer, env.project);
    std::string error;
    JAGE_CHECK(sa.start(error));
    // the only reader parks the first material at Reading, so the second, wanted after it, stays queued
    rn::StreamedAssets::hold_reads(true);
    const std::vector<std::uint64_t> ids{env.report.materials[0], env.report.materials[1]};
    sa.want(1, std::span(ids).first(1));
    for (const jage::test::HangDeadline deadline; sa.counters().reads_held == 0 && deadline.open();) jage::platform::sleep_ns(1'000'000);
    sa.want(2, std::span(ids).last(1));
    UnscopedReads unscoped;
    bool hurried = false;
    std::thread other([&] { hurried = sa.hurry_material_metadata(ids[1]); });
    other.join();
    rn::StreamedAssets::hold_reads(false);
    std::printf("    a queued material hurried off the owner: %d, reads outside a scope: %d\n", hurried ? 1 : 0, unscoped.count.load());
    JAGE_CHECK(sa.counters().reads_held >= 1 && hurried && unscoped.count.load() == 0);
}

// A hurry that waits for the reader's read of its asset finds the entry again by id: a refresh can make that read renew the
// entry into a new one, which frees the one the hurry began with (macos-asan).
JAGE_TEST(streamedassets, a_hurry_waiting_on_a_read_that_renews_its_entry_reads_the_new_one) {
    namespace p = jage::platform;
    Env env;
    if (!jage::test::require_graphics_device(env.ok(), "streamed assets")) return;
    JAGE_CHECK(!env.report.materials.empty());
    if (env.report.materials.empty()) return;
    const std::uint64_t material = env.report.materials.front();
    jage::assets::Database db(std::string(env.project.folder()));
    JAGE_CHECK(db.open());
    const auto rec = db.find(jage::assets::AssetId{material});
    JAGE_CHECK(rec != nullptr);
    if (rec == nullptr) return;
    const std::string file = p::join(p::join(std::string(env.project.folder()), "assets"), rec->path);
    rn::StreamedAssets sa(*env.renderer, env.project);
    std::string error;
    JAGE_CHECK(sa.start(error));
    rn::StreamedAssets::hold_reads(true);
    const std::vector<std::uint64_t> ids{material};
    sa.want(1, ids);
    for (const jage::test::HangDeadline deadline; sa.counters().reads_held == 0 && deadline.open();) p::sleep_ns(1'000'000);
    std::atomic<bool> returned{false};
    bool hurried = true;
    std::thread hurry([&] {
        hurried = sa.hurry_material_metadata(material);
        returned.store(true);
    });
    for (const jage::test::HangDeadline deadline; sa.counters().hurry_waits == 0 && deadline.open();) p::sleep_ns(1'000'000);
    // the material's file no longer parses: its content changed, a refresh marks the entry being read stale, the read fails
    JAGE_CHECK(p::write_text(file, "not json"));
    p::ProcessResult res;
    const std::string folder(env.project.folder());
    const std::string_view scan[] = {"assets", "scan", "--project", folder};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, scan, res));
    auto prepared = std::make_shared<jage::assets::Database>(env.project.resolved_root());
    bool opened = false;
    std::thread fetch([&] { opened = prepared->open(); });
    fetch.join();
    JAGE_CHECK(opened);
    {
        JAGE_PROFILE_ZONE("test.release.refresh", "renderer");
        JAGE_CHECK(sa.refresh(std::move(prepared), error));
    }
    const auto capture = jage::core::capture();
    const jage::core::Zone* refresh = nullptr;
    for (const auto& z : capture.zones)
        if (z.name == "test.release.refresh" && (refresh == nullptr || z.end > refresh->end)) refresh = &z;
    JAGE_CHECK(refresh != nullptr);
    if (refresh != nullptr) {
        int calls = 0;
        for (const auto& z : capture.zones)
            if (z.thread == refresh->thread && z.start >= refresh->start && z.end <= refresh->end &&
                z.subsystem == "platform" && z.name.starts_with("file.")) ++calls;
        std::printf("    release refresh file calls on the frame thread = %d\n", calls);
        JAGE_CHECK(calls == 0);
    }
    rn::StreamedAssets::hold_reads(false);
    for (const jage::test::HangDeadline deadline; !returned.load() && deadline.open();) p::sleep_ns(1'000'000);
    if (!returned.load()) {
        std::printf("    FAIL: the hurry did not return in 60 s\n");
        std::fflush(stdout);
        std::_Exit(1);
    }
    hurry.join();
    const rn::StreamedAssetCounters c = sa.counters();
    std::printf("    hurry waited %llu, entry renewed %llu, the hurry found the material: %d\n", static_cast<unsigned long long>(c.hurry_waits),
                static_cast<unsigned long long>(c.renewed), hurried ? 1 : 0);
    JAGE_CHECK(c.hurry_waits >= 1 && c.renewed >= 1 && !hurried);
}

namespace {
// a chunk of every material, and the index scanned and taken over again after a change of the files
struct ChangedFiles {
    Env& env;
    rn::StreamedAssets sa{*env.renderer, env.project};
    std::string error;
    explicit ChangedFiles(Env& e, const std::string& profile = {}) : env(e) {
        sa.set_texture_profile(profile);
        JAGE_CHECK(sa.start(error));
        sa.want(1, env.report.materials);
        std::vector<std::uint64_t> bytes;
        env.drain(sa, 1, {}, bytes);
    }
    std::string file(const std::string& name) const { return jage::platform::join(std::string(env.project.folder()), "assets/streaming/" + name); }
    bool holds(const std::string& key) const { return env.renderer->textures().find(key) != 0; }
    void scan() {
        const std::string folder(env.project.folder());
        const std::string_view args[] = {"assets", "scan", "--project", folder};
        jage::platform::ProcessResult res;
        JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, args, res) && sa.refresh(error));
    }
    void take(const rn::FrameTime& time = {}) {
        scan();
        for (const jage::test::HangDeadline deadline; sa.counters().replacing != 0 && deadline.open(); jage::platform::sleep_ns(200'000)) sa.upload(time);
        JAGE_CHECK(sa.counters().replacing == 0);
    }
    void edit(const std::string& name, const std::string& from, const std::string& to) const {
        std::string text;
        JAGE_CHECK(jage::platform::read_text(file(name), text));
        const std::size_t at = text.find(from);
        JAGE_CHECK(at != std::string::npos);
        if (at != std::string::npos) JAGE_CHECK(jage::platform::write_text(file(name), text.replace(at, from.size(), to)));
    }
};
}  // namespace

JAGE_TEST(streamedassets, a_material_streams_a_saved_mask_in_its_own_layout) {
    Env env;
    if (!jage::test::require_graphics_device(env.ok(), "streamed assets")) return;
    ChangedFiles f(env);
    rn::RuntimeTexture mask(8, 4, rn::TextureFormat::RG8);
    mask.set_pixel(3, 2, {0.25f, 0.75f, 1, 0});
    mask.sampler.filter = jage::assets::TextureFilter::Point;
    const std::string key = "streaming/mask.texture";
    JAGE_CHECK(jage::platform::write_file(f.file("mask.texture"), mask.encode_texture()));
    f.edit("material_1.material.json", "streaming/texture_1.png", key);
    f.take();
    const auto& textures = env.renderer->textures();
    const auto format = textures.format(key);
    std::printf("    streamed mask: %s, %llu bytes\n", jage::rhi::format_name(format).data(), static_cast<unsigned long long>(textures.image_bytes_of(key)));
    JAGE_CHECK(f.holds(key) && format == jage::rhi::Format::RG8Unorm && textures.image_bytes_of(key) == mask.bytes().size());
    JAGE_CHECK(textures.sampler_settings(key) == mask.sampler);
}

// Two materials share a picture whose file goes and comes back: neither draws it while it is away, both do afterwards. One that names a
// picture the project does not know yet draws it once it does.
JAGE_TEST(streamedassets, a_picture_that_goes_and_comes_back_leaves_and_returns) {
    Env env;
    if (!jage::test::require_graphics_device(env.ok(), "streamed assets")) return;
    ChangedFiles f(env);
    const std::string key = "streaming/texture_0.png";
    f.edit("material_1.material.json", "streaming/texture_1.png", key);
    f.take();
    JAGE_CHECK(f.holds(key));
    std::vector<std::uint8_t> png;
    JAGE_CHECK(jage::platform::read_file(f.file("texture_0.png"), png) && jage::platform::remove_file(f.file("texture_0.png")));
    f.take();
    const bool away = !f.holds(key);
    JAGE_CHECK(jage::platform::write_file(f.file("texture_0.png"), png));
    const std::uint64_t before = f.sa.counters().replaced;
    f.take();
    std::printf("    away %d, back %d, %llu materials bound again\n", away ? 1 : 0, f.holds(key) ? 1 : 0, static_cast<unsigned long long>(f.sa.counters().replaced - before));
    JAGE_CHECK(away && f.holds(key) && f.sa.counters().replaced - before == 2);

    // another branch: the project's list does not know the picture's id, then both come
    const std::string list = jage::platform::join(std::string(env.project.folder()), "assets.manifest.json");
    std::string without, with, id;
    JAGE_CHECK(jage::platform::read_text(list, without) && jage::platform::write_file(f.file("later.png"), png));
    f.take();
    {
        jage::assets::Database db(std::string(env.project.folder()));
        JAGE_CHECK(db.open());
        const auto picture = db.find_path("streaming/later.png");
        JAGE_CHECK(picture != nullptr && jage::platform::read_text(list, with));
        if (picture == nullptr) return;
        id = picture->id.str();
    }
    JAGE_CHECK(jage::platform::remove_file(f.file("later.png")) && jage::platform::write_text(list, without));
    f.edit("material_2.material.json", "streaming/texture_2.png", id);
    f.take();
    JAGE_CHECK(!f.holds(id) && jage::platform::write_file(f.file("later.png"), png) && jage::platform::write_text(list, with));
    f.take();
    JAGE_CHECK(f.holds(id));
}

// A picture under a new path is followed: a later change of it is a change of what the material reads.
JAGE_TEST(streamedassets, a_renamed_picture_is_followed_by_what_reads_it) {
    Env env;
    if (!jage::test::require_graphics_device(env.ok(), "streamed assets")) return;
    jage::assets::Database db(std::string(env.project.folder()));
    JAGE_CHECK(db.open());
    const auto picture = db.find_path("streaming/texture_0.png");
    JAGE_CHECK(picture != nullptr);
    if (picture == nullptr) return;
    ChangedFiles f(env);
    f.edit("material_0.material.json", "streaming/texture_0.png", picture->id.str());
    f.take();
    JAGE_CHECK(jage::platform::rename(f.file("texture_0.png"), f.file("moved.png")));
    f.take();
    const std::uint64_t before = f.sa.counters().replaced;
    std::vector<std::uint8_t> other;
    JAGE_CHECK(jage::platform::read_file(f.file("texture_1.png"), other) && jage::platform::write_file(f.file("moved.png"), other));
    f.take();
    std::printf("    %llu materials bound again after a change of the renamed picture\n", static_cast<unsigned long long>(f.sa.counters().replaced - before));
    JAGE_CHECK(f.sa.counters().replaced - before == 1 && f.holds(picture->id.str()));
}

namespace {
bool write_grey(const std::string& file, std::uint32_t size, std::uint8_t grey) {
    jage::assets::Image img;
    img.width = img.height = size;
    img.format = jage::assets::PixelFormat::RGBA8;
    img.pixels.resize(std::size_t{size} * size * 4, grey);
    return jage::platform::write_file(file, jage::assets::encode_png(img));
}
}  // namespace

// A picture changed again and again, each time in another size: its key keeps one view and one mip chain, and the device one texture.
JAGE_TEST(streamedassets, a_hundred_picture_changes_keep_one_view_and_one_mip_chain_per_key) {
    Env env;
    if (!jage::test::require_graphics_device(env.ok(), "streamed assets")) return;
    ChangedFiles f(env);
    auto& store = env.renderer->textures();
    const std::string picture = "streaming/texture_0.png";
    jage::assets::Database db(std::string(env.project.folder()));
    JAGE_CHECK(db.open());
    const auto change = [&](std::uint32_t i) {
        const std::uint32_t size = i % 2 == 0 ? 64 : 32;
        if (!write_grey(f.file("texture_0.png"), size, static_cast<std::uint8_t>(i))) return false;
        db.scan(jage::assets::ScanMode::Verify);
        const std::uint32_t old = store.find(picture);
        if (!db.save() || !f.sa.refresh(f.error)) return false;
        for (const jage::test::HangDeadline deadline; (f.sa.counters().replacing != 0 || !store.head_whole(picture)) && deadline.open(); jage::platform::sleep_ns(200'000)) f.sa.upload();
        return f.sa.counters().replacing == 0 && store.find(picture) != 0 && store.find(picture) != old && store.size(picture)[0] == size;
    };
    const auto counts = [&] {
        for (std::uint32_t n = 0; n < env.device->frames_in_flight() + 2; ++n) { env.device->begin_frame(); store.tick(); env.device->end_frame(); }
        const jage::rhi::MemoryTotals gpu = env.device->memory_totals();
        return std::array<std::uint64_t, 6>{store.count(), store.view_count(), store.image_bytes(), store.mip_limit_stats().chains, gpu.textures, gpu.texture_bytes};
    };
    JAGE_CHECK(change(0) && store.add_alias("copy", picture));
    const auto before = counts();
    const std::uint32_t mips = store.mip_count(picture);
    for (std::uint32_t i = 1; i <= 100; ++i) {
        if (!change(i)) { std::printf("    change %u: %s\n", i, f.error.c_str()); JAGE_CHECK(false); return; }
        JAGE_CHECK(store.find("copy") == store.find(picture) && store.size("copy") == store.size(picture));
    }
    const auto after = counts();
    for (const auto& c : {before, after})
        std::printf("    %llu textures, %llu views, %llu image bytes, %llu chains; on the device %llu textures of %llu bytes\n",
                    static_cast<unsigned long long>(c[0]), static_cast<unsigned long long>(c[1]), static_cast<unsigned long long>(c[2]),
                    static_cast<unsigned long long>(c[3]), static_cast<unsigned long long>(c[4]), static_cast<unsigned long long>(c[5]));
    JAGE_CHECK(after == before && mips > 1 && store.mip_count(picture) == mips && env.device->gpu_errors() == 0);
    // the limit finds the chain of the last change
    store.stage_mip_limit(1);
    store.wait_mip_limit();
    JAGE_CHECK(store.mip_limit_read());
    env.renderer->submit_texture_uploads();
    store.wait_mip_limit();
    JAGE_CHECK(store.mip_limit_ready() && store.commit_mip_limit() >= 1);
    JAGE_CHECK(store.mip_count(picture) == mips - 1 && store.find("copy") == store.find(picture));
}

// Every picture changed at once: what is made of them and not handed over yet stays within the memory that is free, and with none free they
// still come, one after the other.
JAGE_TEST(streamedassets, a_batch_of_picture_changes_holds_no_more_than_is_free) {
    Env env(false, std::string(JAGE_ASSET_FIXTURES) + "/gray.png");
    if (!jage::test::require_graphics_device(env.ok(), "streamed assets")) return;
    ChangedFiles f(env, "raw");
    const std::size_t count = env.report.materials.size();
    const auto& store = env.renderer->textures();
    constexpr std::uint32_t kSize = 1024;
    std::uint64_t most = 0, replaced = 0, uploaded = 0;
    const auto change = [&](std::uint64_t free, std::uint8_t grey) {
        for (std::size_t i = 0; i < count; ++i) JAGE_CHECK(write_grey(f.file("texture_" + std::to_string(i) + ".png"), kSize, static_cast<std::uint8_t>(grey + i)));
        const jage::test::FreeMemory room(free);
        const rn::StreamedAssetCounters before = f.sa.counters();
        most = 0;
        f.scan();
        for (const jage::test::HangDeadline deadline; f.sa.counters().replacing != 0 && deadline.open(); jage::platform::sleep_ns(200'000)) {
            f.sa.upload();
            const rn::StreamedAssetCounters c = f.sa.counters();
            most = std::max(most, c.copies_in_flight + c.prefab_prepared_bytes);
        }
        const rn::StreamedAssetCounters c = f.sa.counters();
        replaced = c.replaced - before.replaced;
        uploaded = c.loaded_bytes - before.loaded_bytes;
        std::printf("    %.0f MB free: %llu of %zu materials, %.1f MB held at most of %.1f MB\n", static_cast<double>(free) / 1e6, static_cast<unsigned long long>(replaced), count,
                    static_cast<double>(most) / 1e6, static_cast<double>(uploaded) / 1e6);
        JAGE_CHECK(c.replacing == 0 && c.failed == 0 && replaced >= count);
        for (std::size_t i = 0; i < count; ++i) JAGE_CHECK(store.size("streaming/texture_" + std::to_string(i) + ".png")[0] == kSize);
    };
    constexpr std::uint64_t kFree = std::uint64_t{64} << 20;
    change(kFree, 100);
    JAGE_CHECK(uploaded >= 3 * kFree && most <= 2 * kFree);
    change(0, 180);
    JAGE_CHECK(uploaded >= 3 * kFree && most * 4 < uploaded && env.device->gpu_errors() == 0);
}

// Bug: every material read again in the same change as a texture set waited for the last of them, whether it reads the set or not.
JAGE_TEST(streamedassets, a_changed_texture_set_holds_back_its_own_materials_alone) {
    Env env(false, std::string(JAGE_ASSET_FIXTURES) + "/gray.png");
    if (!jage::test::require_graphics_device(env.ok(), "streamed assets")) return;
    ChangedFiles f(env, "raw");
    const std::size_t count = env.report.materials.size();
    JAGE_CHECK(count > 2 && jage::platform::write_text(f.file("texture_0.textureset.json"), R"({"format": "jage-textureset", "version": 1, "name": "texture_0",
        "maps": [{"file": "texture_0.png", "map": "color"}, {"file": "texture_1.png", "map": "roughness"}]})"));
    f.take();
    for (std::size_t i = 0; i < count; ++i) JAGE_CHECK(write_grey(f.file("texture_" + std::to_string(i) + ".png"), 256, static_cast<std::uint8_t>(40 + i)));
    const std::uint64_t before = f.sa.counters().replaced;
    const jage::test::FreeMemory none(0);  // one after the other
    f.scan();
    std::set<std::uint64_t> steps;
    for (const jage::test::HangDeadline deadline; f.sa.counters().replacing != 0 && deadline.open(); jage::platform::sleep_ns(200'000)) { f.sa.upload(); steps.insert(f.sa.counters().replaced - before); }
    std::printf("    %zu materials in %zu steps\n", count, steps.size());
    JAGE_CHECK(f.sa.counters().replacing == 0 && f.sa.counters().failed == 0 && steps.size() > 2);
}

// A loose project without an editor: the reader finds the changed file, imports it and brings it, and no frame waits for that.
JAGE_TEST(streamedassets, a_watched_project_takes_a_changed_picture_over_without_an_editor) {
    Env env;
    if (!jage::test::require_graphics_device(env.ok(), "streamed assets")) return;
    ChangedFiles f(env);
    auto& store = env.renderer->textures();
    const std::string picture = "streaming/texture_0.png";
    const std::uint32_t old = store.find(picture);
    f.sa.watch_project();
    JAGE_CHECK(old != 0 && write_grey(f.file("texture_0.png"), 64, 250));
    const std::uint64_t waits = jage::core::frame_load_waits().count;
    for (const jage::test::HangDeadline deadline; store.find(picture) == old && deadline.open(); jage::platform::sleep_ns(1'000'000)) {
        const jage::core::FrameThread frame("watch");
        JAGE_CHECK(f.sa.poll(f.error));
        f.sa.upload(rn::FrameTime::of_frame(16'666'667, 0));
    }
    JAGE_CHECK(store.find(picture) != 0 && store.find(picture) != old && store.size(picture)[0] == 64);
    JAGE_CHECK(jage::core::frame_load_waits().count == waits);
}

// Every material and picture changed at once: a step that replaces several looks for unread textures once, and none stays behind.
JAGE_TEST(streamedassets, a_burst_of_changes_sweeps_the_textures_once_a_step) {
    Env env;
    if (!jage::test::require_graphics_device(env.ok(), "streamed assets")) return;
    const std::size_t count = env.report.materials.size();
    ChangedFiles f(env);
    const std::size_t held = env.renderer->asset_counts().textures;
    std::vector<std::uint8_t> first, last;
    JAGE_CHECK(count >= 4 && jage::platform::read_file(f.file("texture_0.png"), first) && jage::platform::read_file(f.file("texture_" + std::to_string(count - 1) + ".png"), last));
    for (std::size_t i = 0; i < count; ++i) {
        f.edit("material_" + std::to_string(i) + ".material.json", "\"_BaseColor\"", "\"_Cutoff\": 0.25, \"_BaseColor\"");
        JAGE_CHECK(jage::platform::write_file(f.file("texture_" + std::to_string(i) + ".png"), i % 2 == 0 ? last : first));
    }
    const std::uint64_t replaced = f.sa.counters().replaced, sweeps = env.renderer->asset_counts().texture_sweeps;
    f.scan();
    for (const jage::test::HangDeadline deadline; f.sa.counters().ready < count && deadline.open();) jage::platform::sleep_ns(200'000);
    std::uint64_t binding = 0;  // the steps that replaced any
    for (const jage::test::HangDeadline deadline; f.sa.counters().replacing != 0 && deadline.open(); jage::platform::sleep_ns(200'000)) {
        const std::uint64_t before = f.sa.counters().replaced;
        f.sa.upload();
        binding += f.sa.counters().replaced != before ? 1 : 0;
    }
    const std::uint64_t swept = env.renderer->asset_counts().texture_sweeps - sweeps;
    std::printf("    %llu of %zu materials replaced in %llu steps with %llu sweeps, %zu textures before, %zu after\n", static_cast<unsigned long long>(f.sa.counters().replaced - replaced), count,
                static_cast<unsigned long long>(binding), static_cast<unsigned long long>(swept), held, env.renderer->asset_counts().textures);
    JAGE_CHECK(f.sa.counters().replaced - replaced >= count && swept >= 1 && swept <= binding && binding < count && env.renderer->asset_counts().textures == held);
}

// A material that fails keeps drawing what it had; the pictures replaced for others meanwhile do not pile up behind it.
JAGE_TEST(streamedassets, a_failed_material_holds_no_replaced_picture_but_its_own) {
    Env env;
    if (!jage::test::require_graphics_device(env.ok(), "streamed assets")) return;
    ChangedFiles f(env);
    f.edit("material_0.material.json", "streaming/texture_0.png", "streaming/texture_1.png");
    f.take();
    const std::size_t shared = env.renderer->asset_counts().textures;
    std::string good;
    JAGE_CHECK(jage::platform::read_text(f.file("material_0.material.json"), good) && jage::platform::write_text(f.file("material_0.material.json"), "not json"));
    std::vector<std::uint8_t> a, b;
    JAGE_CHECK(jage::platform::read_file(f.file("texture_1.png"), a) && jage::platform::read_file(f.file("texture_2.png"), b));
    const auto change = [&](const std::vector<std::uint8_t>& png) {
        JAGE_CHECK(jage::platform::write_file(f.file("texture_1.png"), png));
        const std::string folder(env.project.folder());
        const std::string_view scan[] = {"assets", "scan", "--project", folder};
        jage::platform::ProcessResult res;
        const std::uint64_t before = f.sa.counters().replaced;
        JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, scan, res) && f.sa.refresh(f.error));
        for (const jage::test::HangDeadline deadline; f.sa.counters().replaced == before && deadline.open();) { f.sa.upload(); jage::platform::sleep_ns(200'000); }
        f.sa.upload();
    };
    change(b);
    const std::size_t held = env.renderer->asset_counts().textures;
    for (int i = 0; i < 3; ++i) change(i % 2 == 0 ? a : b);
    const std::size_t after = env.renderer->asset_counts().textures;
    JAGE_CHECK(jage::platform::write_text(f.file("material_0.material.json"), good));
    f.take();
    std::printf("    %zu textures with a failed material, %zu after three more changes, %zu once it is right again\n", held, after, env.renderer->asset_counts().textures);
    JAGE_CHECK(after == held && env.renderer->asset_counts().textures == shared && f.holds("streaming/texture_1.png"));
}

namespace {
// 48 materials that name three pictures between them, each material in another order of the list than its picture's others.
struct SharedPictures {
    static constexpr std::size_t kPictures = 3;
    Env env;
    std::string error;
    explicit SharedPictures(WrapDevice wrap = nullptr) : env(false, std::string(JAGE_ASSET_FIXTURES) + "/model/crate_albedo.png", false, wrap) {
        if (!env.ok()) return;
        for (std::size_t i = kPictures; i < env.report.materials.size(); ++i) {
            const std::string path = file("material_" + std::to_string(i) + ".material.json"), own = "streaming/texture_" + std::to_string(i) + ".png";
            std::string text;
            JAGE_CHECK(jage::platform::read_text(path, text));
            const std::size_t at = text.find(own);
            JAGE_CHECK(at != std::string::npos);
            if (at != std::string::npos) JAGE_CHECK(jage::platform::write_text(path, text.replace(at, own.size(), picture(i % kPictures))));
        }
        scan();
    }
    [[nodiscard]] static std::string picture(std::size_t i) { return "streaming/texture_" + std::to_string(i) + ".png"; }
    [[nodiscard]] std::string file(const std::string& name) const { return jage::platform::join(std::string(env.project.folder()), "assets/streaming/" + name); }
    [[nodiscard]] bool holds(std::size_t i) const { return env.renderer->textures().find(picture(i)) != 0; }
    void scan() const {
        const std::string folder(env.project.folder());
        const std::string_view args[] = {"assets", "scan", "--project", folder};
        jage::platform::ProcessResult res;
        JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, args, res));
    }
    // The renderer without anything streamed, as before the first loader.
    void clear() const {
        (void)env.renderer->release_all_streamed();
        for (std::size_t i = 0; i < kPictures; ++i) JAGE_CHECK(!holds(i));
    }
    template <class Done> static bool until(const Done& done) {
        for (const jage::test::HangDeadline deadline; !done(); jage::platform::sleep_ns(200'000)) if (!deadline.open()) return false;
        return true;
    }
    void bind(rn::StreamedAssets& sa, std::uint32_t chunk) const { JAGE_CHECK(until([&] { sa.upload(); return sa.ready(chunk); })); }
};
}  // namespace

// N materials over M pictures: M reads, with the pictures derived first and from the cache, while every material still waits, while they are
// bound one by one, beside a picture the caller has bound, and in two loaders of one renderer.
JAGE_TEST(streamedassets, a_picture_is_read_once_for_all_the_materials_that_name_it) {
    SharedPictures p;
    if (!jage::test::require_graphics_device(p.env.ok(), "streamed assets")) return;
    const std::vector<std::uint64_t>& materials = p.env.report.materials;
    const std::size_t n = materials.size(), m = SharedPictures::kPictures;
    JAGE_CHECK(n == 48);
    // what the loaders make for one material of each picture
    const auto loaded_bytes = [&] {
        std::uint64_t bytes = 0;
        {
            rn::StreamedAssets sa(*p.env.renderer, p.env.project);
            JAGE_CHECK(sa.start(p.error));
            sa.want(1, std::span(materials).first(m));
            JAGE_CHECK(SharedPictures::until([&] { return sa.counters().ready == m; }));
            bytes = sa.counters().loaded_bytes;
            p.bind(sa, 1);
        }
        p.clear();
        return bytes;
    };
    std::uint64_t each = 0;
    for (const bool cached : {false, true}) {
        {
            rn::StreamedAssets sa(*p.env.renderer, p.env.project);
            JAGE_CHECK(sa.start(p.error));
            sa.want(1, materials);
            JAGE_CHECK(SharedPictures::until([&] { return sa.counters().ready == n; }));
            const rn::StreamedAssetCounters waiting = sa.counters();
            p.bind(sa, 1);
            const rn::StreamedAssetCounters bound = sa.counters();
            std::printf("    %s: %zu materials over %zu pictures: %llu read, %llu shared, %llu bytes on the device, %llu derived\n", cached ? "from the cache" : "derived", n, m,
                        static_cast<unsigned long long>(waiting.textures_read), static_cast<unsigned long long>(waiting.textures_shared),
                        static_cast<unsigned long long>(waiting.loaded_bytes), static_cast<unsigned long long>(waiting.derivations_ended));
            JAGE_CHECK(waiting.textures_read == m && waiting.textures_shared == n - m && waiting.textures_loaded == m && waiting.prefab_prepared_bytes == 0);
            JAGE_CHECK(cached ? waiting.derivations_ended == 0 : waiting.derivations_ended != 0 && waiting.derivations_ended <= m);  // the pictures are alike
            JAGE_CHECK(bound.prefab_prepared_bytes == 0 && bound.failed == 0);
            each = waiting.loaded_bytes;
        }
        p.clear();
        JAGE_CHECK(each != 0 && each == loaded_bytes());
    }
    {
        // one material at a time, so the store holds every picture but the first of each when it is asked for
        rn::StreamedAssets sa(*p.env.renderer, p.env.project);
        JAGE_CHECK(sa.start(p.error));
        for (std::uint32_t i = 0; i < n; ++i) { sa.want(i, std::span(&materials[i], 1)); p.bind(sa, i); }
        std::printf("    one after the other: %llu read\n", static_cast<unsigned long long>(sa.counters().textures_read));
        JAGE_CHECK(sa.counters().textures_read == m && sa.counters().textures_shared == n - m);
    }
    p.clear();
    {
        const std::uint8_t grey[4] = {128, 128, 128, 255};
        JAGE_CHECK(p.env.renderer->textures().add_rgba8(SharedPictures::picture(0), 1, 1, grey, true) != 0);
        rn::StreamedAssets a(*p.env.renderer, p.env.project), b(*p.env.renderer, p.env.project);
        JAGE_CHECK(a.start(p.error) && b.start(p.error));
        a.want(1, std::span(materials).first(n / 2));
        b.want(1, std::span(materials).subspan(n / 2));
        JAGE_CHECK(SharedPictures::until([&] { return a.counters().ready + b.counters().ready == n; }));
        const std::uint64_t read = a.counters().textures_read + b.counters().textures_read, bytes = a.counters().loaded_bytes + b.counters().loaded_bytes;
        p.bind(b, 1);
        p.bind(a, 1);
        std::printf("    two loaders beside a bound picture: %llu read\n", static_cast<unsigned long long>(read));
        JAGE_CHECK(read == m - 1 && bytes * m == each * (m - 1));
        JAGE_CHECK(p.env.renderer->textures().size(SharedPictures::picture(0))[0] == 1 && a.counters().prefab_prepared_bytes + b.counters().prefab_prepared_bytes == 0);
        JAGE_CHECK(a.counters().textures_read + b.counters().textures_read == read);
    }
}

// No frame runs: the loader threads read, decode and copy every texture all the same, and more bytes than are
// free at once. One step then binds them all.
JAGE_TEST(streamedassets, loader_threads_finish_every_texture_while_no_frame_runs) {
    constexpr std::uint64_t kFree = std::uint64_t{64} << 20;
    const jage::test::FreeMemory free(kFree);
    Env env(false, {}, true);
    if (!jage::test::require_graphics_device(env.ok(), "streamed assets")) return;
    rn::StreamedAssets sa(*env.renderer, env.project);
    std::string error;
    sa.set_texture_profile("raw");
    JAGE_CHECK(sa.start(error));
    const std::vector<std::uint64_t>& materials = env.report.materials;
    const std::uint64_t frame = env.device->frame_index();
    const std::int64_t t0 = jage::platform::monotonic_ns();
    sa.want(1, materials);
    rn::StreamedAssetCounters c;
    for (const jage::test::HangDeadline deadline; deadline.open() && ((c = sa.counters()).ready < materials.size() || c.copies_in_flight != 0);) jage::platform::sleep_ns(200'000);
    const double loaded = static_cast<double>(jage::platform::monotonic_ns() - t0) / 1e6;
    std::printf("    %u of %zu materials and %llu textures of %.1f MB ready after %.1f ms without a frame\n", c.ready, materials.size(), static_cast<unsigned long long>(c.textures_loaded),
                static_cast<double>(c.loaded_bytes) / 1e6, loaded);
    JAGE_CHECK(c.ready == materials.size() && materials.size() > 64 && c.loaded_bytes > kFree);
    JAGE_CHECK(env.device->frame_index() == frame && c.prefab_prepared_bytes == 0 && c.copies_in_flight == 0 && c.bound == 0);
    sa.upload();
    JAGE_CHECK(sa.ready(1) && sa.counters().failed == 0 && env.device->gpu_errors() == 0);
}

// More meshes than the frame's thread was ever given at once, every fourth with a skin, are made while it stands still; one step binds them.
JAGE_TEST(streamedassets, loader_threads_finish_every_mesh_and_skin_while_no_frame_runs) {
    namespace a = jage::assets;
    Env env;
    if (!jage::test::require_graphics_device(env.ok(), "streamed assets")) return;
    const std::string folder(env.project.folder());
    JAGE_CHECK(jage::platform::write_file(folder + "/assets/all.glb", a::save_glb(many_meshes(96))));
    jage::platform::ProcessResult res;
    const std::string_view scan[] = {"assets", "scan", "--project", folder};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, scan, res));
    a::Database db(folder);
    JAGE_CHECK(db.open());
    const auto rec = db.find_path("all.glb");
    JAGE_CHECK(rec != nullptr);
    if (rec == nullptr) return;
    std::vector<std::uint64_t> ids;
    for (const a::SubAsset& sub : rec->subassets) if (sub.name.starts_with("mesh:")) ids.push_back(sub.id.value);
    std::uint64_t each = 0;
    {
        rn::StreamedAssets sa(*env.renderer, env.project);
        std::string error;
        JAGE_CHECK(sa.start(error));
        const std::uint64_t frame = env.device->frame_index();
        sa.want(1, ids);
        rn::StreamedAssetCounters c;
        for (const jage::test::HangDeadline deadline; deadline.open() && ((c = sa.counters()).ready < ids.size() || c.copies_in_flight != 0);) jage::platform::sleep_ns(200'000);
        JAGE_CHECK(ids.size() == 96 && c.ready == ids.size() && c.bound == 0 && c.prefab_prepared_bytes == 0 && env.device->frame_index() == frame);
        each = c.loaded_bytes;
        sa.upload();
        std::size_t skins = 0, bound = 0;
        for (const std::uint64_t id : ids) { skins += env.renderer->has_skin(rn::mesh_part_key(id, 0)) ? 1u : 0u; bound += env.renderer->bound_mesh(id) != 0 ? 1u : 0u; }
        std::printf("    %u of %zu meshes made without a frame, %zu bound in one step, %zu skins, %llu bytes\n", c.ready, ids.size(), bound, skins, static_cast<unsigned long long>(each));
        JAGE_CHECK(sa.ready(1) && bound == ids.size() && skins == 24 && sa.counters().failed == 0 && env.device->gpu_errors() == 0 && each != 0);
        // a stream that comes when all of it is bound uses it and makes nothing again
        rn::StreamedAssets late(*env.renderer, env.project);
        JAGE_CHECK(late.start(error));
        late.want(1, ids);
        for (const jage::test::HangDeadline deadline; deadline.open() && !late.ready(1);) {
            late.upload({.left_ns = 0});
            jage::platform::sleep_ns(200'000);
        }
        c = late.counters();
        std::printf("    a later stream: %llu bound, %llu bytes made\n", static_cast<unsigned long long>(c.bound), static_cast<unsigned long long>(c.loaded_bytes));
        JAGE_CHECK(late.ready(1) && c.bound == ids.size() && c.loaded_bytes == 0 && c.resident_bytes == 0 && c.failed == 0);
    }
    (void)env.renderer->release_all_streamed();
    // two streams of the renderer want all of them at once: each mesh is made by one of the two and bound for both
    rn::StreamedAssets two[] = {rn::StreamedAssets(*env.renderer, env.project), rn::StreamedAssets(*env.renderer, env.project)};
    std::string error;
    for (rn::StreamedAssets& sa : two) { JAGE_CHECK(sa.start(error)); sa.want(1, ids); }
    for (const jage::test::HangDeadline deadline; deadline.open() && !(two[0].ready(1) && two[1].ready(1));) {
        for (rn::StreamedAssets& sa : two) sa.upload({.left_ns = 0});
        jage::platform::sleep_ns(200'000);
    }
    const std::uint64_t made = two[0].counters().loaded_bytes, beside = two[1].counters().loaded_bytes;
    std::printf("    two streams: %llu and %llu bytes made\n", static_cast<unsigned long long>(made), static_cast<unsigned long long>(beside));
    JAGE_CHECK(two[0].ready(1) && two[1].ready(1) && made + beside == each && two[0].counters().failed + two[1].counters().failed == 0);
    const auto bound = [&] {
        std::size_t n = 0;
        for (const std::uint64_t id : ids) n += env.renderer->bound_mesh(id) != 0 ? 1u : 0u;
        return n;
    };
    for (rn::StreamedAssets& sa : two) {  // the first one that lets go takes none along, the second takes all
        JAGE_CHECK(bound() == ids.size());
        sa.release(1);
        for (rn::StreamedAssets& each_one : two) each_one.upload();
    }
    JAGE_CHECK(bound() == 0);
}

// The copies of a picture fail once: it is loaded again and bound. They fail each time: its materials are bound without it and nobody waits for ever.
JAGE_TEST(streamedassets, a_picture_whose_copies_fail_is_loaded_again_and_holds_nobody_up) {
    SharedPictures p(&CopyQueueDevice::wrap);
    if (!jage::test::require_graphics_device(p.env.ok(), "streamed assets")) return;
    auto& device = static_cast<CopyQueueDevice&>(*p.env.device);
    for (const std::uint32_t refused : {1u, 1'000'000u}) {
        {
            rn::StreamedAssets sa(*p.env.renderer, p.env.project);
            sa.set_texture_profile("raw");
            JAGE_CHECK(sa.start(p.error));
            device.refuse.store(refused);
            const std::uint64_t errors = jage::core::diagnostic_counts().error;
            sa.want(1, p.env.report.materials);
            p.bind(sa, 1);
            JAGE_CHECK(SharedPictures::until([&] { return sa.counters().copies_in_flight == 0; }));
            const rn::StreamedAssetCounters c = sa.counters();
            const std::uint32_t left = device.refuse.exchange(0);
            // each material bound without its picture is an error, also where another one loads the picture again
            JAGE_CHECK((jage::core::diagnostic_counts().error == errors) == (refused == 1));
            std::printf("    %u copies refused: %llu pictures read, %u materials bound\n", refused - left, static_cast<unsigned long long>(c.textures_read), c.materials);
            JAGE_CHECK(left < refused && c.bound == p.env.report.materials.size() && c.textures_read > SharedPictures::kPictures && c.copies_in_flight == 0);
            for (std::size_t i = 0; i < SharedPictures::kPictures; ++i) {
                JAGE_CHECK(p.holds(i) == (refused == 1));
                std::vector<std::uint8_t> png;
                jage::assets::Image image;
                JAGE_CHECK(jage::platform::read_file(p.file("texture_" + std::to_string(i) + ".png"), png) && jage::assets::decode_image_rgba8(png, image, p.error));
                const jage::rhi::TextureHandle texture = p.env.renderer->textures().texture(SharedPictures::picture(i));
                if (refused == 1) JAGE_CHECK(jage::renderer_test::texels(device, texture, 0, image.width, image.height) == image.pixels);
            }
        }
        p.clear();
    }
}

// A picture's file changes while the copies of what it held run: what draws in the end is the new file.
JAGE_TEST(streamedassets, a_picture_that_changes_while_its_copies_run_ends_as_the_new_file) {
    SharedPictures p(&CopyQueueDevice::wrap);
    if (!jage::test::require_graphics_device(p.env.ok(), "streamed assets")) return;
    auto& device = static_cast<CopyQueueDevice&>(*p.env.device);
    rn::StreamedAssets sa(*p.env.renderer, p.env.project);
    sa.set_texture_profile("raw");
    JAGE_CHECK(sa.start(p.error));
    device.hold.store(true);
    sa.want(1, p.env.report.materials);
    const bool loaders = p.env.device->capabilities().binding != jage::rhi::BindingModel::TextureSlots;
    JAGE_CHECK(SharedPictures::until([&] { const auto c = sa.counters(); return c.ready == c.in_flight && (!loaders || c.textures_loaded == SharedPictures::kPictures); }));
    std::vector<std::uint8_t> png;
    jage::assets::Image image;
    JAGE_CHECK(jage::platform::read_file(std::string(JAGE_ASSET_FIXTURES) + "/gray.png", png) && jage::assets::decode_image_rgba8(png, image, p.error));
    JAGE_CHECK(jage::platform::write_file(p.file("texture_0.png"), png));
    p.scan();
    JAGE_CHECK(sa.refresh(p.error) && (!loaders || !sa.ready(1)));
    device.hold.store(false);
    JAGE_CHECK(SharedPictures::until([&] { sa.upload(); const auto c = sa.counters(); return sa.ready(1) && c.replacing == 0 && c.in_flight == 0; }));
    JAGE_CHECK(jage::renderer_test::texels(device, p.env.renderer->textures().texture(SharedPictures::picture(0)), 0, image.width, image.height) == image.pixels);
    JAGE_CHECK(sa.counters().failed == 0 && device.gpu_errors() == 0);
}

namespace {
// A figure of two meshes on one joint. In its other form it is authored elsewhere, bound elsewhere and larger.
jage::assets::Model two_part_figure(bool other) {
    namespace a = jage::assets;
    a::Model model;
    a::NodeData root, hip;
    root.name = "Armature";
    root.children = {1, 2, 3};
    hip.name = "hip";
    hip.parent = 0;
    model.nodes = {root, hip};
    model.roots = {0};
    a::SkinData skin;
    skin.joints = {1};
    skin.inverse_bind.resize(1);
    skin.skeleton_root = 1;
    const float at = other ? 3.0f : 0.0f;
    skin.inverse_bind[0].m[12] = -at;
    model.skins = {skin};
    for (int m = 0; m < 2; ++m) {
        a::MeshPrimitive box = rn::make_cube(other ? 0.7f : 0.4f);
        for (auto& v : box.positions) { v.x += at; v.y += m == 0 ? -0.5f : 0.5f; }
        for (std::size_t v = 0; v < box.positions.size(); ++v) {
            box.joints.insert(box.joints.end(), {0, 0, 0, 0});
            box.weights.insert(box.weights.end(), {1, 0, 0, 0});
        }
        box.bounds_min = {at - 1, -1, -1};
        box.bounds_max = {at + 1, 1, 1};
        model.meshes.push_back(a::MeshData{m == 0 ? "Body" : "Head", {box}});
        a::NodeData part;
        part.name = m == 0 ? "BodyNode" : "HeadNode";
        part.parent = 0;
        part.mesh = m;
        part.skin = 0;
        model.nodes.push_back(part);
    }
    return model;
}
}  // namespace

// Bug: the pose went over to a changed model while its mesh was still being copied, and each mesh of a figure changed in a frame of its own.
JAGE_TEST(streamedassets, a_moving_figure_that_changes_is_drawn_whole_as_the_old_or_as_the_new_one) {
    namespace a = jage::assets;
    Env env(false, {}, false, &CopyQueueDevice::wrap_card);
    if (!jage::test::require_graphics_device(env.ok(), "streamed assets")) return;
    auto& device = static_cast<CopyQueueDevice&>(*env.device);
    rn::Renderer& r = *env.renderer;
    const std::string folder(env.project.folder());
    std::string error;
    const auto import = [&](bool other) {
        JAGE_CHECK(jage::platform::write_file(folder + "/assets/figure.glb", a::save_glb(two_part_figure(other))));
        jage::platform::ProcessResult res;
        const std::string_view scan[] = {"assets", "scan", "--project", folder};
        JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, scan, res) && res.exit_code == 0);
    };
    import(false);
    std::vector<std::uint64_t> ids;
    {
        a::Database db(folder);
        JAGE_CHECK(db.open());
        const auto rec = db.find_path("figure.glb");
        JAGE_CHECK(rec != nullptr);
        if (rec == nullptr) return;
        for (const a::SubAsset& sub : rec->subassets) if (sub.name.starts_with("mesh:")) ids.push_back(sub.id.value);
    }
    JAGE_CHECK(ids.size() == 2);
    if (ids.size() != 2) return;
    jage::ecs::World w;
    const jage::ecs::TypeId camera_types[] = {jage::ecs::type_id<sc::Transform>(), jage::ecs::type_id<rn::Camera>()};
    w.get<sc::Transform>(w.create(camera_types))->position = {0, 0, 5};
    const jage::ecs::TypeId types[] = {jage::ecs::type_id<sc::Transform>(), jage::ecs::type_id<rn::MeshRenderer>(), jage::ecs::type_id<rn::SkinnedMesh>()};
    for (const std::uint64_t id : ids) w.get<rn::MeshRenderer>(w.create(types))->mesh.id = id;
    // the joint stands to the left in the old rig and to the right in the new one, and sways in both
    std::array<std::atomic<bool>, 2> changed{};
    int phase = 0;
    r.set_pose_source([&](const jage::ecs::World&, jage::ecs::Entity, std::uint64_t mesh, std::span<rn::Mat4> bones) {
        if (bones.empty()) return false;
        bones[0] = rn::Mat4::translation((changed[mesh == ids[0] ? 0 : 1].load() ? 0.8f : -0.8f) + 0.15f * static_cast<float>(phase), 0, 0);
        return true;
    });
    std::atomic<int> read{0};
    std::atomic<bool> second{false};
    rn::StreamedAssets sa(r, env.project);
    sa.set_model_reader([&](const rn::StreamedAssets::ReloadedMesh& mesh) -> std::function<void()> {
        if (read.fetch_add(1) == 1) while (!second.load()) jage::platform::sleep_ns(200'000);
        return [&changed, part = mesh.mesh == ids[0] ? 0u : 1u] { changed[part].store(true); };
    });
    JAGE_CHECK(sa.start(error));
    sa.want(1, ids);
    std::vector<std::uint64_t> steps;
    env.drain(sa, 1, {}, steps);
    rn::RenderSettings rs;
    rs.width = 160;
    rs.height = 90;
    using Picture = std::vector<std::uint8_t>;
    const auto draw = [&] {
        Picture px;
        w.advance_tick();
        JAGE_CHECK(r.render_to_image(w, rs, px, error));
        return px;
    };
    constexpr int kPhases = 4;
    const auto four = [&] {
        for (int i = 0; i < 3 * kPhases; ++i) { phase = i % kPhases; (void)draw(); }
        std::array<Picture, kPhases> all;
        for (phase = 0; phase < kPhases; ++phase) all[static_cast<std::size_t>(phase)] = draw();
        return all;
    };
    const std::array<Picture, kPhases> old = four();
    JAGE_CHECK(old == four() && old[0] != old[1]);
    device.hold.store(true);
    import(true);
    JAGE_CHECK(sa.refresh(error));
    std::vector<std::pair<int, Picture>> seen;
    const auto frame = [&](int n) {
        phase = n % kPhases;
        sa.publish_models();
        sa.upload();
        seen.emplace_back(phase, draw());
    };
    int n = 0;
    // one mesh is read and the other is not; then both are made and their copies run; then the copies end
    for (const jage::test::HangDeadline deadline; read.load() < 2 && deadline.open();) frame(n++);
    for (int i = 0; i < 12; ++i) frame(n++);
    device.hold.store(false);
    for (int i = 0; i < 12; ++i) { jage::platform::sleep_ns(2'000'000); frame(n++); }
    device.hold.store(true);
    second.store(true);
    for (const jage::test::HangDeadline deadline; sa.counters().ready < 1 && deadline.open();) frame(n++);
    for (int i = 0; i < 12; ++i) frame(n++);
    device.hold.store(false);
    for (const jage::test::HangDeadline deadline; sa.counters().replacing != 0 && deadline.open();) frame(n++);
    for (int i = 0; i < 12; ++i) frame(n++);
    const std::array<Picture, kPhases> now = four();
    JAGE_CHECK(now == four() && changed[0].load() && changed[1].load() && sa.counters().failed == 0 && device.gpu_errors() == 0);
    std::size_t as_old = 0, as_new = 0, back = 0, mixed = 0;
    for (const auto& [p, px] : seen) {
        const std::size_t at = static_cast<std::size_t>(p);
        JAGE_CHECK(old[at] != now[at]);
        if (px == now[at]) ++as_new;
        else if (px == old[at]) { ++as_old; back += as_new != 0 ? 1u : 0u; }
        else ++mixed;
    }
    std::printf("    %zu frames: %zu as before, %zu as after, %zu back, %zu neither\n", seen.size(), as_old, as_new, back, mixed);
    JAGE_CHECK(mixed == 0 && back == 0 && as_old > 24 && as_new >= 12);
    r.set_pose_source({});
}

// The device is lost in the middle of a load, once with a frame that goes on and once with a stream that ends: nobody waits for ever.
JAGE_TEST(streamedassets, a_device_lost_in_the_middle_of_a_load_holds_nobody_up) {
    Env env(false, {}, true, &CopyQueueDevice::wrap);
    if (!jage::test::require_graphics_device(env.ok(), "streamed assets")) return;
    auto& device = static_cast<CopyQueueDevice&>(*env.device);
    for (const bool ends : {false, true}) {
        rn::StreamedAssets sa(*env.renderer, env.project);
        std::string error;
        JAGE_CHECK(sa.start(error));
        sa.want(1, env.ids());
        for (const jage::test::HangDeadline deadline; sa.counters().loaded_bytes == 0 && deadline.open();) jage::platform::sleep_ns(50'000);
        device.gone.store(true);
        if (ends) break;
        for (const jage::test::HangDeadline deadline; !sa.ready(1) && deadline.open();) { sa.upload(); jage::platform::sleep_ns(200'000); }
        JAGE_CHECK(SharedPictures::until([&] { return sa.counters().copies_in_flight == 0; }));
        const rn::StreamedAssetCounters c = sa.counters();
        std::printf("    lost after %llu textures: %llu assets bound, %llu failed\n", static_cast<unsigned long long>(c.textures_loaded), static_cast<unsigned long long>(c.bound), static_cast<unsigned long long>(c.failed));
        JAGE_CHECK(sa.ready(1) && c.bound == env.ids().size() && c.copies_in_flight == 0);
        sa.close();
        (void)env.renderer->release_all_streamed();
        device.gone.store(false);
    }
}

// Meshes and materials are read by several loaders at once, not by one thread after another.
JAGE_TEST(streamedassets, assets_are_read_side_by_side) {
    Env env;
    if (!jage::test::require_graphics_device(env.ok(), "streamed assets")) return;
    rn::StreamedAssets sa(*env.renderer, env.project);
    std::string error;
    JAGE_CHECK(sa.start(error));
    rn::StreamedAssets::hold_reads(true);
    sa.want(1, env.ids());
    const std::uint64_t many = std::min<std::uint64_t>(env.ids().size(), 2);
    for (const jage::test::HangDeadline deadline; sa.counters().reads_held < many && deadline.open();) jage::platform::sleep_ns(1'000'000);
    const std::uint64_t held = sa.counters().reads_held;
    rn::StreamedAssets::hold_reads(false);
    std::printf("    %llu reads at once of %zu assets\n", static_cast<unsigned long long>(held), env.ids().size());
    JAGE_CHECK(many == 2 && held >= many);
    std::vector<std::uint64_t> steps;
    env.drain(sa, 1, {}, steps);
    JAGE_CHECK(sa.ready(1) && sa.counters().failed == 0 && env.device->gpu_errors() == 0);
}

JAGE_TEST(streamedassets, a_waiting_material_leaves_room_for_the_document_it_needs) {
    Env env;
    if (!jage::test::require_graphics_device(env.ok(), "streamed assets")) return;
    rn::StreamedAssets sa(*env.renderer, env.project);
    std::string error;
    JAGE_CHECK(sa.start(error) && !env.report.materials.empty());
    if (env.report.materials.empty()) return;
    // Reads ahead of the frame taking the index decode a document on its own.
    sa.refresh_beside();
    const std::uint64_t material = env.report.materials.front();
    sa.want_assets({&material, 1});
    for (const jage::test::HangDeadline limit; !sa.arrived() && limit.open();) jage::platform::sleep_ns(200'000);
    JAGE_CHECK(sa.arrived() && sa.assets_pending() == 1);
    const jage::test::FreeMemory none(0);
    const auto request = [&](std::uint64_t serial) {
        rn::AwaitedDocument doc;
        doc.scene = "main";
        doc.document = std::make_shared<sc::Document>();
        doc.effects = false;
        doc.serial = serial;
        sa.want_document(std::move(doc));
    };
    rn::StreamedAssets::hold_reads(true);
    request(1);
    for (const jage::test::HangDeadline limit; sa.counters().reads_held == 0 && limit.open();) jage::platform::sleep_ns(200'000);
    JAGE_CHECK(sa.assets_pending() == 3);
    request(2);
    const auto pending = sa.assets_pending();
    rn::StreamedAssets::hold_reads(false);
    // A part already being read stays with the first request. A part still queued is superseded.
    JAGE_CHECK(pending == 4 || pending == 5);
    for (const jage::test::HangDeadline limit(10); sa.assets_pending() != 0 && limit.open();) {
        sa.upload();
        jage::platform::sleep_ns(200'000);
    }
    const auto c = sa.counters();
    std::printf("    material and two document requests: %zu pending before uploads, %llu prepared, %u pending\n", pending, static_cast<unsigned long long>(c.prepared), c.assets_pending);
    JAGE_CHECK(c.documents == 2 && c.assets_pending == 0 && c.prepared == pending && c.failed == 0);
    JAGE_CHECK(env.renderer->bound_material(material) != 0xFFFFFFFFu && sa.poll(error) && !sa.index_under_way());
}

// The system has nothing free: what is loaded goes through one by one, and all of it arrives.
JAGE_TEST(streamedassets, everything_loads_with_no_memory_free) {
    const jage::test::FreeMemory none(0);
    Env env(false, {}, true);
    if (!jage::test::require_graphics_device(env.ok(), "streamed assets")) return;
    rn::StreamedAssets sa(*env.renderer, env.project);
    std::string error;
    sa.set_texture_profile("raw");
    JAGE_CHECK(sa.start(error));
    sa.want(1, env.ids());
    std::uint64_t most = 0;
    for (const jage::test::HangDeadline deadline; !sa.ready(1) && deadline.open();) {
        sa.upload();
        const rn::StreamedAssetCounters c = sa.counters();
        most = std::max(most, c.copies_in_flight);
        jage::platform::sleep_ns(100'000);
    }
    std::printf("    %zu assets, %.1f MB on their way at most of %.1f MB\n", env.ids().size(), static_cast<double>(most) / 1e6, static_cast<double>(sa.counters().loaded_bytes) / 1e6);
    JAGE_CHECK(sa.ready(1) && sa.counters().failed == 0 && most * 4 < sa.counters().loaded_bytes && env.device->gpu_errors() == 0);
}

// Loading holds what is free when a frame's thread waits for a chunk: its mesh passes the pictures that wait for room.
JAGE_TEST(streamedassets, a_chunk_a_frame_waits_for_passes_what_waits_for_memory) {
    std::optional<jage::test::FreeMemory> none(std::in_place, 0);
    std::mutex rest;
    Env env(false, {}, true, &CopyQueueDevice::wrap_card);
    if (!jage::test::require_graphics_device(env.ok(), "streamed assets")) return;
    auto& device = static_cast<CopyQueueDevice&>(*env.device);
    rn::StreamedAssets sa(*env.renderer, env.project);
    std::string error;
    sa.set_texture_profile("raw");
    JAGE_CHECK(sa.start(error));
    // one loader alone: the order of the queue is the order of the copies
    rn::LoaderThreads& loaders = env.renderer->loader_threads();
    std::unique_lock others(rest);
    for (std::size_t i = 1, lanes = loaders.queue_width(); i < lanes; ++i) loaders.run(&rest, [&rest](rn::LoadUploads::Batch*, rn::LoadUploads::Wait) { const std::lock_guard held(rest); });
    const bool copies = loaders.uploads() != nullptr;
    device.hold.store(true);
    // the first picture has all the room, and its copy ends when `finish` waits for it
    sa.want(3, std::span(env.report.materials).first(1));
    JAGE_CHECK(SharedPictures::until([&] { const auto now = sa.counters(); return now.ready == 1 && (!copies || now.copies_in_flight != 0); }));
    sa.want(1, env.report.materials);
    sa.want(2, std::span(env.report.meshes).first(1));
    device.step = true;
    sa.finish(2);
    device.step = false;
    const rn::StreamedAssetCounters c = sa.counters();
    device.hold.store(false);
    none.reset();
    others.unlock();
    std::printf("    the chunk is there after %llu of %zu pictures\n", static_cast<unsigned long long>(c.textures_loaded), env.report.materials.size());
    JAGE_CHECK(sa.ready(2) && !sa.ready(1) && c.textures_loaded < env.report.materials.size() && env.renderer->bound_mesh(env.report.meshes.front()) != 0);
    for (const jage::test::HangDeadline deadline; !sa.ready(1) && deadline.open();) { sa.upload(); jage::platform::sleep_ns(200'000); }
    JAGE_CHECK(sa.ready(1) && sa.counters().failed == 0 && device.gpu_errors() == 0);
}

// A picture that does not decode is told to every material that waits for it, and each is bound again once it does. A changed one is read once more.
JAGE_TEST(streamedassets, a_shared_picture_that_fails_or_changes_reaches_every_material_that_names_it) {
    SharedPictures p;
    if (!jage::test::require_graphics_device(p.env.ok(), "streamed assets")) return;
    std::vector<std::uint8_t> good, other;
    JAGE_CHECK(jage::platform::read_file(p.file("texture_0.png"), good) && jage::platform::read_file(std::string(JAGE_ASSET_FIXTURES) + "/gray.png", other));
    JAGE_CHECK(jage::platform::write_text(p.file("texture_0.png"), "no picture"));
    p.scan();
    rn::StreamedAssets sa(*p.env.renderer, p.env.project);
    JAGE_CHECK(sa.start(p.error));
    sa.want(1, p.env.report.materials);
    p.bind(sa, 1);
    JAGE_CHECK(!p.holds(0) && p.holds(1) && p.holds(2));
    const std::size_t names = (p.env.report.materials.size() + SharedPictures::kPictures - 1) / SharedPictures::kPictures;
    const auto change = [&](const std::vector<std::uint8_t>& png) {
        const rn::StreamedAssetCounters before = sa.counters();
        JAGE_CHECK(jage::platform::write_file(p.file("texture_0.png"), png));
        p.scan();
        JAGE_CHECK(sa.refresh(p.error));
        JAGE_CHECK(SharedPictures::until([&] { sa.upload(); return sa.counters().replacing == 0; }));
        const rn::StreamedAssetCounters after = sa.counters();
        std::printf("    %llu materials bound again with %llu reads\n", static_cast<unsigned long long>(after.replaced - before.replaced), static_cast<unsigned long long>(after.textures_read - before.textures_read));
        return after.replaced - before.replaced == names && after.textures_read - before.textures_read == 1;
    };
    JAGE_CHECK(change(good) && p.holds(0));
    const auto was = p.env.renderer->textures().size(SharedPictures::picture(0));
    JAGE_CHECK(change(other) && p.env.renderer->textures().size(SharedPictures::picture(0)) != was);
}

// A material was read without its picture, which the store held; the picture goes before the material is bound: it is read for it then.
JAGE_TEST(streamedassets, a_picture_that_leaves_the_store_before_its_material_is_bound_is_read_again) {
    SharedPictures p;
    if (!jage::test::require_graphics_device(p.env.ok(), "streamed assets")) return;
    const std::vector<std::uint64_t>& materials = p.env.report.materials;
    rn::StreamedAssets sa(*p.env.renderer, p.env.project);
    JAGE_CHECK(sa.start(p.error));
    sa.want(1, std::span(&materials[0], 1));
    p.bind(sa, 1);
    sa.want(2, std::span(&materials[SharedPictures::kPictures], 1));
    JAGE_CHECK(SharedPictures::until([&] { return sa.counters().ready == 1; }) && sa.counters().textures_read == 1);
    JAGE_CHECK(p.env.renderer->textures().remove(SharedPictures::picture(0)));
    p.bind(sa, 2);
    std::printf("    %llu reads after the picture left the store\n", static_cast<unsigned long long>(sa.counters().textures_read));
    JAGE_CHECK(sa.counters().textures_read == 2 && p.holds(0) && sa.counters().prefab_prepared_bytes == 0);
}

// Without a job pool a decode runs on the reader thread that submits it: every kind the reader decodes still binds, a prefab group too.
JAGE_TEST(streamedassets, every_decoded_kind_read_with_no_job_pool_running_binds_on_the_reader) {
    namespace p = jage::platform;
    Env env;
    if (!jage::test::require_graphics_device(env.ok(), "streamed assets")) return;
    const std::string assets_dir = p::join(env.project.folder(), "assets");
    std::string graph_text;
    JAGE_CHECK(p::read_text(p::join(JAGE_GRAPH_FIXTURES, "panel.shadergraph.json"), graph_text));
    JAGE_CHECK(p::create_directories(p::join(assets_dir, "graphs")));
    JAGE_CHECK(p::write_text(p::join(assets_dir, "graphs/panel.shadergraph.json"), graph_text));
    JAGE_CHECK(p::write_text(p::join(assets_dir, "graphs/bump.material.json"),
        R"({"format": "jage-material", "version": 2, "name": "Bump", "shader": "ShaderGraph", "graph": "graphs/panel.shadergraph.json", "properties": {}})"));
    p::ProcessResult res;
    const std::string folder(env.project.folder());
    const std::string_view scan[] = {"assets", "scan", "--project", folder};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, scan, res));
    jage::assets::Database db(folder);
    JAGE_CHECK(db.open());
    const auto grec = db.find_path("graphs/bump.material.json");
    JAGE_CHECK(grec != nullptr && !env.report.meshes.empty() && !env.report.materials.empty());
    if (grec == nullptr || env.report.meshes.empty() || env.report.materials.empty()) return;
    const std::uint64_t graph_id = grec->id.value, mesh_id = env.report.meshes.front(), material_id = env.report.materials.front();
    char mesh_hex[17], material_hex[17], graph_hex[17];
    std::snprintf(mesh_hex, sizeof mesh_hex, "%016llx", static_cast<unsigned long long>(mesh_id));
    std::snprintf(material_hex, sizeof material_hex, "%016llx", static_cast<unsigned long long>(material_id));
    std::snprintf(graph_hex, sizeof graph_hex, "%016llx", static_cast<unsigned long long>(graph_id));
    sc::Document doc;
    for (const char* material : {material_hex, graph_hex}) {
        jage::core::json::Object mr;
        mr.emplace_back("mesh", jage::core::json::Value(std::string(mesh_hex)));
        mr.emplace_back("material", jage::core::json::Value(std::string(material)));
        doc.create("part", sc::LocalId{}).components["MeshRenderer"] = jage::core::json::Value(std::move(mr));
    }
    jage::jobs::stop();
    std::atomic<bool> bound{false};
    std::thread drainer([&] {
        rn::StreamedAssets sa(*env.renderer, env.project);
        std::string error;
        JAGE_CHECK(sa.start(error));
        // a prefab group of a mesh, a plain material and a graph material, then a chunk of every mesh and material
        JAGE_CHECK(sa.want_prefab_document(7, "parts", doc));
        std::vector<std::uint64_t> ids = env.ids();
        ids.push_back(graph_id);
        sa.want(3, ids);
        for (const jage::test::HangDeadline deadline; (!sa.ready(3) || sa.prefabs_pending() != 0) && deadline.open();) {
            sa.upload();
            jage::platform::sleep_ns(200'000);
        }
        const rn::StreamedAssetCounters c = sa.counters();
        std::printf("    no job pool: chunk ready %d, prefabs pending %zu, %llu bound, %llu failed\n", sa.ready(3) ? 1 : 0, sa.prefabs_pending(),
                    static_cast<unsigned long long>(c.bound), static_cast<unsigned long long>(c.failed));
        JAGE_CHECK(sa.ready(3) && sa.prefabs_pending() == 0 && c.failed == 0);
        const bool mesh_bound = env.renderer->bound_mesh(mesh_id) != 0, material_bound = env.renderer->bound_material(material_id) != 0xFFFFFFFFu;
        const bool graph_bound = env.renderer->bound_material(graph_id) != 0xFFFFFFFFu && env.renderer->graph_material_asset(graph_id) != nullptr;
        std::printf("    mesh %d, plain material %d, graph material %d bound; %zu ids wanted\n", mesh_bound ? 1 : 0, material_bound ? 1 : 0, graph_bound ? 1 : 0, ids.size());
        JAGE_CHECK(mesh_bound && material_bound && graph_bound);
        bound.store(true, std::memory_order_release);
    });
    for (const jage::test::HangDeadline deadline(90.0); !bound.load(std::memory_order_acquire) && deadline.open();) jage::platform::sleep_ns(5'000'000);
    if (!bound.load(std::memory_order_acquire)) {
        std::printf("    FAIL: streamed assets read with no job pool were not bound in 90 s: the reader holds its lock across a decode that runs on it\n");
        std::fflush(stdout);
        std::_Exit(1);
    }
    drainer.join();
    jage::jobs::start();
}

namespace {

// A chunk's proxy files in one buffer: index.json and two one-quad cells, the views a decoded proxy package gives.
struct ProxyFiles {
    std::vector<std::uint8_t> bytes;
    std::span<const std::uint8_t> index;
    std::vector<std::span<const std::uint8_t>> cells;
};
ProxyFiles proxy_files(std::uint32_t index_members) {
    jage::assets::HlodIndex idx;
    std::vector<std::vector<std::uint8_t>> cells;
    for (std::int32_t x = 0; x < 2; ++x) {
        jage::assets::HlodProxy p;
        p.cell_x = x;
        p.cell_size = idx.settings.cell_size;
        p.triangle_budget = idx.settings.triangle_budget;
        p.digest.bytes[0] = static_cast<std::uint8_t>(x + 1);
        p.members = 3;
        p.layers = 1;
        p.casts = true;
        for (int v = 0; v < 4; ++v) { jage::assets::HlodVertex hv; hv.position[0] = static_cast<float>(x * 256 + (v & 1) * 10); hv.position[2] = static_cast<float>((v >> 1) * 10); p.vertices.push_back(hv); }
        p.indices = {0, 1, 2, 2, 1, 3};
        p.bounds_max[0] = static_cast<float>(x * 256 + 10);
        p.bounds_min[0] = static_cast<float>(x * 256);
        p.bounds_max[2] = 10;
        cells.push_back(jage::assets::serialize_hlod(p));
        jage::assets::HlodIndexCell c;
        c.x = x;
        c.file = jage::assets::hlod_cell_file(x, 0);
        c.digest = p.digest;
        c.members = x == 0 ? index_members : 3;
        c.triangles = 2;
        idx.cells.push_back(c);
    }
    const std::string json = jage::core::json::write(jage::assets::hlod_index_json(idx));
    ProxyFiles f;
    f.bytes.assign(json.begin(), json.end());
    for (const auto& c : cells) f.bytes.insert(f.bytes.end(), c.begin(), c.end());
    f.index = std::span<const std::uint8_t>(f.bytes.data(), json.size());
    std::size_t at = json.size();
    for (const auto& c : cells) { f.cells.emplace_back(f.bytes.data() + at, c.size()); at += c.size(); }
    return f;
}

}  // namespace

JAGE_TEST(streamedassets, a_far_field_set_is_made_by_a_loader_added_whole_in_one_step_and_dropped) {
    Env env;
    if (!jage::test::require_graphics_device(env.ok(), "streamed assets")) return;
    rn::StreamedAssets sa(*env.renderer, env.project);
    std::string error;
    JAGE_CHECK(sa.start(error));
    ProxyFiles f = proxy_files(3);
    sa.want_proxies(3, "chunk:003", std::move(f.bytes), f.index, f.cells);
    rn::StreamedAssetCounters c;
    for (const jage::test::HangDeadline deadline; deadline.open() && ((c = sa.counters()).proxy_cpu_bytes == 0 || c.copies_in_flight != 0);) jage::platform::sleep_ns(200'000);
    sa.upload({.left_ns = 0});
    c = sa.counters();
    // the step after its copies adds it whole and moves no byte
    JAGE_CHECK(sa.proxies_ready(3) && c.proxy_sets_bound == 1 && c.proxy_sets_failed == 0 && c.proxy_in_flight == 0 && c.frame_bytes_peak == 0 && c.proxy_upload_bytes != 0);
    rn::Renderer::StreamedHlodView v = env.renderer->streamed_hlod();
    JAGE_CHECK(v.sets == 1 && v.proxies == 2 && v.triangles == 4 && v.bytes == c.proxy_gpu_bytes && c.proxy_cpu_bytes == 0);
    // dropped: the set leaves the renderer at the next step
    sa.drop_proxies(3);
    sa.upload();
    JAGE_CHECK(env.renderer->streamed_hlod().sets == 0 && sa.counters().proxy_gpu_bytes == 0);
    // a cell whose header does not match its index entry fails the set, and nothing draws for it
    ProxyFiles bad = proxy_files(5);
    sa.want_proxies(4, "chunk:004", std::move(bad.bytes), bad.index, bad.cells);
    const std::int64_t t1 = jage::platform::monotonic_ns();
    while (!sa.proxies_ready(4) && jage::platform::monotonic_ns() - t1 < 10'000'000'000LL) { sa.upload(); jage::platform::sleep_ns(200'000); }
    JAGE_CHECK(sa.counters().proxy_sets_failed == 1 && env.renderer->streamed_hlod().sets == 0);
    // finish: bound now, on the calling thread
    ProxyFiles now = proxy_files(3);
    sa.want_proxies(5, "chunk:005", std::move(now.bytes), now.index, now.cells);
    sa.finish_proxies(5);
    JAGE_CHECK(sa.proxies_ready(5) && sa.counters().proxy_sets_hurried == 1 && env.renderer->streamed_hlod().sets == 1);
}

// A material goes, or its stream, while the loaders' copies of its two textures run: the store never held either, and both leave the device.
JAGE_TEST(streamedassets, a_material_dropped_before_its_textures_arrive_leaves_none_of_them_behind) {
    Env env(false, {}, false, &CopyQueueDevice::wrap);
    if (!jage::test::require_graphics_device(env.ok(), "streamed assets")) return;
    const std::string path = jage::platform::join(std::string(env.project.folder()), "assets/streaming/material_0.material.json");
    std::string text;
    JAGE_CHECK(jage::platform::read_text(path, text));
    const std::string base = R"(streaming/texture_0.png")";
    const std::size_t at = text.find(base);
    JAGE_CHECK(at != std::string::npos);
    if (at == std::string::npos) return;
    text.insert(at + base.size(), R"(, "_EmissionMap": "streaming/texture_1.png")");
    JAGE_CHECK(jage::platform::write_text(path, text));
    auto& device = static_cast<CopyQueueDevice&>(*env.device);
    const auto held = [&](const char* picture) { return env.renderer->textures().find(picture) != 0; };
    const auto on_device = [&] {
        for (std::uint32_t f = 0; f < device.frames_in_flight() + 2; ++f) { device.begin_frame(); device.end_frame(); }
        return device.memory_totals().texture_bytes;
    };
    for (const bool closes : {false, true}) {
        const std::uint64_t before = on_device();
        std::string error;
        const std::uint64_t ids[] = {env.report.materials[0]};
        {
            rn::StreamedAssets sa(*env.renderer, env.project);
            JAGE_CHECK(sa.start(error));
            device.hold.store(true);
            sa.want(1, ids);
            for (const jage::test::HangDeadline deadline; sa.counters().ready == 0 && deadline.open();) jage::platform::sleep_ns(200'000);
            for (int step = 0; step < 4; ++step) sa.upload();
            JAGE_CHECK(!sa.ready(1) && sa.counters().textures_loaded == 2 && !held("streaming/texture_0.png") && !held("streaming/texture_1.png"));
            JAGE_CHECK(on_device() > before);
            if (closes) { sa.close(); (void)env.renderer->release_all_streamed(); }
            else { sa.release(1); sa.upload({.left_ns = 0}); }
            device.hold.store(false);
        }
        // the store lets a texture go with the first tick after its copy
        rn::LoadUploads* const uploads = env.renderer->loader_threads().uploads();
        JAGE_CHECK(SharedPictures::until([&] { return uploads == nullptr || uploads->stats().in_flight == 0; }));
        env.renderer->textures().tick();
        JAGE_CHECK(!held("streaming/texture_0.png") && !held("streaming/texture_1.png") && !env.renderer->streamed_asset(env.report.materials[0]));
        JAGE_CHECK(on_device() == before && device.gpu_errors() == 0);
    }
}

// A set dropped and wanted again under its key and bound at once keeps the renderer's set; a set dropped while its job runs gives back its bytes.
JAGE_TEST(streamedassets, a_far_field_set_bound_again_under_its_key_survives_the_old_sets_drop) {
    Env env;
    if (!jage::test::require_graphics_device(env.ok(), "streamed assets")) return;
    rn::StreamedAssets sa(*env.renderer, env.project);
    std::string error;
    JAGE_CHECK(sa.start(error));
    ProxyFiles first = proxy_files(3);
    sa.want_proxies(6, "chunk:006", std::move(first.bytes), first.index, first.cells);
    sa.finish_proxies(6);
    JAGE_CHECK(sa.proxies_ready(6) && env.renderer->streamed_hlod().sets == 1);
    sa.drop_proxies(6);
    ProxyFiles again = proxy_files(3);
    sa.want_proxies(6, "chunk:006", std::move(again.bytes), again.index, again.cells);
    sa.finish_proxies(6);
    sa.upload();
    JAGE_CHECK(sa.proxies_ready(6) && env.renderer->streamed_hlod().sets == 1 && sa.counters().proxy_gpu_bytes == env.renderer->streamed_hlod().bytes);
    sa.drop_proxies(6);
    ProxyFiles quick = proxy_files(3);
    sa.want_proxies(7, "chunk:007", std::move(quick.bytes), quick.index, quick.cells);
    sa.drop_proxies(7);
    sa.upload();
    JAGE_CHECK(env.renderer->streamed_hlod().sets == 0 && sa.counters().proxy_cpu_bytes == 0 && sa.counters().proxy_gpu_bytes == 0);
}

// A scene referencing a physical-sky skybox document binds off-frame without emitting a missing material diagnostic.
JAGE_TEST(streamedassets, a_skybox_material_is_skipped_as_foreign_with_no_missing_material_diagnostic) {
    Env env;
    if (!jage::test::require_graphics_device(env.ok(), "streamed assets")) return;
    const std::string sky_path = jage::platform::join(std::string(env.project.folder()), "assets/Default-Skybox.skybox.json");
    JAGE_CHECK(jage::platform::write_text(sky_path, jage::core::json::write(rn::default_sky().to_json())));
    jage::platform::ProcessResult res;
    const std::string_view scan[] = {"assets", "scan", "--project", env.project.folder()};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, scan, res));
    jage::assets::Database db(env.project.folder());
    JAGE_CHECK(db.open());
    const auto rec = db.find_path("Default-Skybox.skybox.json");
    JAGE_CHECK(rec != nullptr);
    if (rec == nullptr) return;
    char hex[17];
    std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(rec->id.value));
    sc::Document doc;
    doc.create("env", sc::LocalId{}).components["Environment"] = jage::core::json::Value(jage::core::json::Object{{"skybox", jage::core::json::Value(std::string(hex))}});
    const std::vector<std::uint64_t> ids = sc::document_asset_ids(doc);
    JAGE_CHECK(ids.size() == 1u && ids[0] == rec->id.value);
    struct DiagCapture {
        std::size_t missing_material = 0;
        static void sink(const jage::core::Diagnostic& d, void* user) {
            auto* self = static_cast<DiagCapture*>(user);
            if (d.message.find("material asset missing") != std::string_view::npos) ++self->missing_material;
        }
    } capture;
    void* previous_user = nullptr;
    const jage::core::DiagnosticSink previous = jage::core::diagnostic_sink(&previous_user);
    jage::core::set_diagnostic_sink(&DiagCapture::sink, &capture);
    std::string error;
    rn::StreamedAssets sa(*env.renderer, env.project);
    const bool started = sa.start(error);
    if (started) {
        sa.want(1, ids);
        std::vector<std::uint64_t> steps;
        env.drain(sa, 1, {}, steps);
        JAGE_CHECK(env.renderer->skybox_bound(rec->id.value));
        sa.release(1);
        sa.upload();
    }
    jage::core::set_diagnostic_sink(previous, previous_user);
    JAGE_CHECK(started && error.empty() && sa.counters().failed == 0 && sa.counters().synchronous == 0 && sa.counters().foreign == 0 && sa.counters().bound == 1);
    JAGE_CHECK(capture.missing_material == 0);
}

JAGE_TEST(streamedassets, probe_lamp_and_volume_pictures_leave_over_frames_with_the_last_chunk) {
    namespace as = jage::assets;
    namespace p = jage::platform;
    namespace j = jage::core::json;
    Env env;
    if (!jage::test::require_graphics_device(env.ok(), "streamed pictures")) return;
    rn::Renderer& r = *env.renderer;
    const bool lamps = rn::light_functions_capable(*env.device);
    const std::string folder(env.project.folder()), root = p::join(folder, "assets");
    const auto path = [](unsigned n, const char* file) { return "room" + std::to_string(n) + "/" + file; };
    using Room = std::array<std::uint64_t, 5>;
    Room rooms[3]{};
    for (unsigned n = 0; n < 3; ++n) {
        JAGE_CHECK(p::create_directories(p::join(root, path(n, ""))));
        as::Image strip;
        strip.width = 96;
        strip.height = 16;
        strip.format = as::PixelFormat::RGBA8;
        strip.pixels.assign(96 * 16 * 4, static_cast<std::uint8_t>(60 + n));
        const auto square = rn::light_cookie_image(rn::LightCookiePattern::Quadrants, 16);
        for (const char* file : {"cube.png", "faces.png"}) JAGE_CHECK(p::write_file(p::join(root, path(n, file)), as::encode_png(strip)));
        for (const char* file : {"cookie.png", "dirt.png"}) JAGE_CHECK(p::write_file(p::join(root, path(n, file)), as::encode_png(square)));
        JAGE_CHECK(p::write_text(p::join(root, path(n, "lamp.ies")), rn::light_profile_pattern_text(rn::LightProfilePattern::Ramp)));
        rn::VolumeProfile profile;
        profile.name = "Bloom";
        profile.settings.bloom.dirt_texture = {path(n, "dirt.png"), true};
        JAGE_CHECK(p::write_text(p::join(root, path(n, "bloom.volume.json")), j::write(profile.to_json())));
        if (n == 2) JAGE_CHECK(p::write_text(p::join(root, "scene.volume.json"), j::write(profile.to_json())));
    }
    p::ProcessResult res;
    const std::string_view scan[] = {"assets", "scan", "--project", folder};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, scan, res));
    as::Database db(folder);
    JAGE_CHECK(db.open());
    for (unsigned n = 0; n < 3; ++n) {
        std::size_t i = 0;
        for (const char* file : {"cube.png", "faces.png", "cookie.png", "lamp.ies", "bloom.volume.json"}) {
            const auto rec = db.find_path(path(n, file));
            JAGE_CHECK(rec != nullptr);
            if (rec == nullptr) return;
            rooms[n][i++] = rec->id.value;
        }
        JAGE_CHECK(db.set_entry_settings(as::AssetId{rooms[n][0]}, j::Value(j::Object{{"cube_mapping", j::Value("full")}})));
    }
    JAGE_CHECK(db.save());
    jage::ecs::World world;
    rn::LightRoom room;
    std::string error;
    JAGE_CHECK(rn::build_light_room(r, world, room, error));
    const auto custom = world.create<sc::Transform, rn::ReflectionProbe>();
    const auto baked = world.create<sc::Transform, rn::ReflectionProbe>();
    world.get<rn::ReflectionProbe>(custom)->type = rn::ReflectionProbeType::Custom;
    world.get<rn::ReflectionProbe>(baked)->type = rn::ReflectionProbeType::Baked;
    rn::RenderSettings settings = rn::test_scene_settings();
    settings.width = settings.height = 32;
    settings.msaa = 1;
    settings.post = false;
    std::vector<std::uint8_t> pixels;
    const auto draw = [&](const Room& ids) {
        world.advance_tick();
        world.get<rn::ReflectionProbe>(custom)->custom_cubemap.id = ids[0];
        world.get<rn::ReflectionProbe>(baked)->baked_texture.id = ids[1];
        world.get<rn::Light>(room.lamp)->cookie.id = ids[2];
        world.get<rn::Light>(room.lamp)->profile.id = ids[3];
        JAGE_CHECK(r.render_to_image(world, settings, pixels, error));
    };
    draw({});
    const auto base = r.textures().image_bytes();
    rn::StreamedAssets sa(r, env.project);
    JAGE_CHECK(sa.start(error));
    const auto holds = [&](unsigned n, bool present) {
        const auto& ids = rooms[n];
        return r.reflection_probe_bound(ids[0]) == present && (r.textures().find(path(n, "cube.png")) != 0) == present &&
               r.reflection_probe_bound(ids[1]) == present && (r.post_texture_binding(path(n, "dirt.png")) != nullptr) == present &&
               (!lamps || (r.light_cookie_bound(ids[2]) == present && r.light_profile_bound(ids[3]) == present));
    };
    const auto enter = [&](unsigned n) {
        sa.want(n, rooms[n]);
        std::vector<std::uint64_t> steps;
        env.drain(sa, n, {}, steps);
        draw(rooms[n]);
        sa.upload();
        for (const jage::test::HangDeadline deadline; sa.counters().in_flight != 0 && deadline.open();) {
            p::sleep_ns(200'000);
            sa.upload();
        }
        JAGE_CHECK(sa.counters().in_flight == 0 && holds(n, true));
    };
    enter(0);
    const auto one = r.textures().image_bytes() - base;
    JAGE_CHECK(one >= 6u * 16 * 16 * 4);
    sa.want(3, rooms[0]);
    sa.release(0);
    sa.upload();
    JAGE_CHECK(holds(0, true));
    sa.release(3);
    sa.want(4, rooms[0]);
    std::vector<std::uint64_t> steps;
    env.drain(sa, 4, {}, steps);
    sa.upload();
    JAGE_CHECK(holds(0, true));
    std::size_t rebound = 0;
    std::int64_t peak = 0;
    for (unsigned n : {1u, 2u}) {
        if (n == 2) r.set_asset_binder([&](std::uint64_t, rn::Renderer::MissedAsset) { ++rebound; return false; });
        enter(n);
        const auto before = r.asset_counts();
        const auto both = r.textures().image_bytes() - base;
        sa.release(n == 1 ? 4u : 1u);
        JAGE_CHECK(holds(n - 1, true));
        unsigned frames = 0;
        while (!holds(n - 1, false) && frames < 10) {
            const auto freed = r.asset_counts().freed_environment;
            sa.upload({.left_ns = 0});
            peak = std::max(peak, sa.counters().frame_ns);
            JAGE_CHECK(r.asset_counts().freed_environment <= freed + 1);
            ++frames;
        }
        const auto left = r.textures().image_bytes() - base;
        const auto sweeps = r.asset_counts().texture_sweeps - before.texture_sweeps;
        unsigned cubes = 0;
        for (const Room& ids : rooms) if (r.reflection_probe_bound(ids[0])) ++cubes;
        std::printf("    streamed pictures: lamps %d, one %llu bytes, both %llu, left %llu, cubes %u, release steps %u, peak CPU %lld ns, sweeps %llu\n",
                    lamps ? 1 : 0, static_cast<unsigned long long>(one), static_cast<unsigned long long>(both), static_cast<unsigned long long>(left), cubes, frames,
                    static_cast<long long>(peak), static_cast<unsigned long long>(sweeps));
        JAGE_CHECK(frames >= 3 && holds(n - 1, false) && holds(n, true) && sweeps == 0 && cubes == 1 && both == 2 * one && left == one);
    }
    draw({});
    JAGE_CHECK(rebound == 0);
    r.set_asset_binder({});
    // A scene takes over even an IES table already in the store.
    const auto ref = [&](unsigned i) { return j::Value(as::AssetId{rooms[2][i]}.str()); };
    sc::Document scene;
    scene.create("probe", sc::LocalId{}).components["ReflectionProbe"] = j::Value(j::Object{{"custom_cubemap", ref(0)}, {"baked_texture", ref(1)}});
    scene.create("lamp", sc::LocalId{}).components["Light"] = j::Value(j::Object{{"cookie", ref(2)}, {"profile", ref(3)}});
    const auto shared = db.find_path("scene.volume.json");
    JAGE_CHECK(shared != nullptr);
    if (shared == nullptr) return;
    scene.create("volume", sc::LocalId{}).components["Volume"] = j::Value(j::Object{{"profile", j::Value(shared->id.str())}});
    JAGE_CHECK(rn::bind_project_assets(r, env.project, db, scene, error, nullptr, rn::Renderer::AssetOwner::Scenes));
    sa.release(2);
    for (int i = 0; i < 5; ++i) sa.upload({.left_ns = 0});
    JAGE_CHECK(holds(2, true) && !r.streamed_asset(rooms[2][0]) && sa.counters().resident_bytes == 0);
    r.release_unused_assets(sc::AssetUsers(r.scene_asset_ids()));
    draw({});
    JAGE_CHECK(holds(2, false) && r.textures().image_bytes() == base);

    // The last draw can be reported after departure, or its read can already be running.
    const auto cube = rooms[2][0];
    sa.want(5, {&cube, 1});
    env.drain(sa, 5, {}, steps);
    draw({cube});
    sa.release(5);
    sa.upload();
    JAGE_CHECK(sa.counters().in_flight == 0 && !r.reflection_probe_bound(cube));
    sa.want(6, {&cube, 1});
    env.drain(sa, 6, {}, steps);
    const auto held = sa.counters().reads_held;
    rn::StreamedAssets::hold_reads(true);
    draw({cube});
    sa.upload();
    for (const jage::test::HangDeadline deadline; sa.counters().reads_held == held && sa.counters().in_flight != 0 && deadline.open();) {
        p::sleep_ns(200'000);
        sa.upload();
    }
    const bool reading = sa.counters().reads_held > held;
    sa.release(6);
    sa.upload();
    rn::StreamedAssets::hold_reads(false);
    for (const jage::test::HangDeadline deadline; sa.counters().replacing != 0 && deadline.open();) {
        p::sleep_ns(200'000);
        sa.upload();
    }
    JAGE_CHECK(sa.counters().replacing == 0);
    sa.want(7, {&rooms[0][4], 1});
    env.drain(sa, 7, {}, steps);
    sa.release(7);
    sa.upload();
    std::printf("    streamed pictures: read held %d, cube after cancellation %d, frame binds %zu\n", reading ? 1 : 0, r.reflection_probe_bound(cube) ? 1 : 0, rebound);
    JAGE_CHECK(reading && !r.reflection_probe_bound(cube) && r.textures().image_bytes() == base);
}

// A full cube map without six faces leaves its sky and its probe out: the stream, once for each import, and the scene's own bind name file and reason.
JAGE_TEST(streamedassets, a_sky_and_a_probe_whose_cube_has_no_six_faces_say_so) {
    namespace as = jage::assets;
    namespace p = jage::platform;
    Env env;
    if (!jage::test::require_graphics_device(env.ok(), "streamed assets")) return;
    const std::string folder(env.project.folder()), assets_dir = p::join(folder, "assets");
    as::Image wide;
    wide.width = 64;
    wide.height = 32;
    wide.format = as::PixelFormat::RGBA8;
    wide.pixels.assign(std::size_t{64} * 32 * 4, 90);
    const std::vector<std::uint8_t> png = as::encode_png(wide);
    rn::SkyboxMaterial cube_sky;
    cube_sky.shader = std::string(rn::kCubeSky);
    cube_sky.textures["cube"] = "wide_sky.png";
    JAGE_CHECK(p::write_file(p::join(assets_dir, "wide_sky.png"), png) && p::write_file(p::join(assets_dir, "wide_probe.png"), png));
    JAGE_CHECK(p::write_text(p::join(assets_dir, "wide.skybox.json"), jage::core::json::write(cube_sky.to_json())));
    p::ProcessResult res;
    const std::string_view scan[] = {"assets", "scan", "--project", folder};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, scan, res));
    as::Database db(folder);
    JAGE_CHECK(db.open());
    const auto sky = db.find_path("wide.skybox.json"), sky_image = db.find_path("wide_sky.png"), probe_image = db.find_path("wide_probe.png");
    JAGE_CHECK(sky != nullptr && sky_image != nullptr && probe_image != nullptr);
    if (sky == nullptr || sky_image == nullptr || probe_image == nullptr) return;
    for (const as::AssetId id : {sky_image->id, probe_image->id})
        JAGE_CHECK(db.set_entry_settings(id, jage::core::json::Value(jage::core::json::Object{{"cube_mapping", jage::core::json::Value("full")}})));
    JAGE_CHECK(db.save());
    sc::Document doc;
    doc.create("env", sc::LocalId{}).components["Environment"] = jage::core::json::Value(jage::core::json::Object{{"skybox", jage::core::json::Value(sky->id.str())}});
    doc.create("probe", sc::LocalId{}).components["ReflectionProbe"] = jage::core::json::Value(jage::core::json::Object{{"custom_cubemap", jage::core::json::Value(probe_image->id.str())}});
    struct Told {
        std::mutex mutex;
        std::vector<std::string> lines;
        void* previous_user = nullptr;
        jage::core::DiagnosticSink previous = jage::core::diagnostic_sink(&previous_user);
        Told() { jage::core::set_diagnostic_sink(&Told::sink, this); }
        ~Told() { jage::core::set_diagnostic_sink(previous, previous_user); }
        Told(const Told&) = delete;
        Told& operator=(const Told&) = delete;
        static void sink(const jage::core::Diagnostic& d, void* user) {
            auto* self = static_cast<Told*>(user);
            const std::lock_guard lock(self->mutex);
            self->lines.emplace_back(d.message);
        }
        std::ptrdiff_t names(std::string_view file) {
            const std::lock_guard lock(mutex);
            return std::count_if(lines.begin(), lines.end(), [&](const std::string& l) { return l.find(file) != std::string::npos && l.find("6:1") != std::string::npos; });
        }
    };
    std::string error;
    {
        Told told;
        rn::StreamedAssets sa(*env.renderer, env.project);
        JAGE_CHECK(sa.start(error));
        const auto load = [&](std::uint64_t group) {
            JAGE_CHECK(sa.want_prefab_document(group, "wide", doc));
            for (const jage::test::HangDeadline deadline; sa.prefabs_pending() > 0 && deadline.open();) {
                sa.upload();
                p::sleep_ns(200'000);
            }
            JAGE_CHECK(sa.prefabs_pending() == 0);
        };
        load(7);
        JAGE_CHECK(told.names("wide_sky.png") == 1 && told.names("wide_probe.png") == 1);
        JAGE_CHECK(!env.renderer->reflection_probe_bound(probe_image->id.value));
        load(8);
        JAGE_CHECK(told.names("wide_sky.png") == 1 && told.names("wide_probe.png") == 1);
        wide.pixels.assign(wide.pixels.size(), 140);
        JAGE_CHECK(p::write_file(p::join(assets_dir, "wide_probe.png"), as::encode_png(wide)));
        load(9);
        JAGE_CHECK(told.names("wide_probe.png") == 2);
    }
    rn::Renderer second(*env.device);
    JAGE_CHECK(second.init(error) && !rn::bind_project_assets(second, env.project, db, doc, error));
    JAGE_CHECK(error.find("wide_sky.png: cube_mapping full") != std::string::npos && error.find("wide_probe.png: cube_mapping full") != std::string::npos);
}

// The reader thread parses each material inside a schema read scope while the owner applies changed definitions of the
// material's property type: the two never race (macos-tsan) and every material arrives.
JAGE_TEST(streamedassets, a_material_read_on_the_reader_thread_races_no_change_the_owner_applies) {
    Env env;
    if (!jage::test::require_graphics_device(env.ok(), "streamed assets")) return;
    JAGE_CHECK(!env.report.materials.empty());
    jage::schema::set_owner_thread();
    const jage::schema::Type* surface = jage::schema::find_type("UrpSurfaceMaterial");
    JAGE_CHECK(surface != nullptr);
    if (surface == nullptr) return;
    const std::string_view kept_doc = surface->doc;
    rn::StreamedAssets sa(*env.renderer, env.project);
    std::string error;
    JAGE_CHECK(sa.start(error));
    sa.want(1, env.report.materials);
    int changes = 0;
    const std::int64_t t0 = jage::platform::monotonic_ns();
    while (!sa.ready(1) && jage::platform::monotonic_ns() - t0 < 30'000'000'000LL) {
        jage::schema::Type changed = *surface;
        changed.doc = changes % 2 == 0 ? std::string_view("churned while the reader reads") : kept_doc;
        JAGE_CHECK(jage::schema::register_type(std::move(changed)));
        ++changes;
        sa.upload();
    }
    jage::schema::Type restored = *surface;
    restored.doc = kept_doc;
    (void)jage::schema::register_type(std::move(restored));
    std::printf("    %zu materials streamed across %d applied changes of UrpSurfaceMaterial\n", env.report.materials.size(), changes);
    JAGE_CHECK(sa.ready(1) && changes >= 1);
}

// Async prefab bind: holds all clone paths (instantiate, subtree, CommandBuffer::note_instantiated, chained clone) across passes,
// serves same-frame material/bounds hurries with 0 synchronous textures and 0 mips built, and reveals atomically with prev_world == world.
JAGE_TEST(streamedassets, async_prefab_bind_holds_all_clone_paths_hurries_with_zero_mips_and_reveals_atomically) {
    namespace as = jage::assets;
    namespace p = jage::platform;
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-streamed-prefab-tests", true);
    if (!jage::test::require_graphics_device(dev, "streamed prefab assets")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    if (!error.empty()) return;
    const jage::test::TempDir folder_tmp_1403("streamed-prefab-jage1403");
    const std::string& folder = folder_tmp_1403.path();
    JAGE_CHECK(sc::Project::create(folder, "PrefabAsync", error));
    const std::string assets_dir = p::join(folder, "assets");
    JAGE_CHECK(p::create_directories(p::join(assets_dir, "models")) && p::create_directories(p::join(assets_dir, "materials")) && p::create_directories(p::join(assets_dir, "textures")));
    auto make_png = [](std::uint32_t side, std::uint8_t seed) {
        as::Image img;
        img.width = img.height = side;
        img.format = as::PixelFormat::RGBA8;
        img.pixels.resize(static_cast<std::size_t>(side) * side * 4);
        for (std::uint32_t y = 0; y < side; ++y)
            for (std::uint32_t x = 0; x < side; ++x) {
                const std::size_t i = (static_cast<std::size_t>(y) * side + x) * 4;
                img.pixels[i + 0] = static_cast<std::uint8_t>((x * 7 + seed) & 255);
                img.pixels[i + 1] = static_cast<std::uint8_t>((y * 11 + seed) & 255);
                img.pixels[i + 2] = 200;
                img.pixels[i + 3] = 255;
            }
        return as::encode_png(img);
    };
    as::Model model;
    as::MeshPrimitive prim;
    prim.name = "hull";
    prim.positions = {{-1, -1, 0}, {1, -1, 0}, {1, 1, 0}, {-1, 1, 0}};
    prim.normals.assign(4, as::Vec3{0, 0, 1});
    prim.uv0 = {{0, 1}, {1, 1}, {1, 0}, {0, 0}};
    prim.indices = {0, 1, 2, 0, 2, 3};
    prim.material = 0;
    prim.bounds_min = {-1, -1, 0}; prim.bounds_max = {1, 1, 0};
    as::generate_tangents(prim);
    model.meshes.push_back(as::MeshData{"hull", {prim}});
    model.nodes.push_back(as::NodeData{"hull", -1, {}, {}, {0, 0, 0, 1}, {1, 1, 1}, 0, -1});
    model.roots = {0};
    model.images = {"embedded:0", "embedded:1"};
    model.embedded_images = {make_png(32, 11), make_png(32, 29)};
    as::MaterialData md;
    md.name = "HullMat";
    md.base_color = {0.25f, 0.5f, 0.75f, 1.0f};
    md.base_color_texture.image = "embedded:0";
    md.normal_texture.image = "embedded:1";
    model.materials.push_back(md);
    JAGE_CHECK(p::write_file(p::join(assets_dir, "models/ship.glb"), as::save_glb(model)));
    JAGE_CHECK(p::write_file(p::join(assets_dir, "textures/graph_norm.png"), make_png(32, 71)));
    std::string graph_text;
    JAGE_CHECK(p::read_text(p::join(JAGE_GRAPH_FIXTURES, "panel.shadergraph.json"), graph_text));
    JAGE_CHECK(p::write_text(p::join(assets_dir, "materials/panel.shadergraph.json"), graph_text));
    JAGE_CHECK(p::write_text(p::join(assets_dir, "materials/graph_bump.material.json"),
        R"({"shader": "ShaderGraph", "graph": "materials/panel.shadergraph.json", "textures": {"_BaseNormal": "textures/graph_norm.png"}, "properties": {}})"));
    p::ProcessResult scan_res;
    const std::string_view scan[] = {"assets", "scan", "--project", folder};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, scan, scan_res));
    sc::Project project;
    JAGE_CHECK(project.open(folder, error));
    as::Database db(folder);
    JAGE_CHECK(db.open());
    const auto mrec = db.find_path("models/ship.glb");
    const auto grec = db.find_path("materials/graph_bump.material.json");
    JAGE_CHECK(mrec != nullptr && grec != nullptr);
    if (mrec == nullptr || grec == nullptr) return;
    std::uint64_t mesh_id = mrec->id.value, model_mat_id = 0, graph_mat_id = grec->id.value;
    std::string model_mat_hex;
    for (const as::SubAsset& s : mrec->subassets) {
        if (s.name == "material:HullMat") { model_mat_id = s.id.value; model_mat_hex = s.id.str(); }
        if (s.name == "mesh:hull") mesh_id = s.id.value;
    }
    JAGE_CHECK(model_mat_id != 0);
    if (model_mat_id == 0) return;
    char mesh_hex[17];
    std::snprintf(mesh_hex, sizeof mesh_hex, "%016llx", static_cast<unsigned long long>(mesh_id));
    sc::Document doc;
    {
        jage::core::json::Object mr1;
        mr1.emplace_back("mesh", jage::core::json::Value(std::string(mesh_hex)));
        mr1.emplace_back("material", jage::core::json::Value(model_mat_hex));
        doc.create("ship_body", sc::LocalId{}).components["MeshRenderer"] = jage::core::json::Value(std::move(mr1));
        jage::core::json::Object mr2;
        mr2.emplace_back("mesh", jage::core::json::Value(std::string(mesh_hex)));
        mr2.emplace_back("material", jage::core::json::Value(grec->id.str()));
        doc.create("ship_sail", sc::LocalId{}).components["MeshRenderer"] = jage::core::json::Value(std::move(mr2));
    }
    // Pre-derive textures into the project's cache so async bind hits JAGETEX3 with 0 mips built.
    const std::vector<rn::DerivedTexturePlan> plans = rn::document_texture_plans(db, doc, "desktop");
    JAGE_CHECK(plans.size() >= 3);
    const rn::PrederiveResult pre = rn::prederive_textures(db.derivations(), plans);
    JAGE_CHECK(pre.failed == 0);
    // Build ECS world with camera, sun, and template entity held in group 42.
    jage::ecs::World w;
    const jage::ecs::Entity cam = w.create<sc::Transform, sc::LocalToWorld, rn::Camera>();
    w.get<sc::Transform>(cam)->position = {0, 0, 8};
    w.get<sc::LocalToWorld>(cam)->value = sc::local_matrix(*w.get_read<sc::Transform>(cam));
    const jage::ecs::Entity sun = w.create<sc::Transform, sc::LocalToWorld, rn::Light>();
    w.get<rn::Light>(sun)->shadows = true;
    w.get<sc::LocalToWorld>(sun)->value = sc::local_matrix(*w.get_read<sc::Transform>(sun));
    const jage::ecs::Entity tpl = w.create<sc::Transform, sc::LocalToWorld, rn::MeshRenderer, sc::PrefabTemplate>();
    w.get<rn::MeshRenderer>(tpl)->mesh.id = mesh_id;
    w.get<rn::MeshRenderer>(tpl)->material.id = model_mat_id;
    w.get<sc::LocalToWorld>(tpl)->value = sc::local_matrix(*w.get_read<sc::Transform>(tpl));
    w.set_enabled(tpl, false);
    constexpr std::uint64_t kGroup = 42;
    renderer.hold_entity_group(w.id(), tpl.id(), kGroup);
    // Clone via all 4 clone paths while held: World::instantiate, instantiate_subtree, CommandBuffer::note_instantiated, chained clone.
    const jage::ecs::Entity c1 = w.instantiate(tpl);
    const jage::ecs::Entity c2 = jage::ecs::instantiate_subtree(w, tpl);
    jage::ecs::CommandBuffer& cb = w.commands();
    const jage::ecs::TypeId cols[] = {jage::ecs::type_id<sc::Transform>(), jage::ecs::type_id<sc::LocalToWorld>(), jage::ecs::type_id<rn::MeshRenderer>()};
    const jage::ecs::Entity c3_ph = cb.create(cols);
    cb.set(c3_ph, *w.get_read<sc::Transform>(tpl));
    cb.set(c3_ph, *w.get_read<sc::LocalToWorld>(tpl));
    cb.set(c3_ph, *w.get_read<rn::MeshRenderer>(tpl));
    cb.note_instantiated(c3_ph, tpl);
    w.playback();
    jage::ecs::Entity c3 = jage::ecs::kNullEntity;
    for (const auto& a : w.archetypes()) {
        if (a->column_index(jage::ecs::type_id<rn::MeshRenderer>()) < 0) continue;
        for (std::uint32_t ch = 0; ch < a->chunk_count(); ++ch) {
            for (std::uint32_t r = 0; r < a->chunk_rows(ch); ++r) {
                const jage::ecs::Entity e = a->entity_at(ch, r);
                if (e != tpl && e != c1 && e != c2) c3 = e;
            }
        }
    }
    JAGE_CHECK(c3.valid());
    const jage::ecs::Entity c4 = w.instantiate(c1);
    JAGE_CHECK(renderer.is_entity_held(w.id(), c1.id()) && renderer.is_entity_held(w.id(), c2.id()) && renderer.is_entity_held(w.id(), c3.id()) && renderer.is_entity_held(w.id(), c4.id()));
    // Render while held: none of c1..c4 may appear in extracted, main buckets, or shadow buckets.
    rn::RenderSettings rs;
    rs.width = 64; rs.height = 64;
    std::vector<std::uint8_t> frame_px;
    JAGE_CHECK(renderer.render_to_image(w, rs, frame_px, error));
    JAGE_CHECK(renderer.extracted().empty() && renderer.buckets().empty() && renderer.shadow_buckets().empty());
    // Submit async prefab bind and wire same-frame hurry callbacks.
    rn::StreamedAssets sa(renderer, project);
    JAGE_CHECK(sa.start(error));
    renderer.set_material_hurry([&sa](std::uint64_t id) { return sa.hurry_material_metadata(id); });
    renderer.set_mesh_bounds_hurry([&sa](std::uint64_t id, jage::schema::Vec3& lo, jage::schema::Vec3& hi) { return sa.hurry_mesh_bounds(id, lo, hi); });
    JAGE_CHECK(sa.want_prefab_document(kGroup, "ship", doc));
    JAGE_CHECK(sa.prefabs_pending() == 1 && sa.prefabs_pending_names() == "ship");
    // Same-frame hurry checks: 0 textures loaded synchronously, 0 mips built, recording deferred by pending_group.
    const as::MipBuildStats mips0 = as::mip_build_stats();
    const std::size_t tex_count0 = renderer.textures().count();
    const std::uint64_t records0 = renderer.runtime_material_records();
    const rn::MaterialAsset* h_mat = renderer.material_asset_or_hurry(model_mat_id);
    const rn::RuntimeMaterial* h_gmat = renderer.graph_material_asset_or_hurry(graph_mat_id);
    jage::schema::Vec3 lo{}, hi{};
    const bool got_bounds = renderer.mesh_bounds(mesh_id, lo, hi);
    const std::uint64_t inst_mat = renderer.instance_material(w, c1);
    JAGE_CHECK(inst_mat != 0);
    if (rn::RuntimeMaterial* rm = renderer.runtime_material(inst_mat)) (void)rm->set_color("_BaseColor", jage::schema::Color{0.9f, 0.1f, 0.1f, 1.0f});
    renderer.sync_runtime_assets();
    JAGE_CHECK(h_mat != nullptr && h_gmat != nullptr && got_bounds && lo.x < 0.0f && hi.x > 0.0f);
    JAGE_CHECK((as::mip_build_stats() - mips0).engine_total() == 0);
    JAGE_CHECK(renderer.textures().count() == tex_count0);
    JAGE_CHECK(renderer.runtime_material_records() == records0);
    // Move c1 while held so any stale instance-store history would differ from its reveal world matrix.
    w.get<sc::Transform>(c1)->position = {1.0f, 0.0f, 0.0f};
    w.get<sc::LocalToWorld>(c1)->value = sc::local_matrix(*w.get_read<sc::Transform>(c1));
    // Pump upload steps until prefab commits and releases atomically.
    const std::int64_t t0 = p::monotonic_ns();
    while (sa.prefabs_pending() > 0 && p::monotonic_ns() - t0 < 30'000'000'000LL) {
        sa.upload({.left_ns = 0});
        p::sleep_ns(200'000);
    }
    const rn::StreamedAssetCounters scount = sa.counters();
    JAGE_CHECK(sa.prefabs_pending() == 0 && scount.failed == 0 && scount.synchronous == 0);
    JAGE_CHECK(scount.prefab_binds_async == 1 && scount.prefab_upload_frames >= 1 && scount.prefab_hurries >= 1);
    JAGE_CHECK(scount.prefab_prepared_peak_bytes > 0);
    JAGE_CHECK((as::mip_build_stats() - mips0).engine_total() == 0);
    JAGE_CHECK(!renderer.is_entity_held(w.id(), c1.id()) && !renderer.is_entity_held(w.id(), c2.id()) && !renderer.is_entity_held(w.id(), c3.id()) && !renderer.is_entity_held(w.id(), c4.id()));
    const std::size_t tex_count_after_upload = renderer.textures().count();
    // Reveal frame: all 4 instances extract and draw, hurried instanced material records, 0 mips built and 0 extra textures created, and c1 has prev_world == world.
    JAGE_CHECK(renderer.render_to_image(w, rs, frame_px, error));
    JAGE_CHECK((as::mip_build_stats() - mips0).engine_total() == 0);
    JAGE_CHECK(renderer.textures().count() == tex_count_after_upload);
    JAGE_CHECK(renderer.extracted().size() == 4 && !renderer.buckets().empty());
    JAGE_CHECK(renderer.runtime_material_records() > records0);
    bool checked_c1_motion = false;
    for (const rn::Bucket& b : renderer.buckets()) {
        for (std::uint32_t k = 0; k < b.instance_count; ++k) {
            if (renderer.drawn_entity(b, k) == c1.id()) {
                const rn::GpuInstance rec = renderer.drawn_record(b, k);
                bool eq = true;
                for (int i = 0; i < 16; ++i) if (rec.prev_world[i] != rec.world[i]) eq = false;
                JAGE_CHECK(eq);
                checked_c1_motion = true;
            }
        }
    }
    JAGE_CHECK(checked_c1_motion);
    renderer.set_material_hurry({});
    renderer.set_mesh_bounds_hurry({});
    (void)p::remove_directory(folder);
}

namespace {

// A world drawn into a small image with the streamer answering the renderer's awaited ids, each frame followed by an upload step.
struct AwaitFrames {
    Env& env;
    rn::StreamedAssets& sa;
    jage::ecs::World world;
    rn::RenderSettings rs;
    AwaitFrames(Env& e, rn::StreamedAssets& s) : env(e), sa(s) {
        rs.width = rs.height = 16;
        env.renderer->set_await_assets(true);
        env.renderer->set_asset_awaiter([this](std::span<const std::uint64_t> ids) { sa.want_assets(ids); });
    }
    ~AwaitFrames() {
        env.renderer->set_asset_awaiter({});
        env.renderer->set_await_assets(false);
    }
    AwaitFrames(const AwaitFrames&) = delete;
    AwaitFrames& operator=(const AwaitFrames&) = delete;
    bool frame() {
        std::vector<std::uint8_t> px;
        std::string error;
        world.advance_tick();
        const bool ok = env.renderer->render_to_image(world, rs, px, error);
        sa.upload();
        return ok;
    }
    // frames until nothing the renderer awaits is pending
    bool settle() {
        for (const jage::test::HangDeadline deadline; deadline.open();) {
            if (!frame()) return false;
            if (sa.assets_pending() == 0 && env.renderer->await_counts().pending == 0) return frame();
            jage::platform::sleep_ns(200'000);
        }
        return false;
    }
    jage::ecs::Entity drawing(std::uint64_t mesh, std::uint64_t material) {
        const jage::ecs::TypeId types[] = {jage::ecs::type_id<sc::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
        const jage::ecs::Entity e = world.create(types);
        world.get<sc::Transform>(e)->position = {0, 0, -4};
        world.get<rn::MeshRenderer>(e)->mesh.id = mesh;
        world.get<rn::MeshRenderer>(e)->material.id = material;
        return e;
    }
    std::size_t rows(jage::ecs::Entity e) const {
        std::size_t n = 0;
        for (const rn::ExtractedInstance& x : env.renderer->extracted()) n += x.entity.id() == e.id() ? 1u : 0u;
        return n;
    }
};

}  // namespace

// An awaited mesh the renderer released after it bound is read again when a renderer names it again; ids awaited when a release is
// counted are freed by none.
JAGE_TEST(streamedassets, an_awaited_asset_the_renderer_released_is_read_again_and_a_release_while_awaited_frees_nothing) {
    Env env;
    if (!jage::test::require_graphics_device(env.ok(), "streamed assets")) return;
    JAGE_CHECK(!env.report.meshes.empty() && !env.report.materials.empty());
    if (env.report.meshes.empty() || env.report.materials.empty()) return;
    const std::uint64_t mesh = env.report.meshes.front(), material = env.report.materials.front();
    rn::StreamedAssets sa(*env.renderer, env.project);
    std::string error;
    JAGE_CHECK(sa.start(error));
    AwaitFrames f(env, sa);
    const jage::ecs::Entity e = f.drawing(mesh, material);
    // a release counted while both are awaited (their reads held): neither is a scene asset yet, nothing of them is freed
    rn::StreamedAssets::hold_reads(true);
    JAGE_CHECK(f.frame());
    env.renderer->release_unused_assets(sc::AssetUsers(std::vector<std::uint64_t>{mesh, material}));
    JAGE_CHECK(f.frame() && sa.assets_pending() == 2);
    rn::StreamedAssets::hold_reads(false);
    JAGE_CHECK(f.settle() && env.renderer->bound_mesh(mesh) != 0 && env.renderer->bound_material(material) != 0xFFFFFFFFu && f.rows(e) == 1);
    std::printf("    awaited %llu, the release while awaited freed %llu meshes\n", static_cast<unsigned long long>(env.renderer->await_counts().awaited), static_cast<unsigned long long>(env.renderer->asset_counts().freed_meshes));
    JAGE_CHECK(env.renderer->asset_counts().freed_meshes == 0);
    // nothing names them: a release frees both; then code names the mesh again
    f.world.destroy(e);
    JAGE_CHECK(f.frame());
    env.renderer->release_unused_assets(sc::AssetUsers(std::vector<std::uint64_t>{mesh, material}));
    JAGE_CHECK(f.frame() && env.renderer->bound_mesh(mesh) == 0);
    const std::uint64_t requested = sa.counters().requested;
    const jage::ecs::Entity again = f.drawing(mesh, material);
    JAGE_CHECK(f.frame());
    const std::uint64_t asked = sa.counters().requested - requested;
    const std::size_t pending = sa.assets_pending();
    const bool bound_again = f.settle() && env.renderer->bound_mesh(mesh) != 0 && f.rows(again) == 1;
    std::printf("    named again: %llu more reads, %zu pending at once, bound again off the frame %d, rebound %llu\n", static_cast<unsigned long long>(asked), pending, bound_again ? 1 : 0, static_cast<unsigned long long>(env.renderer->asset_counts().rebound));
    JAGE_CHECK(asked == 2 && bound_again && env.renderer->asset_counts().rebound == 0);
}

// A failed read, a reset of the renderer's ended ids (an import), the id named again: read once more and answered once, and the row
// is drawn after it, not withheld.
JAGE_TEST(streamedassets, a_failed_asset_named_again_after_a_reset_is_read_once_more_and_answered_once) {
    Env env;
    if (!jage::test::require_graphics_device(env.ok(), "streamed assets")) return;
    rn::StreamedAssets sa(*env.renderer, env.project);
    std::string error;
    JAGE_CHECK(sa.start(error));
    AwaitFrames f(env, sa);
    constexpr std::uint64_t kMissing = 0x5e1ea5e0000015a0ull;  // in no database: its read fails
    const jage::ecs::Entity e = f.drawing(kMissing, 0);
    JAGE_CHECK(f.settle());
    const rn::StreamedAssetCounters first = sa.counters();
    std::printf("    first: requested %llu, failed %llu, rows %zu\n", static_cast<unsigned long long>(first.requested), static_cast<unsigned long long>(first.failed), f.rows(e));
    JAGE_CHECK(first.failed == 1 && f.rows(e) == 1);
    const auto list = std::span(&kMissing, 1);
    JAGE_CHECK(sa.wait(list, rn::LoadDetail::Coarse).is_ready());
    JAGE_CHECK(sa.wait(list, rn::LoadDetail::Whole).is_ready());
    env.renderer->forget_ended_assets();
    f.world.get<rn::MeshRenderer>(e)->mesh.id = kMissing;  // named again
    JAGE_CHECK(f.frame() && f.settle());
    const rn::StreamedAssetCounters second = sa.counters();
    std::printf("    after the reset: requested %llu, failed %llu, pending %zu, rows %zu\n", static_cast<unsigned long long>(second.requested), static_cast<unsigned long long>(second.failed), sa.assets_pending(), f.rows(e));
    JAGE_CHECK(second.requested == first.requested + 1 && second.failed == first.failed + 1 && sa.assets_pending() == 0 && f.rows(e) == 1);
}

// `jage render bind-assets`: a mesh of the project binds and says its bytes and time, an id of no asset fails with its reason; one line
// each and exit code 1 (the CLI twin of Assets.Bind, manual 15).
JAGE_TEST(streamedassets, render_bind_assets_prints_a_line_per_id_and_fails_on_an_unknown_one) {
    Env env;
    if (!jage::test::require_graphics_device(env.ok(), "streamed assets")) return;
    JAGE_CHECK(!env.report.meshes.empty());
    if (env.report.meshes.empty()) return;
    char good[17];
    std::snprintf(good, sizeof good, "%016llx", static_cast<unsigned long long>(env.report.meshes.front()));
    const std::string folder(env.project.folder());
    const std::string_view args[] = {"render", "bind-assets", folder, good, "5e1ea5e0000015f0"};
    jage::platform::ProcessResult res;
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, args, res, 1));
    std::printf("%s", res.stdout_text.c_str());
    std::vector<std::string> lines;
    for (std::size_t at = 0; at < res.stdout_text.size();) {
        const std::size_t end = res.stdout_text.find('\n', at);
        lines.push_back(res.stdout_text.substr(at, end - at));
        at = end == std::string::npos ? res.stdout_text.size() : end + 1;
    }
    JAGE_CHECK(res.exit_code == 1 && lines.size() == 2);
    JAGE_CHECK(lines.size() == 2 && lines[0].rfind(std::string(good) + ": bound as a mesh, ", 0) == 0 && lines[0].find(" bytes, ") != std::string::npos);
    JAGE_CHECK(lines.size() == 2 && lines[1].rfind("5e1ea5e0000015f0: failed: ", 0) == 0);
}

// `jage render bind-assets` and an ahead group say the same for one id: a data asset fails, a decal, a sky and a default-bound
// material bind as materials (named twice too), and the group's failed count is 1 exactly where the id is not bound (manual 15).
JAGE_TEST(streamedassets, render_bind_assets_and_an_ahead_group_agree_on_a_data_asset_a_decal_and_a_sky_material) {
    namespace p = jage::platform;
    Env env;
    if (!jage::test::require_graphics_device(env.ok(), "streamed assets")) return;
    const std::string folder(env.project.folder());
    const std::string assets_dir = p::join(folder, "assets");
    JAGE_CHECK(p::create_directories(p::join(assets_dir, "data")) && p::create_directories(p::join(assets_dir, "materials")));
    JAGE_CHECK(p::write_text(p::join(assets_dir, "data/tuning.json"), R"({"speed": 3})"));
    JAGE_CHECK(p::write_text(p::join(assets_dir, "materials/scorch.material.json"), R"({"format": "jage-material", "version": 2, "name": "Scorch", "shader": "Decal", "textures": {}})"));
    JAGE_CHECK(p::write_text(p::join(assets_dir, "materials/sky.skybox.json"), jage::core::json::write(rn::default_sky().to_json())));
    JAGE_CHECK(p::write_text(p::join(assets_dir, "materials/bad.material.json"),
                             R"({"format": "jage-material", "version": 2, "name": "Bad", "shader": "Lit", "properties": {"_Metallic": 999}, "textures": {}})"));
    p::ProcessResult res;
    const std::string_view scan[] = {"assets", "scan", "--project", folder};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, scan, res));
    jage::assets::Database db(folder);
    JAGE_CHECK(db.open());
    const auto drec = db.find_path("data/tuning.json"), mrec = db.find_path("materials/scorch.material.json"), srec = db.find_path("materials/sky.skybox.json");
    const auto brec = db.find_path("materials/bad.material.json");
    JAGE_CHECK(drec != nullptr && mrec != nullptr && srec != nullptr && brec != nullptr);
    if (drec == nullptr || mrec == nullptr || srec == nullptr || brec == nullptr) return;
    // the last two: a material file that does not parse binds as the default material, and a second group on it after its end
    const std::uint64_t ids[5] = {drec->id.value, mrec->id.value, srec->id.value, brec->id.value, brec->id.value};
    rn::StreamedAssets sa(*env.renderer, env.project);
    std::string error;
    JAGE_CHECK(sa.start(error));
    std::uint32_t failed[5] = {9, 9, 9, 9, 9};
    bool bound[5] = {};
    for (std::size_t i = 0; i < 5; ++i) {
        const std::uint64_t one[1] = {ids[i]};
        sa.bind_ahead(i + 1, one);
        rn::StreamedAssets::AheadState st = sa.ahead_state(i + 1);
        for (const jage::test::HangDeadline deadline; st.pending != 0 && deadline.open(); st = sa.ahead_state(i + 1)) {
            sa.upload();
            p::sleep_ns(500'000);
        }
        failed[i] = st.failed;
        bound[i] = env.renderer->asset_bound_now(ids[i]);
        sa.drop_ahead(i + 1);
    }
    std::printf("    ahead groups: data asset failed %u bound %d, decal material failed %u bound %d, sky material failed %u bound %d, unparsed material failed %u then %u "
                "bound %d then %d\n", failed[0], bound[0] ? 1 : 0, failed[1], bound[1] ? 1 : 0, failed[2], bound[2] ? 1 : 0, failed[3], failed[4], bound[3] ? 1 : 0,
                bound[4] ? 1 : 0);
    JAGE_CHECK(failed[0] == 1 && !bound[0] && failed[1] == 0 && bound[1] && failed[2] == 0 && bound[2]);
    JAGE_CHECK(failed[3] == 0 && bound[3] && failed[4] == 0 && bound[4]);
    std::string hex[5];
    for (std::size_t i = 0; i < 5; ++i) {
        char buf[17];
        std::snprintf(buf, sizeof buf, "%016llx", static_cast<unsigned long long>(ids[i]));
        hex[i] = buf;
    }
    const std::string_view args[] = {"render", "bind-assets", folder, hex[0], hex[1], hex[2], hex[3], hex[4]};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, args, res, 1));
    std::printf("%s", res.stdout_text.c_str());
    std::vector<std::string> lines;
    for (std::size_t at = 0; at < res.stdout_text.size();) {
        const std::size_t end = res.stdout_text.find('\n', at);
        lines.push_back(res.stdout_text.substr(at, end - at));
        at = end == std::string::npos ? res.stdout_text.size() : end + 1;
    }
    JAGE_CHECK(lines.size() == 5);
    if (lines.size() != 5) return;
    JAGE_CHECK(lines[0].rfind(hex[0] + ": failed: ", 0) == 0);
    JAGE_CHECK(lines[1].rfind(hex[1] + ": bound as a material, ", 0) == 0);
    JAGE_CHECK(lines[2].rfind(hex[2] + ": bound as a material, ", 0) == 0);
    JAGE_CHECK(lines[3].rfind(hex[3] + ": bound as a material, ", 0) == 0);
    JAGE_CHECK(lines[4].rfind(hex[4] + ": bound as a material, ", 0) == 0);
}

// Streamed TerrainLit, Skybox (6-sided), Volume (LUT + dirt), and ReflectionProbe are finished off the frame and bound with 0 synchronous binds.
JAGE_TEST(streamedassets, streamed_terrain_lit_skybox_and_extra_docs_are_finished_off_the_frame) {
    namespace as = jage::assets;
    namespace p = jage::platform;
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-streamed-terrain-extra-tests", true);
    if (!jage::test::require_graphics_device(dev, "streamed terrain and extra docs")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    if (!error.empty()) return;
    const jage::test::TempDir folder_tmp_1404("streamed-terrain-extra", false);
    const std::string& folder = folder_tmp_1404.path();
    (void)p::remove_directory(folder);
    JAGE_CHECK(sc::Project::create(folder, "TerrainExtra", error));
    const std::string assets_dir = p::join(folder, "assets");
    JAGE_CHECK(p::create_directories(p::join(assets_dir, "models")) && p::create_directories(p::join(assets_dir, "materials")) && p::create_directories(p::join(assets_dir, "textures")) && p::create_directories(p::join(assets_dir, "volumes")));
    {
        std::vector<std::uint8_t> glb_bytes;
        JAGE_CHECK(p::read_file(std::string(JAGE_ASSET_FIXTURES) + "/model/scene.glb", glb_bytes));
        JAGE_CHECK(p::write_file(p::join(assets_dir, "models/scene.glb"), glb_bytes));
    }
    auto make_png = [](std::uint32_t side, std::uint8_t seed) {
        as::Image img;
        img.width = img.height = side;
        img.format = as::PixelFormat::RGBA8;
        img.pixels.resize(static_cast<std::size_t>(side) * side * 4);
        for (std::uint32_t y = 0; y < side; ++y)
            for (std::uint32_t x = 0; x < side; ++x) {
                const std::size_t i = (static_cast<std::size_t>(y) * side + x) * 4;
                img.pixels[i + 0] = static_cast<std::uint8_t>((x * 9 + seed) & 255);
                img.pixels[i + 1] = static_cast<std::uint8_t>((y * 13 + seed) & 255);
                img.pixels[i + 2] = 180;
                img.pixels[i + 3] = 255;
            }
        return as::encode_png(img);
    };
    for (int i = 0; i < 4; ++i) {
        JAGE_CHECK(p::write_file(p::join(assets_dir, "textures/splat_" + std::to_string(i) + ".png"), make_png(32, static_cast<std::uint8_t>(i * 19 + 5))));
        JAGE_CHECK(p::write_file(p::join(assets_dir, "textures/norm_" + std::to_string(i) + ".png"), make_png(32, static_cast<std::uint8_t>(i * 23 + 7))));
    }
    JAGE_CHECK(p::write_file(p::join(assets_dir, "textures/ctrl.png"), make_png(16, 41)));
    JAGE_CHECK(p::write_file(p::join(assets_dir, "textures/holes.png"), make_png(16, 53)));
    for (const char* face : {"front", "back", "left", "right", "up", "down"}) {
        JAGE_CHECK(p::write_file(p::join(assets_dir, std::string("textures/sky_") + face + ".png"), make_png(16, static_cast<std::uint8_t>(face[0]))));
    }
    JAGE_CHECK(p::write_file(p::join(assets_dir, "textures/lens_dirt.png"), make_png(16, 77)));
    JAGE_CHECK(p::write_file(p::join(assets_dir, "textures/lut_strip.png"), make_png(16, 89)));
    JAGE_CHECK(p::write_file(p::join(assets_dir, "textures/probe_baked.png"), make_png(16, 97)));
    JAGE_CHECK(p::write_file(p::join(assets_dir, "textures/cookie.png"), make_png(16, 61)) && p::write_file(p::join(assets_dir, "textures/sheet.png"), make_png(64, 29)));
    JAGE_CHECK(p::write_text(p::join(assets_dir, "textures/ramp.ies"), rn::light_profile_pattern_text(rn::LightProfilePattern::Ramp)));
    rn::MaterialAsset tmat;
    tmat.shader = "TerrainLit";
    tmat.terrain.layers.resize(4);
    for (int i = 0; i < 4; ++i) {
        tmat.textures["_Splat" + std::to_string(i)] = "textures/splat_" + std::to_string(i) + ".png";
        tmat.textures["_Normal" + std::to_string(i)] = "textures/norm_" + std::to_string(i) + ".png";
    }
    tmat.textures["_Control"] = "textures/ctrl.png";
    tmat.textures["_TerrainHolesTexture"] = "textures/holes.png";
    JAGE_CHECK(p::write_text(p::join(assets_dir, "materials/terrain.material.json"), jage::core::json::write(tmat.to_json())));
    rn::MaterialAsset imat;
    imat.shader = "Lit";
    imat.textures["_BaseMap"] = "textures/splat_0.png";
    JAGE_CHECK(p::write_text(p::join(assets_dir, "materials/imp_lit.material.json"), jage::core::json::write(imat.to_json())));
    rn::SkyboxMaterial sky;
    sky.shader = std::string(rn::kFaceSky);
    sky.textures["pos_x"] = "textures/sky_right.png";
    sky.textures["neg_x"] = "textures/sky_left.png";
    sky.textures["pos_y"] = "textures/sky_up.png";
    sky.textures["neg_y"] = "textures/sky_down.png";
    sky.textures["pos_z"] = "textures/sky_front.png";
    sky.textures["neg_z"] = "textures/sky_back.png";
    JAGE_CHECK(p::write_text(p::join(assets_dir, "materials/six_sky.skybox.json"), jage::core::json::write(sky.to_json())));
    rn::VolumeProfile vp;
    vp.name = "grade";
    vp.settings.bloom.dirt_texture = {"textures/lens_dirt.png", true};
    vp.settings.color_lookup.texture = {"textures/lut_strip.png", true};
    JAGE_CHECK(p::write_text(p::join(assets_dir, "volumes/grade.volume.json"), jage::core::json::write(vp.to_json())));
    p::ProcessResult scan_res;
    const std::string_view scan[] = {"assets", "scan", "--project", folder};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, scan, scan_res));
    sc::Project project;
    JAGE_CHECK(project.open(folder, error));
    as::Database db(folder);
    JAGE_CHECK(db.open());
    const auto sheet = db.find_path("textures/sheet.png"), cookie = db.find_path("textures/cookie.png"), ies = db.find_path("textures/ramp.ies");
    JAGE_CHECK(sheet != nullptr && cookie != nullptr && ies != nullptr);
    if (sheet == nullptr || cookie == nullptr || ies == nullptr) return;
    jage::core::json::Value sprites;
    jage::core::json::ParseError perr;
    JAGE_CHECK(jage::core::json::parse(R"({"sprite_mode": "multiple", "sprites": [{"name": "tile", "rect": [0, 0, 32, 32]}]})", sprites, perr));
    JAGE_CHECK(db.set_entry_settings(sheet->id, std::move(sprites)) && db.save_manifest());
    db.scan();
    std::uint64_t sprite_id = 0;
    for (const as::SubAsset& sub : db.find_path("textures/sheet.png")->subassets) if (sub.name == "sprite:tile") sprite_id = sub.id.value;
    JAGE_CHECK(sprite_id != 0 && db.save());
    const auto trec = db.find_path("materials/terrain.material.json");
    const auto irec = db.find_path("materials/imp_lit.material.json");
    const auto mrec = db.find_path("models/scene.glb");
    const auto srec = db.find_path("materials/six_sky.skybox.json");
    const auto vrec = db.find_path("volumes/grade.volume.json");
    const auto prec = db.find_path("textures/probe_baked.png");
    JAGE_CHECK(trec != nullptr && irec != nullptr && mrec != nullptr && srec != nullptr && vrec != nullptr && prec != nullptr);
    if (trec == nullptr || irec == nullptr || mrec == nullptr || srec == nullptr || vrec == nullptr || prec == nullptr) return;
    as::AssetId imp_mesh_id = mrec->id;
    for (const as::SubAsset& sa : mrec->subassets) {
        if (sa.name.starts_with("mesh:")) { imp_mesh_id = sa.id; break; }
    }
    rn::Impostor imp_comp;
    const std::uint64_t imp_key = rn::impostor_key(imp_mesh_id.value, irec->id.value, imp_comp);
    // Pre-derive TerrainLit slices into the derivation cache so bind hits JAGETEX3 with 0 mips built.
    rn::TerrainMaterialPlan tplan;
    JAGE_CHECK(rn::plan_terrain_material_arrays(db, "materials/terrain.material.json", tplan, error));
    std::vector<rn::TerrainSlicePlan> slices;
    for (const rn::TerrainArrayPlan& ap : tplan.arrays) slices.insert(slices.end(), ap.slices.begin(), ap.slices.end());
    JAGE_CHECK(rn::prederive_terrain_slices(db.derivations(), slices).failed == 0);
    sc::Document doc;
    {
        jage::core::json::Object mr;
        mr.emplace_back("material", jage::core::json::Value(trec->id.str()));
        doc.create("terrain_patch", sc::LocalId{}).components["MeshRenderer"] = jage::core::json::Value(std::move(mr));
        jage::core::json::Object imp_mr;
        imp_mr.emplace_back("mesh", jage::core::json::Value(imp_mesh_id.str()));
        imp_mr.emplace_back("material", jage::core::json::Value(irec->id.str()));
        jage::core::json::Object imp_o;
        sc::Entity& imp_e = doc.create("impostor_prop", sc::LocalId{});
        imp_e.components["MeshRenderer"] = jage::core::json::Value(std::move(imp_mr));
        imp_e.components["Impostor"] = jage::core::json::Value(std::move(imp_o));
        jage::core::json::Object env_o;
        env_o.emplace_back("skybox", jage::core::json::Value(srec->id.str()));
        doc.create("env", sc::LocalId{}).components["Environment"] = jage::core::json::Value(std::move(env_o));
        jage::core::json::Object vol_o;
        vol_o.emplace_back("profile", jage::core::json::Value(vrec->id.str()));
        doc.create("vol", sc::LocalId{}).components["Volume"] = jage::core::json::Value(std::move(vol_o));
        jage::core::json::Object rp_o;
        rp_o.emplace_back("baked_texture", jage::core::json::Value(prec->id.str()));
        doc.create("probe", sc::LocalId{}).components["ReflectionProbe"] = jage::core::json::Value(std::move(rp_o));
        jage::core::json::Object lamp_o;
        lamp_o.emplace_back("cookie", jage::core::json::Value(cookie->id.str()));
        lamp_o.emplace_back("profile", jage::core::json::Value(ies->id.str()));
        doc.create("lamp", sc::LocalId{}).components["Light"] = jage::core::json::Value(std::move(lamp_o));
    }
    rn::RenderSettings grid;
    grid.impostor_frames = 4;
    grid.impostor_frame_size = 16;
    std::vector<rn::ProjectImpostor> packed;
    JAGE_CHECK(rn::derive_project_impostors(project, db, doc, grid, jage::shaders::default_profile(), packed, error) && packed.size() == 1);
    const auto hits = rn::impostor_packed_hit_count();
    const auto bakes = rn::impostor_bake_count();
    rn::StreamedAssets sa(renderer, project);
    sa.set_impostor_grid(grid);
    JAGE_CHECK(sa.start(error));
    JAGE_CHECK(sa.want_prefab_document(99, "terrain_extra", doc));
    sa.want(1, {&sprite_id, 1});
    // the frame's thread stands still: every picture and mesh is on the device before it takes one, but the probe's strip, which its atlas packs
    constexpr std::uint64_t kStrip = 16 * 16 * 4;
    const std::uint64_t frame = dev->frame_index();
    rn::StreamedAssetCounters made;
    for (const jage::test::HangDeadline deadline; deadline.open() && ((made = sa.counters()).in_flight == 0 || made.ready < made.in_flight || made.copies_in_flight != 0);) p::sleep_ns(200'000);
    std::printf("    without a frame: %u of %u assets ready, %llu textures of %llu bytes loaded, %llu bytes left for the frame\n", made.ready, made.in_flight,
                static_cast<unsigned long long>(made.textures_loaded), static_cast<unsigned long long>(made.loaded_bytes), static_cast<unsigned long long>(made.prefab_prepared_bytes));
    JAGE_CHECK(made.in_flight != 0 && made.ready == made.in_flight && made.prefab_prepared_bytes <= kStrip && dev->frame_index() == frame);
    const std::int64_t t0 = p::monotonic_ns();
    while ((sa.prefabs_pending() > 0 || !sa.ready(1)) && p::monotonic_ns() - t0 < 30'000'000'000LL) {
        sa.upload({.left_ns = 0});
        p::sleep_ns(200'000);
    }
    const rn::StreamedAssetCounters cnt = sa.counters();
    JAGE_CHECK(cnt.frame_bytes_peak <= kStrip && sa.ready(1) && renderer.sprite_binding(sprite_id) != nullptr);
    JAGE_CHECK(renderer.light_cookie_bound(cookie->id.value) && renderer.light_profile_bound(ies->id.value) && dev->gpu_errors() == 0);
    std::printf("    streamed terrain+sky+extra: sync=%llu failed=%llu bound=%llu sky=%d vol=%d probe=%d imp=%d\n",
                static_cast<unsigned long long>(cnt.synchronous), static_cast<unsigned long long>(cnt.failed),
                static_cast<unsigned long long>(cnt.bound), renderer.skybox_bound(srec->id.value) ? 1 : 0,
                renderer.volumes().profile(vrec->id.value) != nullptr ? 1 : 0, renderer.reflection_probe_bound(prec->id.value) ? 1 : 0,
                renderer.impostor_bound(imp_key) ? 1 : 0);
    JAGE_CHECK(sa.prefabs_pending() == 0 && cnt.synchronous == 0 && cnt.failed == 0);
    JAGE_CHECK(renderer.materials().find(trec->id.str()) != 0xFFFFFFFFu);
    JAGE_CHECK(renderer.skybox_bound(srec->id.value));
    JAGE_CHECK(renderer.volumes().profile(vrec->id.value) != nullptr);
    JAGE_CHECK(renderer.reflection_probe_bound(prec->id.value));
    JAGE_CHECK(rn::impostor_packed_hit_count() > hits && rn::impostor_bake_count() == bakes);
    JAGE_CHECK(renderer.impostor_bound(imp_key));
    // Re-run the same TerrainLit + Impostor + Skybox + Volume + ReflectionProbe prefab with the job pool stopped (inline decode path).
    rn::Renderer renderer_inline(*dev);
    JAGE_CHECK(renderer_inline.init(error));
    jage::jobs::stop();
    std::atomic<bool> inline_done{false};
    std::thread inline_drainer([&] {
        rn::StreamedAssets sa_inline(renderer_inline, project);
        sa_inline.set_impostor_grid(grid);
        std::string ierr;
        JAGE_CHECK(sa_inline.start(ierr));
        JAGE_CHECK(sa_inline.want_prefab_document(100, "terrain_extra_inline", doc));
        for (const jage::test::HangDeadline deadline(60.0); sa_inline.prefabs_pending() > 0 && deadline.open();) {
            sa_inline.upload({.left_ns = 0});
            p::sleep_ns(200'000);
        }
        const rn::StreamedAssetCounters icnt = sa_inline.counters();
        std::printf("    streamed terrain+sky+extra (no job pool): sync=%llu failed=%llu bound=%llu sky=%d vol=%d probe=%d imp=%d\n",
                    static_cast<unsigned long long>(icnt.synchronous), static_cast<unsigned long long>(icnt.failed),
                    static_cast<unsigned long long>(icnt.bound), renderer_inline.skybox_bound(srec->id.value) ? 1 : 0,
                    renderer_inline.volumes().profile(vrec->id.value) != nullptr ? 1 : 0, renderer_inline.reflection_probe_bound(prec->id.value) ? 1 : 0,
                    renderer_inline.impostor_bound(imp_key) ? 1 : 0);
        JAGE_CHECK(sa_inline.prefabs_pending() == 0 && icnt.synchronous == 0 && icnt.failed == 0);
        JAGE_CHECK(renderer_inline.materials().find(trec->id.str()) != 0xFFFFFFFFu);
        JAGE_CHECK(renderer_inline.skybox_bound(srec->id.value));
        JAGE_CHECK(renderer_inline.volumes().profile(vrec->id.value) != nullptr);
        JAGE_CHECK(renderer_inline.reflection_probe_bound(prec->id.value));
        JAGE_CHECK(renderer_inline.impostor_bound(imp_key));
        inline_done.store(true, std::memory_order_release);
    });
    for (const jage::test::HangDeadline deadline(90.0); !inline_done.load(std::memory_order_acquire) && deadline.open();) p::sleep_ns(5'000'000);
    if (!inline_done.load(std::memory_order_acquire)) {
        std::printf("    FAIL: TerrainLit+Skybox+ExtraDoc with no job pool deadlocked\n");
        std::fflush(stdout);
        std::_Exit(1);
    }
    inline_drainer.join();
    jage::jobs::start();
    (void)p::remove_directory(folder);
}

namespace {

// Writes a Terrain-family material, a Skybox material, an unparseable plain material and a Volume profile into `env`, scans
// the project and returns their asset ids.
struct SyncTestAssets {
    std::uint64_t terrain_id = 0;
    std::uint64_t skybox_id = 0;
    std::uint64_t bad_plain_id = 0;
    std::uint64_t volume_id = 0;
};

bool write_sync_test_assets(Env& env, SyncTestAssets& out) {
    namespace p = jage::platform;
    const std::string folder(env.project.folder());
    const std::string assets_dir = p::join(folder, "assets");
    if (!p::create_directories(p::join(assets_dir, "materials")) || !p::create_directories(p::join(assets_dir, "volumes"))) return false;
    rn::MaterialAsset terrain;
    terrain.name = "Ground";
    terrain.shader = "TerrainLit";
    terrain.terrain.enable_height_blend = true;
    rn::TerrainLayerProperties layer;
    layer.metallic = 0.1f;
    layer.smoothness = 0.4f;
    terrain.terrain.layers.push_back(layer);
    if (!p::write_text(p::join(assets_dir, "materials/terrain.material.json"), jage::core::json::write(terrain.to_json()))) return false;
    if (!p::write_text(p::join(assets_dir, "materials/sky.skybox.json"), jage::core::json::write(rn::default_sky().to_json()))) return false;
    // Out-of-range _Metallic fails MaterialAsset::from_json while keeping a valid shader and properties object.
    if (!p::write_text(p::join(assets_dir, "materials/bad.material.json"),
            R"({"format": "jage-material", "version": 2, "name": "Bad", "shader": "Lit", "properties": {"_Metallic": 999}, "textures": {}})")) return false;
    rn::VolumeProfile profile;
    profile.name = "Post";
    profile.settings.bloom.intensity.override = true;
    profile.settings.bloom.intensity.value = 0.75f;
    if (!p::write_text(p::join(assets_dir, "volumes/post.volume.json"), jage::core::json::write(profile.to_json()))) return false;
    p::ProcessResult res;
    const std::string_view scan[] = {"assets", "scan", "--project", folder};
    if (!jage::test::run_process(JAGE_CLI_BINARY, scan, res)) return false;
    jage::assets::Database db(folder);
    if (!db.open()) return false;
    const auto trec = db.find_path("materials/terrain.material.json");
    const auto srec = db.find_path("materials/sky.skybox.json");
    const auto brec = db.find_path("materials/bad.material.json");
    const auto vrec = db.find_path("volumes/post.volume.json");
    if (trec == nullptr || srec == nullptr || brec == nullptr || vrec == nullptr) return false;
    out.terrain_id = trec->id.value;
    out.skybox_id = srec->id.value;
    out.bad_plain_id = brec->id.value;
    out.volume_id = vrec->id.value;
    return true;
}

std::string hex16_id(std::uint64_t id) {
    char buf[17];
    std::snprintf(buf, sizeof buf, "%016llx", static_cast<unsigned long long>(id));
    return buf;
}

bool drain_chunk(rn::StreamedAssets& sa, std::uint32_t chunk) {
    for (const jage::test::HangDeadline deadline; !sa.ready(chunk) && deadline.open();) {
        sa.upload();
        jage::platform::sleep_ns(200'000);
    }
    return sa.ready(chunk);
}

}  // namespace

// Streamed Terrain, Skybox, unparseable plain material and prefab extra documents (Volume, Environment, Impostor)
// uploaded off the schema owner thread emit zero read-check errors.
JAGE_TEST(streamedassets, synchronous_materials_and_extra_docs_uploaded_off_the_owner_pass_the_read_check) {
    Env env;
    if (!jage::test::require_graphics_device(env.ok(), "streamed assets")) return;
    JAGE_CHECK(!env.report.meshes.empty());
    if (env.report.meshes.empty()) return;
    SyncTestAssets a;
    JAGE_CHECK(write_sync_test_assets(env, a));
    if (a.terrain_id == 0) return;
    jage::schema::set_owner_thread();
    const std::uint64_t mesh = env.report.meshes.front();

    // 1. Prefab with a Terrain-family material uploaded off the owner thread.
    {
        rn::StreamedAssets sa(*env.renderer, env.project);
        std::string error;
        JAGE_CHECK(sa.start(error));
        UnscopedReads unscoped;
        JAGE_CHECK(sa.want_prefab_document(101, "terrain-prefab", prefab_of(mesh, a.terrain_id)));
        bool drained = false;
        std::thread uploader([&] { drained = drain_prefabs(sa); });
        uploader.join();
        for (const std::string& msg : unscoped.messages) std::printf("    [terrain prefab] %s\n", msg.c_str());
        JAGE_CHECK(drained && env.renderer->bound_material(a.terrain_id) != 0xFFFFFFFFu && unscoped.count.load() == 0);
    }

    // 2. Streamed chunk with a Terrain-family material uploaded off the owner thread.
    {
        Env env2;
        if (!jage::test::require_graphics_device(env2.ok(), "streamed assets")) return;
        SyncTestAssets a2;
        JAGE_CHECK(write_sync_test_assets(env2, a2));
        if (a2.terrain_id == 0) return;
        rn::StreamedAssets sa(*env2.renderer, env2.project);
        std::string error;
        JAGE_CHECK(sa.start(error));
        UnscopedReads unscoped;
        const std::uint64_t ids[] = {a2.terrain_id};
        sa.want(10, ids);
        bool ready = false;
        std::thread uploader([&] { ready = drain_chunk(sa, 10); });
        uploader.join();
        for (const std::string& msg : unscoped.messages) std::printf("    [terrain chunk] %s\n", msg.c_str());
        JAGE_CHECK(ready && env2.renderer->bound_material(a2.terrain_id) != 0xFFFFFFFFu && unscoped.count.load() == 0);
    }

    // 3. Prefab with Environment.skybox (extra doc) and streamed chunk with a Skybox material uploaded off the owner thread.
    {
        Env env3;
        if (!jage::test::require_graphics_device(env3.ok(), "streamed assets")) return;
        SyncTestAssets a3;
        JAGE_CHECK(write_sync_test_assets(env3, a3));
        if (a3.skybox_id == 0 || env3.report.meshes.empty()) return;
        sc::Document doc = prefab_of(env3.report.meshes.front(), env3.report.materials.front());
        doc.create("sky", sc::LocalId{}).components["Environment"] =
            jage::core::json::Value(jage::core::json::Object{{"skybox", jage::core::json::Value(hex16_id(a3.skybox_id))}});
        rn::StreamedAssets sa(*env3.renderer, env3.project);
        std::string error;
        JAGE_CHECK(sa.start(error));
        UnscopedReads unscoped;
        JAGE_CHECK(sa.want_prefab_document(103, "skybox-prefab", doc));
        const std::uint64_t sky_ids[] = {a3.skybox_id};
        sa.want(11, sky_ids);
        bool drained = false, ready = false;
        std::thread uploader([&] {
            drained = drain_prefabs(sa);
            ready = drain_chunk(sa, 11);
        });
        uploader.join();
        for (const std::string& msg : unscoped.messages) std::printf("    [skybox] %s\n", msg.c_str());
        JAGE_CHECK(drained && ready && env3.renderer->skybox_bound(a3.skybox_id) && unscoped.count.load() == 0);
    }

    // 4. Prefab with a Volume extra document uploaded off the owner thread.
    {
        Env env4;
        if (!jage::test::require_graphics_device(env4.ok(), "streamed assets")) return;
        SyncTestAssets a4;
        JAGE_CHECK(write_sync_test_assets(env4, a4));
        if (a4.volume_id == 0 || env4.report.meshes.empty()) return;
        sc::Document doc = prefab_of(env4.report.meshes.front(), env4.report.materials.front());
        doc.create("post", sc::LocalId{}).components["Volume"] =
            jage::core::json::Value(jage::core::json::Object{{"profile", jage::core::json::Value(hex16_id(a4.volume_id))}});
        rn::StreamedAssets sa(*env4.renderer, env4.project);
        std::string error;
        JAGE_CHECK(sa.start(error));
        UnscopedReads unscoped;
        JAGE_CHECK(sa.want_prefab_document(104, "volume-prefab", doc));
        bool drained = false;
        std::thread uploader([&] { drained = drain_prefabs(sa); });
        uploader.join();
        for (const std::string& msg : unscoped.messages) std::printf("    [volume prefab] %s\n", msg.c_str());
        JAGE_CHECK(drained && env4.renderer->volumes().profile(a4.volume_id) != nullptr && unscoped.count.load() == 0);
    }

    // 5. Prefab and streamed chunk with a plain material whose JSON fails to parse uploaded off the owner thread.
    {
        Env env5;
        if (!jage::test::require_graphics_device(env5.ok(), "streamed assets")) return;
        SyncTestAssets a5;
        JAGE_CHECK(write_sync_test_assets(env5, a5));
        if (a5.bad_plain_id == 0 || env5.report.meshes.empty()) return;
        rn::StreamedAssets sa(*env5.renderer, env5.project);
        std::string error;
        JAGE_CHECK(sa.start(error));
        UnscopedReads unscoped;
        JAGE_CHECK(sa.want_prefab_document(105, "bad-plain-prefab", prefab_of(env5.report.meshes.front(), a5.bad_plain_id)));
        const std::uint64_t bad_ids[] = {a5.bad_plain_id};
        sa.want(12, bad_ids);
        bool drained = false, ready = false;
        std::thread uploader([&] {
            drained = drain_prefabs(sa);
            ready = drain_chunk(sa, 12);
        });
        uploader.join();
        for (const std::string& msg : unscoped.messages) std::printf("    [bad plain] %s\n", msg.c_str());
        JAGE_CHECK(drained && ready && unscoped.count.load() == 0);
    }

    // 6. Prefab with an Impostor extra document (exercises derive_project_impostors + read_bake_material off the owner).
    {
        Env env6;
        if (!jage::test::require_graphics_device(env6.ok(), "streamed assets")) return;
        if (env6.report.meshes.empty() || env6.report.materials.empty()) return;
        const std::uint64_t imesh = env6.report.meshes.front(), imat = env6.report.materials.front();
        rn::Impostor imp_comp;
        imp_comp.frames = 4;
        imp_comp.frame_size = 16;
        const std::uint64_t imp_key = rn::impostor_key(imesh, imat, imp_comp);
        sc::Document doc;
        jage::core::json::Object imp_mr;
        imp_mr.emplace_back("mesh", jage::core::json::Value(hex16_id(imesh)));
        imp_mr.emplace_back("material", jage::core::json::Value(hex16_id(imat)));
        jage::core::json::Object imp_o;
        imp_o.emplace_back("frames", jage::core::json::Value(4));
        imp_o.emplace_back("frame_size", jage::core::json::Value(16));
        sc::Entity& imp_e = doc.create("impostor_prop", sc::LocalId{});
        imp_e.components["MeshRenderer"] = jage::core::json::Value(std::move(imp_mr));
        imp_e.components["Impostor"] = jage::core::json::Value(std::move(imp_o));
        rn::StreamedAssets sa(*env6.renderer, env6.project);
        std::string error;
        JAGE_CHECK(sa.start(error));
        UnscopedReads unscoped;
        JAGE_CHECK(sa.want_prefab_document(106, "impostor-prefab", doc));
        bool drained = false;
        std::thread uploader([&] { drained = drain_prefabs(sa); });
        uploader.join();
        for (const std::string& msg : unscoped.messages) std::printf("    [impostor prefab] %s\n", msg.c_str());
        JAGE_CHECK(drained && env6.renderer->impostor_bound(imp_key) && unscoped.count.load() == 0);
    }
}

// Uploading Terrain, Skybox, Volume, Impostor and unparseable plain material prefabs/chunks off the owner thread while the
// owner continuously changes their schema definitions produces zero read-check errors and zero TSan races.
JAGE_TEST(streamedassets, synchronous_materials_and_extra_docs_uploaded_off_the_owner_race_no_definition_change) {
    Env env;
    if (!jage::test::require_graphics_device(env.ok(), "streamed assets")) return;
    JAGE_CHECK(!env.report.meshes.empty() && !env.report.materials.empty());
    if (env.report.meshes.empty() || env.report.materials.empty()) return;
    SyncTestAssets a;
    JAGE_CHECK(write_sync_test_assets(env, a));
    if (a.terrain_id == 0) return;
    jage::schema::set_owner_thread();
    const char* names[] = {"UrpTerrainMaterial", "UrpTerrainLayer", "UrpSurfaceMaterial", "Volume", "Environment", "Impostor", "MeshRenderer"};
    std::vector<const jage::schema::Type*> types;
    std::vector<std::string_view> kept_docs;
    for (const char* n : names) {
        const jage::schema::Type* t = jage::schema::find_type(n);
        JAGE_CHECK(t != nullptr);
        if (t == nullptr) return;
        types.push_back(t);
        kept_docs.push_back(t->doc);
    }
    const std::uint64_t imesh = env.report.meshes.front(), imat = env.report.materials.front();
    rn::Impostor imp_comp;
    imp_comp.frames = 4;
    imp_comp.frame_size = 16;
    const std::uint64_t imp_key = rn::impostor_key(imesh, imat, imp_comp);
    sc::Document doc = prefab_of(imesh, a.terrain_id);
    doc.create("sky", sc::LocalId{}).components["Environment"] =
        jage::core::json::Value(jage::core::json::Object{{"skybox", jage::core::json::Value(hex16_id(a.skybox_id))}});
    doc.create("post", sc::LocalId{}).components["Volume"] =
        jage::core::json::Value(jage::core::json::Object{{"profile", jage::core::json::Value(hex16_id(a.volume_id))}});
    {
        jage::core::json::Object imp_mr;
        imp_mr.emplace_back("mesh", jage::core::json::Value(hex16_id(imesh)));
        imp_mr.emplace_back("material", jage::core::json::Value(hex16_id(imat)));
        jage::core::json::Object imp_o;
        imp_o.emplace_back("frames", jage::core::json::Value(4));
        imp_o.emplace_back("frame_size", jage::core::json::Value(16));
        sc::Entity& imp_e = doc.create("impostor_prop", sc::LocalId{});
        imp_e.components["MeshRenderer"] = jage::core::json::Value(std::move(imp_mr));
        imp_e.components["Impostor"] = jage::core::json::Value(std::move(imp_o));
    }
    // Pre-derive the impostor so the reader thread still runs all Impostor and MaterialAsset schema reads without a >100 ms encode wait.
    {
        jage::assets::Database db(env.project.folder());
        JAGE_CHECK(db.open());
        std::vector<rn::ProjectImpostor> pre;
        std::string ierr;
        JAGE_CHECK(rn::derive_project_impostors(env.project, db, doc, rn::RenderSettings{}, jage::shaders::default_profile(), pre, ierr));
    }
    rn::StreamedAssets sa(*env.renderer, env.project);
    std::string error;
    JAGE_CHECK(sa.start(error));
    UnscopedReads unscoped;
    JAGE_CHECK(sa.want_prefab_document(201, "sync-churn", doc));
    const std::uint64_t chunk_ids[] = {a.terrain_id, a.skybox_id, a.bad_plain_id};
    sa.want(20, chunk_ids);
    std::atomic<bool> done{false};
    bool drained = false, ready = false;
    std::thread uploader([&] {
        drained = drain_prefabs(sa);
        ready = drain_chunk(sa, 20);
        done.store(true, std::memory_order_release);
    });
    int changes = 0;
    const std::int64_t t0 = jage::platform::monotonic_ns();
    while (!done.load(std::memory_order_acquire) && jage::platform::monotonic_ns() - t0 < 30'000'000'000LL) {
        for (std::size_t i = 0; i < types.size(); ++i) {
            jage::schema::Type changed = *types[i];
            changed.doc = changes % 2 == 0 ? std::string_view("churned during synchronous upload") : kept_docs[i];
            JAGE_CHECK(jage::schema::register_type(std::move(changed)));
            ++changes;
        }
    }
    uploader.join();
    for (std::size_t i = 0; i < types.size(); ++i) {
        jage::schema::Type restored = *types[i];
        restored.doc = kept_docs[i];
        (void)jage::schema::register_type(std::move(restored));
    }
    for (const std::string& msg : unscoped.messages) std::printf("    [churn] %s\n", msg.c_str());
    std::printf("    synchronous upload churn: drained=%d ready=%d changes=%d unscoped=%d\n", drained ? 1 : 0, ready ? 1 : 0, changes, unscoped.count.load());
    JAGE_CHECK(drained && ready && changes >= 1 && unscoped.count.load() == 0);
    JAGE_CHECK(env.renderer->bound_material(a.terrain_id) != 0xFFFFFFFFu);
    JAGE_CHECK(env.renderer->skybox_bound(a.skybox_id));
    JAGE_CHECK(env.renderer->volumes().profile(a.volume_id) != nullptr);
    JAGE_CHECK(env.renderer->impostor_bound(imp_key));
}

// Project-data census binds model material:* sub-assets, standalone .shadergraph.json, and v5 world index materials + HLOD
// without uploading project texture images, and refuses a pre-v5 world index loudly.
JAGE_TEST(streamedassets, the_shader_census_enumerates_model_materials_standalone_graphs_and_v5_world_index) {
    namespace p = jage::platform;
    namespace st = jage::streaming;
    Env env;
    if (!jage::test::require_graphics_device(env.ok(), "streamed assets")) return;
    const std::string folder(env.project.folder());
    const std::string assets_dir = p::join(folder, "assets");
    std::string graph_text;
    JAGE_CHECK(p::read_text(p::join(JAGE_GRAPH_FIXTURES, "panel.shadergraph.json"), graph_text));
    JAGE_CHECK(p::create_directories(p::join(assets_dir, "graphs")));
    JAGE_CHECK(p::write_text(p::join(assets_dir, "graphs/Standalone.shadergraph.json"), graph_text));
    namespace sg = jage::shadergraph;
    sg::Graph ground = sg::new_graph("ground", sg::TargetMaterial::Lit);
    std::string surface, why;
    JAGE_CHECK(sg::add_node(ground, "TerrainSurface", 0, 0, jage::core::json::Value(jage::core::json::Object{}), surface, why));
    JAGE_CHECK(sg::connect(ground, surface, 0, ground.fragment_blocks.front(), 0, why));
    JAGE_CHECK(sg::save_graph(p::join(assets_dir, "graphs/Ground.shadergraph.json"), ground, why));
    // Add a baked HLOD proxy folder and build the v5 world index at default_index_path.
    const std::string hlod_dir = p::join(folder, "scenes/world/hlod/000_000");
    JAGE_CHECK(p::create_directories(hlod_dir) && p::write_text(p::join(hlod_dir, "index.json"), "{}"));
    p::ProcessResult res;
    const std::string_view scan[] = {"assets", "scan", "--project", folder};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, scan, res));
    st::BuildResult built;
    std::string error;
    JAGE_CHECK(st::build_world_index(env.project, "world", st::BuildOptions{}, built, error) && built.errors() == 0);
    const std::string index_path = st::default_index_path(env.project, "world");
    JAGE_CHECK(p::create_directories(p::parent_path(index_path)) && p::write_file(index_path, built.bytes));

    jage::assets::Database db(folder);
    JAGE_CHECK(db.open());
    db.ensure_indexed();
    jage::assets::AssetId model_mat_id{};
    jage::assets::AssetId standalone_graph_id{};
    for (const jage::assets::AssetRecord& rec : db.records()) {
        if (rec.path == "graphs/Standalone.shadergraph.json") standalone_graph_id = rec.id;
        for (const jage::assets::SubAsset& sub : rec.subassets) {
            if (sub.name.starts_with("material:") && !model_mat_id.valid()) model_mat_id = sub.id;
        }
    }
    JAGE_CHECK(model_mat_id.valid() && standalone_graph_id.valid());
    const std::uint64_t img_bytes_before = env.renderer->textures().image_bytes();
    const bool bound = rn::bind_material_assets(*env.renderer, env.project, error);
    char mhex[24], ghex[24];
    std::snprintf(mhex, sizeof mhex, "%016llx", static_cast<unsigned long long>(model_mat_id.value));
    std::snprintf(ghex, sizeof ghex, "%016llx", static_cast<unsigned long long>(standalone_graph_id.value));
    const bool has_model_mat = env.renderer->materials().find(mhex) != 0xFFFFFFFFu;
    const bool has_graph = env.renderer->materials().find(std::string("census-graph:") + ghex) != 0xFFFFFFFFu;
    const bool has_hlod = env.renderer->materials().find("jage/hlod-proxy") != 0xFFFFFFFFu;
    const std::uint64_t uploaded_bytes = env.renderer->textures().image_bytes() - img_bytes_before;
    std::printf("    project-data census: bound %d, model_mat %d, standalone_graph %d, hlod %d, uploaded_bytes %llu\n",
                bound ? 1 : 0, has_model_mat ? 1 : 0, has_graph ? 1 : 0, has_hlod ? 1 : 0, static_cast<unsigned long long>(uploaded_bytes));
    JAGE_CHECK(bound && has_model_mat && has_graph && has_hlod && uploaded_bytes <= 1024);

    namespace r = jage::rhi;
    rn::RenderSettings ldr;
    ldr.scene_hdr = false;
    ldr.msaa = 1;
    r::record_pipelines(true);
    env.renderer->set_threaded_pipelines(true, 0);
    JAGE_CHECK(env.renderer->census(ldr, mesh_census()) > 0);
    JAGE_CHECK(env.renderer->threaded_jobs_asked() == 0);
    env.renderer->set_threaded_pipelines(false);
    const auto dropped = env.renderer->census_unlisted_groups();
    const auto listed = r::describe_pipeline_list(r::recorded_pipelines_without(dropped));
    r::record_pipelines(false);
    const auto has_ldr = [&](std::string_view vertex) {
        return std::any_of(listed.begin(), listed.end(), [&](const r::ListedPipeline& pipe) {
            return pipe.first_entry.starts_with(vertex) && pipe.attributes > 0 && pipe.color_formats.size() == 1 && pipe.color_formats[0] == r::Format::RGBA8Srgb;
        });
    };
    JAGE_CHECK(has_ldr("vsHlod"));
    JAGE_CHECK(has_ldr("vsMain"));
    JAGE_CHECK(has_ldr("vsTerrain"));

    // Replace world.jageworld with a valid v4 index (no section 7) and verify census fails loudly.
    std::vector<std::uint8_t> v4(built.bytes.begin(), built.bytes.begin() + static_cast<std::ptrdiff_t>(st::kHeaderBytes));
    const std::uint32_t ver4 = st::kIndexVersionLayers, sec4 = 4;
    std::memcpy(v4.data() + 8, &ver4, 4);
    std::memcpy(v4.data() + 20, &sec4, 4);
    v4.resize(st::kHeaderBytes + 4 * st::kSectionEntryBytes, 0);
    for (std::uint32_t s = 0; s < 4; ++s) {
        std::uint32_t e[4]{};
        std::memcpy(e, built.bytes.data() + st::kHeaderBytes + s * st::kSectionEntryBytes, 16);
        while (v4.size() % 8 != 0) v4.push_back(0);
        const auto off = static_cast<std::uint32_t>(v4.size());
        v4.insert(v4.end(), built.bytes.begin() + e[2], built.bytes.begin() + e[2] + e[3]);
        e[2] = off;
        std::memcpy(v4.data() + st::kHeaderBytes + s * st::kSectionEntryBytes, e, 16);
    }
    while (v4.size() % 8 != 0) v4.push_back(0);
    const jage::core::Sha256 footer = jage::core::sha256(v4);
    v4.insert(v4.end(), footer.bytes.begin(), footer.bytes.end());
    JAGE_CHECK(p::write_file(index_path, v4));
    error.clear();
    const bool bound_v4 = rn::bind_material_assets(*env.renderer, env.project, error);
    std::printf("    pre-v5 refusal: bound %d, error: %s\n", bound_v4 ? 1 : 0, error.c_str());
    JAGE_CHECK(!bound_v4 && error.find("version 4") != std::string::npos && error.find("section 7") != std::string::npos);
    // the world's streaming folder linked out of cache/: the census refuses the index as the build does
    const jage::test::TempDir away_dir("streamed-census-away");
    const std::string world_dir(p::parent_path(index_path));
    std::vector<p::FileInfo> world_files;
    JAGE_CHECK(p::list_directory(world_dir, world_files));
    for (const p::FileInfo& f : world_files) JAGE_CHECK(!f.directory && p::remove_file(p::join(world_dir, f.name)));
    JAGE_CHECK(p::write_file(p::join(away_dir.path(), "world.jageworld"), built.bytes) && p::remove_directory(world_dir) && p::create_directory_link(away_dir.path(), world_dir));
    error.clear();
    const bool bound_out = rn::bind_material_assets(*env.renderer, env.project, error);
    std::printf("    linked-out refusal: bound %d, error: %s\n", bound_out ? 1 : 0, error.c_str());
    JAGE_CHECK(!bound_out && error.find("world world") != std::string::npos && (error.find("outside its root") != std::string::npos || error.find("goes through the link") != std::string::npos));
    JAGE_CHECK(p::remove_file(world_dir) || p::remove_directory(world_dir));
}

JAGE_TEST(streamedassets, an_unbound_world_asset_exists_and_an_unused_broken_terrain_graph_only_warns) {
    namespace p = jage::platform;
    namespace sg = jage::shadergraph;
    namespace st = jage::streaming;
    Env env;
    if (!jage::test::require_graphics_device(env.ok(), "streamed assets")) return;
    const std::string folder(env.project.folder());
    std::string error, surface;
    sg::Graph g = sg::new_graph("ground", sg::TargetMaterial::Lit);
    JAGE_CHECK(sg::add_node(g, "TerrainSurface", 0, 0, jage::core::json::Value(jage::core::json::Object{}), surface, error));
    JAGE_CHECK(sg::connect(g, surface, 0, g.fragment_blocks.front(), 0, error));
    JAGE_CHECK(sg::save_graph(p::join(folder, "assets/ground.shadergraph.json"), g, error));
    JAGE_CHECK(p::write_text(p::join(folder, "assets/streaming/material_0.material.json"), R"({"shader":"ShaderGraph","graph":"ground.shadergraph.json","properties":{}})"));
    const std::string_view scan[] = {"assets", "scan", "--project", folder};
    p::ProcessResult res;
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, scan, res));
    st::BuildResult built;
    JAGE_CHECK(st::build_world_index(env.project, "world", {}, built, error) && built.errors() == 0);
    const auto path = st::default_index_path(env.project, "world");
    JAGE_CHECK(p::create_directories(p::parent_path(path)) && p::write_file(path, built.bytes));
    JAGE_CHECK(rn::bind_material_assets(*env.renderer, env.project, error));
    jage::assets::Database db(folder);
    JAGE_CHECK(db.open());
    db.ensure_indexed();
    const auto rec = db.find_path("streaming/material_0.material.json");
    JAGE_CHECK(rec != nullptr && env.renderer->bound_material(rec->id.value) == 0xFFFFFFFFu);

    JAGE_CHECK(sg::connect(g, surface, 0, g.vertex_blocks.front(), 0, error));
    JAGE_CHECK(sg::save_graph(p::join(folder, "assets/unfinished.shadergraph.json"), g, error));
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, scan, res));
    void* previous = nullptr;
    const auto sink = jage::core::diagnostic_sink(&previous);
    unsigned warnings = 0;
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* u) {
        if (d.severity == jage::core::Severity::Warning && d.message.find("unfinished.shadergraph.json") != std::string::npos) ++*static_cast<unsigned*>(u);
    }, &warnings);
    error.clear();
    const bool bound = rn::bind_material_assets(*env.renderer, env.project, error);
    jage::core::set_diagnostic_sink(sink, previous);
    std::printf("    unused terrain graph: bound %d, warnings %u, %s\n", bound ? 1 : 0, warnings, error.c_str());
    JAGE_CHECK(bound && warnings == 1 && error.empty());
}

JAGE_TEST(streamedassets, the_proxy_bake_keeps_graph_sources_and_uses_lit_for_unknown_world_materials) {
    namespace p = jage::platform;
    namespace sg = jage::shadergraph;
    namespace j = jage::core::json;
    Env env;
    if (!jage::test::require_graphics_device(env.ok(), "streamed proxies")) return;
    const std::string folder(env.project.folder());
    std::string error;
    JAGE_CHECK(sg::save_graph(p::join(folder, "assets/ground.shadergraph.json"), sg::new_graph("ground", sg::TargetMaterial::Lit), error));
    JAGE_CHECK(p::write_text(p::join(folder, "assets/streaming/material_0.material.json"), R"({"shader":"ShaderGraph","graph":"ground.shadergraph.json","properties":{}})"));
    p::ProcessResult res;
    const std::string_view scan[] = {"assets", "scan", "--project", folder};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, scan, res));
    sc::Document cell;
    std::vector<sc::Issue> issues;
    const std::string dir = p::join(folder, "scenes/world/chunks/000_000");
    JAGE_CHECK(cell.load(dir, issues));
    std::size_t changed = 0;
    for (const auto id : cell.all()) if (cell.find(id)->components.contains("MeshRenderer") && changed < env.report.meshes.size()) {
        auto& mr = cell.find(id)->components["MeshRenderer"];
        mr.set("material", j::Value("1234567890abcdef"));
        mr.set("mesh", j::Value(jage::assets::AssetId{env.report.meshes[changed]}.str()));
        if (++changed == 2) break;
    }
    JAGE_CHECK(changed == 2);
    JAGE_CHECK(cell.save(dir, issues));
    const std::string_view bake[] = {"hlod", "bake", folder, "world"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, bake, res));
    JAGE_CHECK(res.stdout_text.find("left as sources") != std::string::npos && res.stdout_text.find(", 0 left as sources") == std::string::npos);
    const auto warning = res.stderr_text.find("1234567890abcdef");
    JAGE_CHECK(warning != std::string::npos && res.stderr_text.rfind("1234567890abcdef") == warning);
}

JAGE_TEST(streamedassets, a_new_cell_draws_its_graph_keyword_and_missing_material_without_runtime_builds) {
    namespace p = jage::platform;
    namespace r = jage::rhi;
    namespace st = jage::streaming;
    namespace sg = jage::shadergraph;
    namespace j = jage::core::json;
    Env env(true);
    if (!jage::test::require_graphics_device(env.ok(), "streamed graph")) return;
    const std::string folder(env.project.folder());
    std::string error, kw, select, red, green;
    sg::Graph g = sg::new_graph("cell", sg::TargetMaterial::Unlit);
    JAGE_CHECK(sg::add_keyword(g, "boolean", "Alert", "_CELL_ALERT", kw, error));
    g.keywords.back().scope = sg::KeywordScope::Global;
    JAGE_CHECK(sg::add_node(g, "Keyword", 0, 0, j::Value(j::Object{{"keyword", j::Value(kw)}}), select, error));
    JAGE_CHECK(sg::add_node(g, "Vector3", 0, 0, j::Value(j::Object{}), red, error));
    JAGE_CHECK(sg::set_input(g, red, 1, j::Value(j::Array{sg::float_value(1)}), error));
    JAGE_CHECK(sg::add_node(g, "Vector3", 0, 0, j::Value(j::Object{}), green, error));
    JAGE_CHECK(sg::set_input(g, green, 2, j::Value(j::Array{sg::float_value(1)}), error));
    JAGE_CHECK(sg::connect(g, red, 0, select, 1, error));
    JAGE_CHECK(sg::connect(g, green, 0, select, 2, error));
    JAGE_CHECK(sg::connect(g, select, 0, g.fragment_blocks.front(), 0, error));
    JAGE_CHECK(sg::save_graph(p::join(folder, "assets/cell.shadergraph.json"), g, error));
    JAGE_CHECK(sg::save_graph(p::join(folder, "assets/unused.shadergraph.json"), sg::new_graph("unused", sg::TargetMaterial::Lit), error));
    JAGE_CHECK(p::write_text(p::join(folder, "assets/cell.material.json"), R"({"shader":"ShaderGraph","graph":"cell.shadergraph.json","properties":{}})"));
    p::ProcessResult res;
    const std::string_view scan[] = {"assets", "scan", "--project", folder};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, scan, res));
    jage::assets::Database db(folder);
    JAGE_CHECK(db.open());
    db.ensure_indexed();
    const auto rec = db.find_path("cell.material.json");
    JAGE_CHECK(rec != nullptr && !env.report.meshes.empty());
    if (!rec || env.report.meshes.empty()) return;
    const std::string dir = p::join(folder, "scenes/world/chunks/001_000");
    sc::Document cell, world;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(world.load(p::join(folder, "scenes/world"), issues) && cell.load(dir, issues));
    const auto add = [&](double x, const std::string& id, double scale) {
        sc::Entity& e = cell.create("box" + id, sc::LocalId{});
        e.components["Transform"] = j::Value(j::Object{{"position", j::Value(j::Array{j::Value(x), j::Value(0.0), j::Value(4.0)})},
                                                        {"scale", j::Value(j::Array{j::Value(scale), j::Value(1.0), j::Value(1.0)})}});
        e.components["MeshRenderer"] = j::Value(j::Object{{"mesh", j::Value(jage::assets::AssetId{env.report.meshes.front()}.str())}, {"material", j::Value(id)}});
    };
    add(65, rec->id.str(), 1);
    add(68, "1234567890abcdef", -1);
    JAGE_CHECK(cell.save(dir, issues));
    st::BuildResult built;
    JAGE_CHECK(st::build_world_index(env.project, "world", {}, built, error) && built.errors() == 0);
    const std::string path = st::default_index_path(env.project, "world");
    JAGE_CHECK(p::create_directories(p::parent_path(path)) && p::write_file(path, built.bytes));
    st::ClientStats stats;
    std::vector<std::uint8_t> bytes;
    st::ClientPackage package;
    if (!st::bake_client_chunk(env.project, dir, world.grid(), 1, 0, bytes, stats, issues) || !st::decode_client_package(bytes, package, error)) {
        for (const auto& issue : issues) std::printf("    %s\n", issue.text().c_str());
        JAGE_CHECK(false);
        return;
    }
    rn::RenderSettings settings;
    settings.width = 320; settings.height = 180; settings.msaa = 1;
    settings.forward_targets = rn::ForwardTargets::Motion;
    std::vector<std::uint8_t> list;
    {
        rn::Renderer& census = *env.renderer;
        void* prev = nullptr;
        const auto sink = jage::core::diagnostic_sink(&prev);
        unsigned warnings = 0;
        jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* u) {
            if (d.severity == jage::core::Severity::Warning && d.subsystem == "renderer" &&
                d.message.find("1234567890abcdef") != std::string::npos && d.message.find("default") != std::string::npos) ++*static_cast<unsigned*>(u);
        }, &warnings);
        const bool bound = rn::bind_material_assets(census, env.project, error);
        jage::core::set_diagnostic_sink(sink, prev);
        JAGE_CHECK(bound && warnings == 1);
        JAGE_CHECK(census.bound_material(0x1234567890abcdefULL) == census.materials().default_material());
        r::record_pipelines(true);
        JAGE_CHECK(census.census(settings, mesh_census()) > 0);
        const auto dropped = census.census_unlisted_groups();
        for (const auto& group : dropped) {
            if (!group.starts_with("material/")) continue;
            const auto program = std::strtoul(group.c_str() + 9, nullptr, 10);
            JAGE_CHECK(program < rn::Renderer::kMaterialPrograms);
        }
        list = r::pipeline_list_with_features(r::merge_pipeline_lists(r::recorded_pipelines_without(dropped), r::described_pipelines_without(dropped)), census.census_listed_features());
        r::record_pipelines(false);
    }
    auto dev = jage::test::try_create_native_device("jage-cell-play", true);
    JAGE_CHECK(dev != nullptr);
    if (!dev) return;
    rn::Renderer renderer(*dev);
    JAGE_CHECK(renderer.init(error));
    JAGE_CHECK(r::replay_pipelines(*dev, list) > 0);
    take_forms(renderer, list);
    const auto flipped = rn::collect_project_flipped_materials(env.project, db);
    JAGE_CHECK(std::find(flipped.begin(), flipped.end(), "$default") != flipped.end());
    renderer.set_census_flipped_materials(flipped, true);
    rn::StreamedAssets assets(renderer, env.project);
    st::WorldIndex index;
    JAGE_CHECK(st::WorldIndex::parse(built.bytes, index, error));
    assets.set_world_materials(index);
    JAGE_CHECK(assets.start(error));
    jage::ecs::World play;
    const jage::ecs::TypeId types[] = {jage::ecs::type_id<sc::Transform>(), jage::ecs::type_id<rn::Camera>()};
    const auto cam = play.create(types);
    play.get<sc::Transform>(cam)->position = {62, 1, 10};
    play.get<rn::Camera>(cam)->msaa = settings.msaa;
    play.get<rn::Camera>(cam)->clear_flags = rn::CameraClearFlags::SolidColor;
    play.get<rn::Camera>(cam)->clear_color = {0, 0, 0, 1};
    std::vector<std::uint8_t> image;
    const auto frame = [&] {
        play.advance_tick();
        const auto start = p::monotonic_ns();
        JAGE_CHECK(renderer.render_to_image(play, settings, image, error));
        return static_cast<double>(p::monotonic_ns() - start) / 1e6;
    };
    (void)frame();
    double warm[5];
    for (double& ms : warm) ms = frame();
    std::sort(std::begin(warm), std::end(warm));
    renderer.set_threaded_pipelines(true, 0);
    renderer.set_global_keyword("_CELL_ALERT", 1);
    r::note_objects(true);
    (void)r::take_noted_objects();
    struct Missing { std::atomic<unsigned> warnings{0}, rows{0}; } missing;
    void* previous = nullptr;
    const auto sink = jage::core::diagnostic_sink(&previous);
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* u) {
        if (d.severity != jage::core::Severity::Warning || d.message.find("1234567890abcdef") == std::string::npos) return;
        auto& m = *static_cast<Missing*>(u);
        if (d.subsystem == "renderer" && d.message.find("default") != std::string::npos) ++m.warnings;
        if (d.subsystem == "assets" && d.message.find("MeshRenderer") != std::string::npos) ++m.rows;
    }, &missing);
    assets.want(1, package.assets);
    std::vector<std::uint64_t> steps;
    env.drain(assets, 1, {}, steps);
    jage::core::set_diagnostic_sink(sink, previous);
    JAGE_CHECK(missing.warnings.load() == 1 && missing.rows.load() == 1);
    JAGE_CHECK(renderer.bound_material(0x1234567890abcdefULL) == renderer.materials().default_material());
    std::vector<jage::ecs::Entity> rows;
    JAGE_CHECK(st::commit_client_package(play, package, rows, error));
    play.get<sc::Transform>(cam)->position.x = 66;
    const double entry = frame();
    double peak = entry;
    const auto red_pixels = [&] {
        std::size_t n = 0;
        for (std::size_t i = 0; i + 3 < image.size(); i += 4)
            if (image[i] > 80 && image[i] > image[i + 1] + 60 && image[i] > image[i + 2] + 60) ++n;
        return n;
    };
    for (const jage::test::HangDeadline deadline(120.0); deadline.open() && (renderer.threaded_jobs_unfinished() || red_pixels() < 10);) {
        p::sleep_ns(2'000'000);
        peak = std::max(peak, frame());
    }
    peak = std::max(peak, frame());
    bool fallback = false;
    for (const auto& e : renderer.extracted())
        if (e.material_key == 0x1234567890abcdefULL) fallback = e.material == renderer.materials().default_material();
    std::size_t shaders = 0, pipes = 0;
    for (const auto& o : r::take_noted_objects()) {
        if (o.kind == "shader") ++shaders;
        else if (o.kind == "pipeline" || o.kind == "compute pipeline") ++pipes;
        else continue;
        std::printf("    built %s %s (%s)\n", o.kind.c_str(), o.name.c_str(), o.cause.c_str());
    }
    r::note_objects(false);
    std::printf("    8x8 cell 001_000: steady %.3f ms, entry %.3f ms, peak %.3f ms, %zu red pixels, default %d, %zu shaders, %zu pipelines\n",
                warm[2], entry, peak, red_pixels(), fallback ? 1 : 0, shaders, pipes);
    JAGE_CHECK(red_pixels() >= 10 && fallback);
    JAGE_CHECK(shaders == 0 && pipes == 0);
}

// World index v5 drives project-data census and replay with 0 pipelines built in play, refuses unknown layout hashes,
// and resolves registered non-zero layout hashes regardless of MeshStore insertion order.
JAGE_TEST(streamedassets, the_world_index_v5_layout_hashes_drive_census_replay_and_refuse_unknown_hashes) {
    namespace p = jage::platform;
    namespace r = jage::rhi;
    namespace st = jage::streaming;
    Env env;
    if (!jage::test::require_graphics_device(env.ok(), "streamed v5 layout hash")) return;
    const std::string folder(env.project.folder());
    JAGE_CHECK(!env.report.meshes.empty());
    if (env.report.meshes.empty()) return;
    // Author a Toon material (distinct from default Lit materials) so layout-2 census pipelines are uniquely attributable to mat_id.
    const std::string toon_path = p::join(folder, "assets/materials/v5_toon.material.json");
    JAGE_CHECK(p::create_directories(p::parent_path(toon_path)));
    JAGE_CHECK(p::write_text(toon_path, "{\"format\":\"jage-material\",\"version\":1,\"shader\":\"Toon\",\"properties\":{\"_BaseColor\":[0.4,0.7,0.9,1.0]}}\n"));
    {
        p::ProcessResult scan_res;
        const std::string_view scan[] = {"assets", "scan", "--project", folder};
        JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, scan, scan_res));
    }
    jage::assets::Database db(folder);
    JAGE_CHECK(db.open());
    db.ensure_indexed();
    std::uint64_t mat_id = 0;
    for (const jage::assets::AssetRecord& rec : db.records())
        if (rec.path == "materials/v5_toon.material.json") mat_id = rec.id.value;
    JAGE_CHECK(mat_id != 0);
    if (mat_id == 0) return;
    const std::uint64_t mesh_id = env.report.meshes.front();
    char mhex[24], mathex[24];
    std::snprintf(mhex, sizeof mhex, "%016llx", static_cast<unsigned long long>(mesh_id));
    std::snprintf(mathex, sizeof mathex, "%016llx", static_cast<unsigned long long>(mat_id));
    {
        sc::Document chunk_doc;
        std::vector<sc::Issue> issues;
        const std::string cdir = p::join(folder, "scenes/world/chunks/000_000");
        JAGE_CHECK(chunk_doc.load(cdir, issues));
        sc::Entity& e = chunk_doc.create("streamed_box", sc::LocalId{});
        e.components["Transform"] = jage::core::json::Value(jage::core::json::Object{
            {"position", jage::core::json::Value(jage::core::json::Array{jage::core::json::Value(0.0), jage::core::json::Value(0.0), jage::core::json::Value(0.0)})}});
        e.components["MeshRenderer"] = jage::core::json::Value(jage::core::json::Object{
            {"mesh", jage::core::json::Value(std::string(mhex))},
            {"material", jage::core::json::Value(std::string(mathex))}});
        JAGE_CHECK(chunk_doc.save(cdir, issues));
    }
    st::BuildResult built;
    std::string error;
    JAGE_CHECK(st::build_world_index(env.project, "world", st::BuildOptions{}, built, error) && built.errors() == 0);
    st::WorldIndex widx;
    JAGE_CHECK(st::WorldIndex::parse(built.bytes, widx, error));
    bool saw_std_pair = false;
    for (const st::MaterialUse& u : widx.materials())
        if (u.material_id == mat_id && u.layout_hash == 0u) saw_std_pair = true;
    JAGE_CHECK(saw_std_pair);
    const std::string index_path = st::default_index_path(env.project, "world");
    JAGE_CHECK(p::create_directories(p::parent_path(index_path)) && p::write_file(index_path, built.bytes));

    rn::RenderSettings settings;
    settings.width = 160;
    settings.height = 90;
    settings.msaa = 1;
    std::vector<std::uint8_t> recorded;
    {
        r::record_pipelines(true);
        std::unique_ptr<r::Device> dev = jage::test::try_create_native_device("renderer-streamed-v5-census", true);
        JAGE_CHECK(dev != nullptr);
        if (!dev) { r::record_pipelines(false); return; }
        rn::Renderer renderer(*dev);
        JAGE_CHECK(renderer.init(error) && error.empty());
        JAGE_CHECK(rn::bind_material_assets(renderer, env.project, error));
        JAGE_CHECK(renderer.census(settings, mesh_census()) > 0);
        recorded = r::pipeline_list_with_features(r::recorded_pipelines(), renderer.census_listed_features());
        r::record_pipelines(false);
        JAGE_CHECK(!recorded.empty());
    }
    {
        std::unique_ptr<r::Device> dev = jage::test::try_create_native_device("renderer-streamed-v5-play", true);
        JAGE_CHECK(dev != nullptr);
        if (!dev) return;
        rn::Renderer renderer(*dev);
        JAGE_CHECK(renderer.init(error) && error.empty());
        const std::size_t replayed = r::replay_pipelines(*dev, recorded);
        JAGE_CHECK(replayed > 0);
        take_forms(renderer, recorded);
        rn::StreamedAssets sa(renderer, env.project);
        JAGE_CHECK(sa.start(error));
        const std::vector<std::uint64_t> want_ids{mesh_id, mat_id};
        sa.want(0, want_ids);
        std::vector<std::uint64_t> steps;
        env.drain(sa, 0, {}, steps);
        const std::uint32_t gpu_mesh_idx = renderer.bound_mesh(mesh_id);
        const rn::GpuMesh* gm = renderer.meshes().mesh(gpu_mesh_idx);
        JAGE_CHECK(gm != nullptr && gm->layout == 0);

        jage::ecs::World play_world;
        const jage::ecs::TypeId cam_types[] = {jage::ecs::type_id<sc::Transform>(), jage::ecs::type_id<rn::Camera>()};
        const jage::ecs::Entity cam = play_world.create(cam_types);
        play_world.get<sc::Transform>(cam)->position = {0, 1, 4};
        const jage::ecs::TypeId obj_types[] = {jage::ecs::type_id<sc::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
        const jage::ecs::Entity obj = play_world.create(obj_types);
        play_world.get<rn::MeshRenderer>(obj)->mesh.id = mesh_id;
        play_world.get<rn::MeshRenderer>(obj)->material.id = mat_id;
        play_world.advance_tick();
        std::vector<std::uint8_t> image;
        r::note_objects(true);
        (void)r::take_noted_objects();
        JAGE_CHECK(renderer.render_to_image(play_world, settings, image, error) && error.empty());
        std::vector<std::string> made;
        for (const r::NotedObject& o : r::take_noted_objects())
            if (o.kind.find("pipeline") != std::string::npos) made.push_back(o.kind + ": " + o.name);
        r::note_objects(false);
        std::printf("    [streamed-v5-layout] replayed %zu, built in play: %zu\n", replayed, made.size());
        for (const std::string& s : made) std::printf("      built: %s\n", s.c_str());
        JAGE_CHECK(made.empty());
    }

    // Patch section 7's entry for mat_id to a non-zero layout hash: unknown hash fails census loudly, and registering
    // the layout in any order resolves the hash and passes census.
    rn::GpuVertexLayout decoy;
    decoy.stride = 16;
    decoy.position = {r::VertexFormat::Float3, 0, true};
    decoy.color = {r::VertexFormat::UByte4Norm, 12, true};
    rn::GpuVertexLayout custom;
    custom.stride = 32;
    custom.position = {r::VertexFormat::Float3, 0, true};
    custom.normal = {r::VertexFormat::Float3, 12, true};
    custom.uv0 = {r::VertexFormat::Float2, 24, true};
    const std::uint64_t custom_hash = rn::gpu_vertex_layout_hash(custom);
    JAGE_CHECK(custom_hash != 0 && custom_hash != rn::gpu_vertex_layout_hash(decoy));

    std::vector<std::uint8_t> patched = built.bytes;
    std::uint32_t section_count = 0;
    std::memcpy(&section_count, patched.data() + 20, 4);
    bool patched_entry = false;
    for (std::uint32_t s = 0; s < section_count; ++s) {
        std::uint32_t se[4]{};
        std::memcpy(se, patched.data() + st::kHeaderBytes + s * st::kSectionEntryBytes, 16);
        if (se[0] != static_cast<std::uint32_t>(st::Section::Materials)) continue;
        for (std::uint32_t i = 0; i < se[1]; ++i) {
            const std::size_t off = se[2] + 8 + static_cast<std::size_t>(i) * sizeof(st::MaterialUse);
            st::MaterialUse mu{};
            std::memcpy(&mu, patched.data() + off, sizeof mu);
            if (mu.material_id == mat_id) {
                mu.layout_hash = custom_hash;
                std::memcpy(patched.data() + off, &mu, sizeof mu);
                patched_entry = true;
            }
        }
    }
    JAGE_CHECK(patched_entry);
    const jage::core::Sha256 footer = jage::core::sha256(std::span<const std::uint8_t>(patched.data(), patched.size() - 32));
    std::memcpy(patched.data() + patched.size() - 32, footer.bytes.data(), 32);
    JAGE_CHECK(p::write_file(index_path, patched));
    {
        std::unique_ptr<r::Device> dev = jage::test::try_create_native_device("renderer-streamed-v5-hash", true);
        JAGE_CHECK(dev != nullptr);
        if (!dev) return;
        rn::Renderer renderer(*dev);
        JAGE_CHECK(renderer.init(error) && error.empty());
        error.clear();
        JAGE_CHECK(!rn::bind_material_assets(renderer, env.project, error));
        JAGE_CHECK(error.find("unknown vertex layout hash") != std::string::npos);
        JAGE_CHECK(renderer.meshes().add_layout(decoy) == 1u);
        JAGE_CHECK(renderer.meshes().add_layout(custom) == 2u);
        JAGE_CHECK(renderer.meshes().resolve_layout_hash(custom_hash) == 2u);
        error.clear();
        JAGE_CHECK(rn::bind_material_assets(renderer, env.project, error) && error.empty());
        r::note_objects(true);
        (void)r::take_noted_objects();
        JAGE_CHECK(renderer.census(settings, mesh_census()) > 0);
        std::size_t layout1_pipes = 0, layout2_pipes = 0;
        for (const r::NotedObject& o : r::take_noted_objects()) {
            if (o.kind != "pipeline") continue;
            if (o.cause.find("layout 1") != std::string::npos) ++layout1_pipes;
            if (o.cause.find("layout 2") != std::string::npos) ++layout2_pipes;
        }
        r::note_objects(false);
        std::printf("    [streamed-v5-hash] census layout-1 pipelines: %zu, layout-2 pipelines: %zu\n", layout1_pipes, layout2_pipes);
        JAGE_CHECK(layout2_pipes > layout1_pipes);
    }
}

// With one job worker (JAGE_JOBS=1), a cold prefab bound asynchronously decodes inline on the reader thread and uploads to ready.
JAGE_TEST(streamedassets, a_cold_prefab_binds_asynchronously_with_one_job_worker) {
    Env env;
    if (!jage::test::require_graphics_device(env.ok(), "streamed assets")) return;
    JAGE_CHECK(!env.report.meshes.empty() && !env.report.materials.empty());
    if (env.report.meshes.empty() || env.report.materials.empty()) return;
    const std::uint64_t mesh = env.report.meshes.front(), material = env.report.materials.front();
    const sc::Document doc = prefab_of(mesh, material);
    jage::jobs::stop();
    jage::jobs::start(1);
    JAGE_CHECK(jage::jobs::started() && jage::jobs::worker_count() == 1);
    {
        rn::StreamedAssets sa(*env.renderer, env.project);
        std::string error;
        JAGE_CHECK(sa.start(error));
        JAGE_CHECK(sa.want_prefab_document(1, "cold_one_worker", doc));
        const std::int64_t t0 = jage::platform::monotonic_ns();
        while (sa.prefabs_pending() != 0 && jage::platform::monotonic_ns() - t0 < 5'000'000'000LL) {
            sa.upload();
            jage::platform::sleep_ns(200'000);
        }
        const rn::StreamedAssetCounters c = sa.counters();
        const bool mesh_bound = env.renderer->bound_mesh(mesh) != 0;
        const bool mat_bound = env.renderer->bound_material(material) != 0xFFFFFFFFu;
        std::printf("    one-worker cold prefab: pending=%zu prepared=%llu bound=%llu failed=%llu mesh=%d mat=%d\n",
                    sa.prefabs_pending(), static_cast<unsigned long long>(c.prepared), static_cast<unsigned long long>(c.bound),
                    static_cast<unsigned long long>(c.failed), mesh_bound ? 1 : 0, mat_bound ? 1 : 0);
        JAGE_CHECK(sa.prefabs_pending() == 0 && c.prepared >= 1 && c.bound >= 1 && c.failed == 0 && mesh_bound && mat_bound);
    }
    jage::jobs::stop();
    jage::jobs::start();
}

// Under one job worker (--jobs 1), upload() on a foreign render thread never steals or runs worker 0's queued jobs.
JAGE_TEST(streamedassets, the_render_thread_never_runs_a_job_during_upload_with_one_worker) {
    Env env;
    if (!jage::test::require_graphics_device(env.ok(), "streamed assets")) return;
    jage::jobs::stop();
    jage::jobs::start(1);
    JAGE_CHECK(jage::jobs::started() && jage::jobs::worker_count() == 1);
    {
        rn::StreamedAssets sa(*env.renderer, env.project);
        std::string error;
        JAGE_CHECK(sa.start(error));
        jage::jobs::Counter sim_done;
        std::atomic<unsigned> sim_worker{99u};
        jage::jobs::run(jage::jobs::JobDesc{"sim.system", "test", [&] {
            sim_worker.store(jage::jobs::current_worker(), std::memory_order_release);
        }, &sim_done});
        ProxyFiles f = proxy_files(3);
        sa.want_proxies(3, "chunk:003", std::move(f.bytes), f.index, f.cells);
        std::atomic<bool> render_ran_outside{false};
        std::thread render_thread([&] {
            render_ran_outside.store(jage::jobs::current_worker() == ~0u, std::memory_order_release);
            sa.upload();
        });
        render_thread.join();
        std::printf("    render-thread upload under --jobs 1: outside=%d sim_done=%d sim_worker=%u\n",
                    render_ran_outside.load(std::memory_order_acquire) ? 1 : 0, sim_done.done() ? 1 : 0, sim_worker.load(std::memory_order_acquire));
        JAGE_CHECK(render_ran_outside.load(std::memory_order_acquire) && !sim_done.done() && sim_worker.load(std::memory_order_acquire) == 99u);
        jage::jobs::wait(sim_done);
        JAGE_CHECK(sim_done.done() && sim_worker.load(std::memory_order_acquire) == 0u);
        while (!sa.proxies_ready(3)) {
            while (jage::jobs::help_once()) {}
            sa.upload();
        }
        JAGE_CHECK(sa.proxies_ready(3));
    }
    jage::jobs::stop();
    jage::jobs::start();
}

// A set in the queue counts as not made until its loader is through: an upload step beside want_proxies never takes an unprepared one.
JAGE_TEST(streamedassets, want_proxies_never_exposes_an_unprepared_set_to_concurrent_upload) {
    Env env;
    if (!jage::test::require_graphics_device(env.ok(), "streamed assets")) return;
    rn::StreamedAssets sa(*env.renderer, env.project);
    std::string error;
    JAGE_CHECK(sa.start(error));
    constexpr std::uint32_t kSets = 256;
    std::vector<ProxyFiles> batch;
    batch.reserve(kSets);
    for (std::uint32_t i = 0; i < kSets; ++i) batch.push_back(proxy_files(3));
    struct WarnLog {
        std::mutex lock;
        std::uint32_t count = 0;
        std::string first;
    } log;
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* u) {
        if (d.subsystem != "renderer" || d.severity != jage::core::Severity::Warning) return;
        if (d.message.find("far-field set") == std::string_view::npos) return;
        WarnLog& w = *static_cast<WarnLog*>(u);
        const std::lock_guard guard(w.lock);
        if (w.count == 0) w.first = std::string(d.message);
        ++w.count;
    }, &log);
    std::atomic<bool> producer_done{false};
    std::thread producer([&] {
        for (std::uint32_t i = 0; i < kSets; ++i) {
            sa.want_proxies(1000u + i, "chunk:" + std::to_string(i), std::move(batch[i].bytes), batch[i].index, std::move(batch[i].cells));
        }
        producer_done.store(true, std::memory_order_release);
    });
    const std::int64_t t0 = jage::platform::monotonic_ns();
    while (!producer_done.load(std::memory_order_acquire) && jage::platform::monotonic_ns() - t0 < 15'000'000'000LL) {
        sa.upload();
    }
    producer.join();
    while (jage::platform::monotonic_ns() - t0 < 15'000'000'000LL) {
        sa.upload();
        const rn::StreamedAssetCounters c = sa.counters();
        if (c.proxy_sets_bound + c.proxy_sets_failed >= kSets && c.proxy_in_flight == 0) break;
        jage::platform::sleep_ns(200'000);
    }
    jage::test::install_sink();
    const rn::StreamedAssetCounters c = sa.counters();
    std::printf("    concurrent want_proxies/upload: bound=%llu failed=%llu in_flight=%u warnings=%u first='%s'\n",
                static_cast<unsigned long long>(c.proxy_sets_bound), static_cast<unsigned long long>(c.proxy_sets_failed),
                c.proxy_in_flight, log.count, log.first.c_str());
    JAGE_CHECK(c.proxy_sets_bound == kSets && c.proxy_sets_failed == 0 && c.proxy_in_flight == 0 && log.count == 0);
    for (std::uint32_t i = 0; i < kSets; ++i) sa.drop_proxies(1000u + i);
    sa.upload();
    const rn::StreamedAssetCounters after = sa.counters();
    JAGE_CHECK(env.renderer->streamed_hlod().sets == 0 && after.proxy_gpu_bytes == 0 && after.proxy_cpu_bytes == 0);
}

// StreamedAssets resolves a material requested by its manifest alias id and binds a sprite sub-asset texture named by id.
JAGE_TEST(streamedassets, streamed_material_resolves_sprite_subasset_and_material_alias_by_id) {
    std::unique_ptr<jage::rhi::Device> device = jage::test::try_create_native_device("streamed-id-alias", true);
    if (!jage::test::require_graphics_device(device, "streamed assets")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    const jage::test::TempDir dir("streamed-id-alias", false);
    std::string error;
    sc::Project project;
    JAGE_CHECK(sc::Project::create(dir.path(), "streamed-id-alias", error) && project.open(dir.path(), error));
    const std::string assets_dir = jage::platform::join(dir.path(), "assets");
    JAGE_CHECK(jage::platform::create_directories(jage::platform::join(assets_dir, "textures")) &&
               jage::platform::create_directories(jage::platform::join(assets_dir, "materials")));
    jage::assets::Image img;
    img.width = img.height = 64;
    img.pixels.assign(64 * 64 * 4, 210);
    JAGE_CHECK(jage::platform::write_file(jage::platform::join(assets_dir, "textures/sheet.png"), jage::assets::encode_png(img)));

    jage::assets::AssetId sprite_sub_id{};
    const jage::assets::AssetId mat_alias_id{0x4444555566667777ULL};
    {
        jage::assets::Database db(dir.path());
        JAGE_CHECK(db.open());
        db.scan();
        const auto rec_sheet = db.find_path("textures/sheet.png");
        JAGE_CHECK(rec_sheet != nullptr);
        if (!rec_sheet) return;
        jage::core::json::Value settings;
        jage::core::json::ParseError pe;
        JAGE_CHECK(jage::core::json::parse("{\"sprite_mode\": \"multiple\", \"sprites\": [{\"name\": \"tile\", \"rect\": [0, 0, 32, 32]}]}", settings, pe));
        JAGE_CHECK(db.set_entry_settings(rec_sheet->id, std::move(settings)) && db.save_manifest());
        db.scan();
        const auto rec_sheet2 = db.find_path("textures/sheet.png");
        JAGE_CHECK(rec_sheet2 != nullptr);
        if (!rec_sheet2) return;
        for (const jage::assets::SubAsset& sa : rec_sheet2->subassets) if (sa.name == "sprite:tile") sprite_sub_id = sa.id;
        JAGE_CHECK(sprite_sub_id.valid());
        if (!sprite_sub_id.valid()) return;

        rn::MaterialAsset mat;
        mat.shader = "Lit";
        mat.textures["_BaseMap"] = sprite_sub_id.str();
        JAGE_CHECK(jage::platform::write_text(jage::platform::join(assets_dir, "materials/m.material.json"), jage::core::json::write(mat.to_json())));
        db.scan();
        const auto rec_mat = db.find_path("materials/m.material.json");
        JAGE_CHECK(rec_mat != nullptr);
        if (!rec_mat) return;
        JAGE_CHECK(db.set_entry_import(rec_mat->id, jage::core::json::Value(), {jage::assets::SubAssetAlias{"old_m", mat_alias_id, ""}}) && db.save() && db.save_manifest());
    }

    rn::Renderer renderer(*device);
    JAGE_CHECK(renderer.init(error));
    rn::StreamedAssets sa(renderer, project);
    JAGE_CHECK(sa.start(error));
    const std::uint64_t ids[] = {mat_alias_id.value};
    sa.want(1, ids);
    const std::int64_t t0 = jage::platform::monotonic_ns();
    while (!sa.ready(1) && jage::platform::monotonic_ns() - t0 < 10'000'000'000LL) {
        sa.upload();
        jage::platform::sleep_ns(1'000'000);
    }
    const rn::StreamedAssetCounters c = sa.counters();
    JAGE_CHECK(sa.ready(1) && c.failed == 0 && c.materials == 1);
    JAGE_CHECK(renderer.material_asset(mat_alias_id.value) != nullptr);
    JAGE_CHECK(renderer.textures().find(sprite_sub_id.str()) != 0);
}

JAGE_TEST(streamedassets, the_last_complete_level_covers_only_distant_members) {
    using D = rn::LoadDetail;
    rn::LoadGroup group;
    group.count = 2;
    group.diameter = 1;
    group.levels[0] = {{1, 3, "crown"}};
    group.levels[1] = {{2, 3, "crown"}, {4, 3, "stem"}};
    const std::uint64_t ids[] = {1, 2, 3, 4, 5};
    std::set<std::uint64_t> bound{2, 3, 4};
    const auto done = [&](auto id) { return bound.contains(id); };
    const auto covers = [](auto id, auto fine) { return fine == 1 && (id == 2 || id == 4); };
    rn::LoadSet set;
    set.include(group, {0, 0, 0, 60, 8, true});
    JAGE_CHECK(!set.ready(ids, D::Coarse, done, covers));
    bound.insert(5);
    JAGE_CHECK(set.ready(ids, D::Coarse, done, covers));
    JAGE_CHECK(!set.ready(ids, D::Whole, done, covers));
    bound.erase(4);
    JAGE_CHECK(!set.ready(ids, D::Coarse, done, covers));
    bound.insert(4);
    bound.insert(1);
    JAGE_CHECK(set.ready(ids, D::Whole, done, covers));
    bound.erase(1);
    JAGE_CHECK(!set.ready(ids, D::Whole, done, covers));
    JAGE_CHECK(set.ready(ids, D::Coarse, done, covers));
    auto near_set = set;
    near_set.include(group, {0, 0, 0, 60, 4, true});
    JAGE_CHECK(!near_set.ready(ids, D::Coarse, done, covers));
    group.levels[0].front().mesh = 6;
    group.diameter = 2;
    near_set.include(group, {0, 0, 0, 60, 4, true});
    std::vector<std::uint64_t> order{5, 1, 6};
    near_set.order(order);
    JAGE_CHECK(order.front() == 6 && order.back() == 5);
    group.levels.erase(1);
    JAGE_CHECK(!group.complete());
}

JAGE_TEST(streamedassets, the_screen_eye_and_mesh_bounds_set_the_first_view) {
    namespace j = jage::core::json;
    namespace a = jage::assets;
    sc::Document doc;
    const auto camera = [&](double x, int priority, bool target) {
        auto& row = doc.create("eye", {});
        row.components["Camera"] = j::Object{{"priority", priority}, {"target_texture", a::AssetId{target ? 42u : 0u}.str()}};
        row.components["Transform"] = j::Object{{"position", j::Array{x, 0, 0}}};
    };
    camera(2, 8, false);
    camera(900, 0, false);
    camera(800, 20, true);
    auto& wall = doc.create("wall", {});
    wall.components["Transform"] = j::Object{{"position", j::Array{2, 0, -20}}};
    wall.components["MeshRenderer"] = j::Object{{"mesh", a::AssetId{7}.str()}, {"material", a::AssetId{8}.str()}};
    const auto groups = rn::load_groups(doc);
    JAGE_CHECK(groups.view.known && groups.view.x == 2);
    JAGE_CHECK(groups.plan().needs_fine(7) && groups.plan().needs_fine(8));
    a::ModelHead heads;
    auto& part = heads[7].parts.emplace_back(a::full_level(rn::make_cube(30)));
    JAGE_CHECK(groups.plan(&heads).needs_fine(7) && groups.plan(&heads).needs_fine(8));
    part = a::full_level(rn::make_cube(1));
    JAGE_CHECK(!groups.plan(&heads).needs_fine(7) && !groups.plan(&heads).needs_fine(8));
}

JAGE_TEST(streamedassets, a_larger_or_empty_far_level_does_not_change_the_mesh_box) {
    namespace a = jage::assets;
    auto first = rn::make_cube(1);
    first.bounds_min = {4, 5, 6};
    first.bounds_max = {5, 6, 7};
    for (auto& v : first.positions) { v.x += 4.5f; v.y += 5.5f; v.z += 6.5f; }
    for (bool empty : {false, true}) {
        auto part = a::full_level(first);
        part.lods.emplace_back().mesh = empty ? a::MeshPrimitive{} : rn::make_cube(50);
        auto blank = a::full_level({});
        const a::MeshBlob parts[]{part, blank};
        rn::MeshBounds whole;
        whole.include(first, false);
        whole.include({}, false);
        jage::schema::Vec3 lo{}, hi{};
        JAGE_CHECK(rn::head_bounds(parts, lo, hi));
        JAGE_CHECK(lo.x == whole.lo.x && lo.y == whole.lo.y && lo.z == whole.lo.z);
        JAGE_CHECK(hi.x == whole.hi.x && hi.y == whole.hi.y && hi.z == whole.hi.z);
        if (!empty) {
            a::ModelHead heads, restored;
            heads[5].parts.push_back(part);
            JAGE_CHECK(a::read_head(a::write_head(heads), restored));
            JAGE_CHECK(rn::head_bounds(restored[5].parts, lo, hi) && lo.x == whole.lo.x && hi.z == whole.hi.z);
        }
    }
}

JAGE_TEST(streamedassets, a_loader_refusal_names_the_mesh_key) {
    Env env;
    if (!jage::test::require_graphics_device(env.ok(), "mesh refusal")) return;
    auto* uploads = env.renderer->loader_threads().uploads();
    if (!uploads) return;
    rn::LoadUploads::Batch batch(*uploads);
    std::atomic<unsigned> named{0};
    void* user = nullptr;
    const auto previous = jage::core::diagnostic_sink(&user);
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* context) {
        if (d.message.find("mesh section#2 refused levels: vertex outside the chain bounds in models/pair.glb (mesh:Flat)") != std::string_view::npos)
            ++*static_cast<std::atomic<unsigned>*>(context);
    }, &named);
    auto& store = env.renderer->meshes();
    auto blob = jage::assets::full_level(rn::make_cube(2));
    blob.lods.push_back({rn::make_cube(1), 0, 0.3f});
    auto data = rn::MeshStore::prepare(blob, 0, "models/pair.glb (mesh:Flat)");
    const std::span<const rn::MeshStore::PreparedLod> levels(data);
    data[1].vertices.front().px = 4;
    const auto bad = rn::HeadReads::load_mesh(store, "section#2", batch, levels.last(1), rn::LoadUploads::Wait::Yes);
    const auto refused = store.add_prepared("section#2", levels.last(1));
    auto whole = blob;
    whole.lods.resize(1);
    const auto first = store.add_prepared("section#2", rn::MeshStore::prepare(whole));
    const bool added = store.add_levels(first, levels.last(1));
    jage::core::set_diagnostic_sink(previous, user);
    JAGE_CHECK(!bad.valid() && refused == 0 && named.load() == 3);
    JAGE_CHECK(first && !added && store.mesh(first)->lods.size() == 1 && store.mesh(first)->level_number(0) == 0);
}

JAGE_TEST(streamedassets, fixed_frames_wait_for_whole) {
    JAGE_CHECK(rn::load_detail(true, true, false, false) == rn::LoadDetail::Whole);
}

JAGE_TEST(streamedassets, captures_wait_for_whole) {
    JAGE_CHECK(rn::load_detail(true, false, true, false) == rn::LoadDetail::Whole);
}

JAGE_TEST(streamedassets, recordings_wait_for_whole) {
    JAGE_CHECK(rn::load_detail(true, false, false, true) == rn::LoadDetail::Whole);
    JAGE_CHECK(rn::load_detail(true, false, false, false) == rn::LoadDetail::Coarse);
    JAGE_CHECK(rn::load_detail(false, false, false, false) == rn::LoadDetail::Whole);
}

JAGE_TEST(streamedassets, the_first_frame_after_the_cover_has_every_tree_and_railing) {
    namespace a = jage::assets;
    namespace p = jage::platform;
    namespace j = jage::core::json;
    Env env;
    if (!jage::test::require_graphics_device(env.ok(), "streamed assets")) return;
    const auto& folder = env.folder_dir.path();
    const auto make = [&](const std::string& name, a::MeshPrimitive prim) {
        a::Model model;
        prim.name = name;
        model.meshes.push_back({name, {std::move(prim)}});
        a::NodeData node;
        node.name = name;
        node.mesh = 0;
        model.nodes.push_back(node);
        model.roots.push_back(0);
        JAGE_CHECK(p::write_file(folder + "/assets/" + name + ".glb", a::save_glb(model)));
    };
    make("Crown", rn::make_sphere(0.5f, 32, 24));
    make("Distant", rn::make_sphere(0.5f, 16, 10));
    make("Railing", rn::make_cube(1));
    JAGE_CHECK(p::write_text(folder + "/assets/green.material.json",
        R"({"format":"jage-material","version":2,"name":"green","shader":"Lit","properties":{"_BaseColor":[0.08,0.42,0.11,1]}})"));
    JAGE_CHECK(p::write_text(folder + "/assets/wood.material.json",
        R"({"format":"jage-material","version":2,"name":"wood","shader":"Lit","properties":{"_BaseColor":[0.52,0.24,0.1,1]}})"));
    p::ProcessResult res;
    const std::string_view scan[] = {"assets", "scan", "--project", folder};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, scan, res));
    a::Database db(folder);
    JAGE_CHECK(db.open());
    const auto mesh = [&](const std::string& name) {
        if (const auto rec = db.find_path(name + ".glb"))
            for (const auto& sub : rec->subassets) if (sub.name == "mesh:" + name) return sub.id;
        return a::AssetId{};
    };
    const auto fine = mesh("Crown"), far = mesh("Distant"), rail = mesh("Railing");
    const auto green = db.find_path("green.material.json"), wood = db.find_path("wood.material.json");
    JAGE_CHECK(fine.value && far.value && rail.value && green && wood);
    if (!fine.value || !far.value || !rail.value || !green || !wood) return;
    sc::Document doc;
    const auto bar = [&](double x, double y, double z, double w, double h) {
        auto& e = doc.create("Railing", sc::LocalId{});
        e.components["Transform"] = j::Object{{"position", j::Array{x, y, z}}, {"scale", j::Array{w, h, 0.14}}};
        e.components["MeshRenderer"] = j::Object{{"mesh", rail.str()}, {"material", wood->id.str()}};
    };
    for (int i = -4; i <= 4; ++i) {
        const double x = i * 2.2, z = -17.0 - (i * i % 3);
        auto& root = doc.create("Tree", sc::LocalId{});
        root.components["Transform"] = j::Object{{"position", j::Array{x, 2, z}}};
        root.components["LodGroup"] = j::Object{{"size", 2}, {"levels", j::Array{
            j::Object{{"screen_height", 0.02}}, j::Object{{"screen_height", 0}}}}};
        const auto id = root.id;
        for (int level = 0; level < 2; ++level) {
            auto& e = doc.create("Crown", id);
            e.components["Transform"] = j::Object{{"scale", j::Array{1.8, 2, 1.8}}};
            e.components["MeshRenderer"] = j::Object{{"mesh", (level ? far : fine).str()}, {"material", green->id.str()}};
            e.components["LodMember"] = j::Object{{"group", id.str()}, {"level", level}};
        }
        bar(x, 0.6, z, 0.22, 1.2);
        bar(i * 0.95, 0.55, -6, 0.09, 1.1);
    }
    bar(0, 1.03, -6, 7.8, 0.09);
    auto groups = std::make_shared<rn::LoadGroups>(rn::load_groups(doc));
    groups->view = {0, 1.65, 0, 60, 0, true};
    auto& renderer = *env.renderer;
    renderer.set_coarse_loading(true);
    rn::StreamedAssets stream(renderer, env.project);
    std::string error;
    JAGE_CHECK(stream.start(error));
    const std::uint64_t ids[] = {fine.value, far.value, rail.value, green->id.value, wood->id.value};
    rn::StreamedAssets::hold_prefab_commits(true);
    stream.want(7, ids, groups);
    stream.bind_ahead(55, std::span(ids).first(1));
    const auto coarse = stream.wait(7, rn::LoadDetail::Coarse);
    const auto whole = stream.wait(7, rn::LoadDetail::Whole);
    const auto pump = [&](const rn::LoadWaiter& waiter) {
        for (const jage::test::HangDeadline limit; limit.open();) {
            { jage::core::FrameThread frame("loading"); if (waiter.is_ready()) return true; }
            stream.upload();
            p::sleep_ns(200'000);
        }
        return false;
    };
    const auto before = jage::core::frame_load_waits().count;
    const bool shown = pump(coarse);
    rn::StreamedAssets::hold_prefab_commits(false);
    JAGE_CHECK(shown && stream.ready(7) && !whole.is_ready());
    jage::schema::Vec3 lo{}, hi{};
    JAGE_CHECK(stream.hurry_mesh_bounds(far.value, lo, hi) && lo.y <= -0.49f && hi.y >= 0.49f);
    JAGE_CHECK(renderer.bound_mesh(rail.value) && renderer.bound_mesh(far.value) && !renderer.bound_mesh(fine.value));
    JAGE_CHECK(jage::core::frame_load_waits().count == before);
    if (!shown) return;
    jage::ecs::World world;
    (void)sc::instantiate(doc, world);
    const auto eye = world.create<sc::Transform, rn::Camera>();
    world.get<sc::Transform>(eye)->position = {0, 1.65f, 0};
    world.get<rn::Camera>(eye)->fov = 60;
    world.get<rn::Camera>(eye)->clear_flags = rn::CameraClearFlags::SolidColor;
    world.get<rn::Camera>(eye)->clear_color = {0.37f, 0.58f, 0.8f, 1};
    const auto sun = world.create<sc::Transform, rn::Light>();
    world.get<sc::Transform>(sun)->rotation = rn::quat_from_euler_degrees(-35, 30, 0);
    world.get<rn::Light>(sun)->kind = rn::LightKind::Directional;
    rn::set_reference_intensity(*world.get<rn::Light>(sun), 2.5f);
    auto settings = rn::test_scene_settings();
    settings.width = 960;
    settings.height = 540;
    const auto picture = [&](const char* name) {
        world.advance_tick();
        a::Image img;
        img.width = settings.width;
        img.height = settings.height;
        JAGE_CHECK(renderer.render_to_image(world, settings, img.pixels, error));
        JAGE_CHECK(renderer.stats().visible >= 28);
        std::string dir;
        if (p::get_env("JAGE_LOAD_PICTURES", dir) && !dir.empty())
            JAGE_CHECK(p::write_file(p::join(dir, name), a::encode_png(img)));
        return renderer.stats().triangles;
    };
    const auto initial = picture("coarse.png");
    JAGE_CHECK(pump(whole));
    JAGE_CHECK(renderer.bound_mesh(fine.value) && stream.counters().failed == 0);
    JAGE_CHECK(picture("whole.png") > initial);
    stream.drop_ahead(55);
    stream.release(7);
}

JAGE_TEST(streamedassets, a_texture_head_refines_and_can_lose_its_fine_levels_on_the_same_handle) {
    namespace a = jage::assets;
    Env env;
    if (!jage::test::require_graphics_device(env.ok(), "streamed assets")) return;
    auto& store = env.renderer->textures();
    a::TextureBlob chain;
    chain.width = chain.height = 64;
    for (std::uint32_t size = 64; size; size /= 2)
        chain.mips.push_back({size, size, std::vector<std::uint8_t>(size * size * 4, std::uint8_t{48})});
    a::TextureHead head;
    rn::HeadReads::local_texture(head, chain);
    const std::string key = "start/colour";
    const auto index = store.add_derived(key, chain);
    store.attach_head(key, std::move(head));
    JAGE_CHECK(index && !store.head_whole(key) && store.mip_count(key) == 3);
    const auto settle = [&](std::uint32_t pixels, std::uint64_t budget) {
        const rn::TextureStore::MipDemand demand[] = {{index, pixels, 255}};
        for (const jage::test::HangDeadline limit; limit.open();) {
            store.stream_mips(demand, budget, 0);
            store.wait_mip_limit();
            env.renderer->submit_texture_uploads();
            store.wait_mip_limit();
            if (!store.streaming_stats().pending) break;
            jage::platform::sleep_ns(200'000);
        }
        JAGE_CHECK(store.find(key) == index && !store.streaming_stats().pending);
    };
    settle(64, 65536);
    JAGE_CHECK(store.mip_limit_stats().spilled_bytes == (64 * 64 + 32 * 32 + 16 * 16 + 8 * 8) * 4);
    JAGE_CHECK(store.head_whole(key) && store.mip_count(key) == 7);
    settle(0, 84);
    JAGE_CHECK(store.head_whole(key) && store.mip_count(key) == 3);
    settle(64, 65536);
    JAGE_CHECK(store.head_whole(key));
}

JAGE_TEST(streamedassets, a_chunk_without_groups_needs_more_than_a_texture_tail_at_the_camera) {
    namespace a = jage::assets;
    namespace p = jage::platform;
    jage::test::TempDir source{"close-texture"};
    const std::string path = p::join(source.path(), "map.png");
    a::Image image;
    image.width = image.height = 64;
    image.format = a::PixelFormat::RGBA8;
    image.pixels.assign(64 * 64 * 4, 201);
    JAGE_CHECK(p::write_file(path, a::encode_png(image)));
    Env env(false, path);
    if (!jage::test::require_graphics_device(env.ok(), "streamed assets")) return;
    a::Database db(env.project.folder());
    JAGE_CHECK(db.open());
    const auto material = db.find_path("streaming/material_0.material.json");
    JAGE_CHECK(material && !env.report.meshes.empty());
    if (!material || env.report.meshes.empty()) return;
    const auto ids = sc::document_asset_ids(prefab_of(env.report.meshes.front(), material->id.value));
    auto groups = std::make_shared<rn::LoadGroups>();
    groups->view = {0, 0, 1, 60, 0, true};
    auto& renderer = *env.renderer;
    auto& store = renderer.textures();
    renderer.set_coarse_loading(true);
    rn::StreamedAssets stream(renderer, env.project);
    stream.set_texture_profile("raw");
    std::string error;
    JAGE_CHECK(stream.start(error));
    // Give the camera the fine reads, then hold its next step until the tail has been checked.
    store.stream_mips({}, 65536, 0);
    stream.want(7, ids, groups);
    for (const jage::test::HangDeadline limit; limit.open() && stream.counters().bound < ids.size();) {
        stream.upload();
        p::sleep_ns(200'000);
    }
    const std::string key = "streaming/texture_0.png";
    JAGE_CHECK(stream.counters().bound == ids.size() && store.mip_count(key) == 3);
    JAGE_CHECK(store.head_pending(key) && !stream.ready(7, rn::LoadDetail::Coarse));
    JAGE_CHECK(!stream.ready(7, rn::LoadDetail::Whole));
    for (const jage::test::HangDeadline limit; limit.open() && !stream.ready(7, rn::LoadDetail::Whole);) {
        store.stream_mips({}, 65536, 0);
        store.wait_mip_limit();
        renderer.submit_texture_uploads();
        store.wait_mip_limit();
        stream.upload();
        p::sleep_ns(200'000);
    }
    JAGE_CHECK(store.mip_count(key) == 7 && stream.ready(7) && stream.ready(7, rn::LoadDetail::Whole));
    const auto whole = stream.wait(7, rn::LoadDetail::Whole);
    for (const jage::test::HangDeadline limit; limit.open() && store.mip_count(key) > 3;) {
        store.stream_mips({}, 84, 0);
        renderer.submit_texture_uploads();
        store.wait_mip_limit();
        stream.upload();
    }
    JAGE_CHECK(store.mip_count(key) == 3 && whole.is_ready());
    const rn::TextureStore::MipDemand more[] = {{store.find(key), 64}};
    store.stream_mips(more, 65536, 0);
    stream.upload();
    JAGE_CHECK(!whole.is_ready());
    for (const jage::test::HangDeadline limit; limit.open() && !whole.is_ready();) {
        store.stream_mips(more, 65536, 0);
        renderer.submit_texture_uploads();
        store.wait_mip_limit();
        stream.upload();
    }
    JAGE_CHECK(whole.is_ready() && store.mip_count(key) == 7);
}

JAGE_TEST(streamedassets, a_changed_model_ends_the_reverse_level_job_with_one_error_naming_the_mesh) {
    Env env;
    if (!jage::test::require_graphics_device(env.ok(), "streamed assets")) return;
    JAGE_CHECK(!env.report.meshes.empty());
    if (env.report.meshes.empty()) return;
    const auto mesh = env.report.meshes.front();
    auto& renderer = *env.renderer;
    rn::StreamedAssets stream(renderer, env.project);
    std::string error;
    JAGE_CHECK(stream.start(error));
    stream.want(1, {&mesh, 1});
    std::vector<std::uint64_t> steps;
    env.drain(stream, 1, {}, steps);
    const auto index = renderer.bound_mesh(mesh);
    JAGE_CHECK(index != 0);
    renderer.set_levels_beside(true);
    struct Capture {
        std::string id;
        std::atomic<int> errors{0};
        static void sink(const jage::core::Diagnostic& d, void* user) {
            auto& capture = *static_cast<Capture*>(user);
            if (d.severity == jage::core::Severity::Error && d.message.find("fine levels") != std::string_view::npos &&
                d.message.find(capture.id) != std::string_view::npos) ++capture.errors;
        }
    } capture{jage::assets::AssetId{mesh}.str()};
    void* user = nullptr;
    const auto previous = jage::core::diagnostic_sink(&user);
    jage::core::set_diagnostic_sink(&Capture::sink, &capture);
    renderer.want_levels({mesh, {}, {index}, 0, {}, true});
    drain_levels(renderer, stream);
    stream.upload();
    jage::core::set_diagnostic_sink(previous, user);
    JAGE_CHECK(capture.errors == 1 && renderer.bound_mesh(mesh) == index);
}

namespace {
class SlotTextures final : public jage::rhi::testing::ForwardingDevice {
    jage::rhi::Capabilities slot_caps_;
    const std::thread::id owner_ = std::this_thread::get_id();
public:
    explicit SlotTextures(std::unique_ptr<jage::rhi::Device> inner)
        : ForwardingDevice(std::move(inner), "slot-textures"), slot_caps_(ForwardingDevice::capabilities()) {
        slot_caps_.binding = jage::rhi::BindingModel::TextureSlots;
    }
    const jage::rhi::Capabilities& capabilities() const noexcept override { return slot_caps_; }
    jage::rhi::TextureHandle create_texture(const jage::rhi::TextureDesc& d, std::span<const std::uint8_t> data) override {
        if (std::this_thread::get_id() != owner_) wrong_thread.store(true);
        if (no_memory) { ++refusals; return {}; }
        return ForwardingDevice::create_texture(d, data);
    }
    bool rebind_bindless(std::uint32_t index, jage::rhi::TextureHandle to) override {
        if (index == refused && refused) { ++refusals; return false; }
        return ForwardingDevice::rebind_bindless(index, to);
    }
    std::uint32_t refused = 0, refusals = 0;
    bool no_memory = false;
    std::atomic<bool> wrong_thread{false};
};

void sixty_textures(bool slots) {
    namespace a = jage::assets;
    namespace p = jage::platform;
    auto device = jage::test::try_create_native_device("fine-textures", true);
    if (!jage::test::require_graphics_device(device, "fine textures")) return;
    if (slots) device = std::make_unique<SlotTextures>(std::move(device));
    rn::TextureStore store(*device);
    rn::LoaderThreads loaders(*device);
    JAGE_CHECK((loaders.uploads() == nullptr) == slots);
    a::TextureBlob image;
    image.format = jage::rhi::Format::RGBA8Unorm;
    image.width = image.height = 64;
    for (std::uint32_t n = 64; n; n /= 2)
        image.mips.push_back({n, n, std::vector<std::uint8_t>(n * n * 4, std::uint8_t{75})});
    const auto body = std::make_shared<const std::vector<std::uint8_t>>(a::serialize_texture(image));
    const auto small = a::texture_head(image);
    const auto reads = std::make_shared<std::atomic<unsigned>>(0);
    const auto mask = std::make_shared<std::atomic<bool>>(false);
    std::vector<std::pair<std::string, std::string>> uses;
    std::vector<std::uint32_t> indices;
    for (int i = 0; i < 60; ++i) {
        const std::string key = "start/" + std::to_string(i);
        uses.emplace_back(key, key);
        a::TextureHead head;
        a::TextureBlob tail;
        JAGE_CHECK(a::read_texture_head(small, head, tail));
        head.read = [body, reads, mask, i, owner = std::this_thread::get_id()](std::uint64_t at, std::size_t count, auto& bytes, auto&) {
            if (std::this_thread::get_id() == owner || at || count != body->size()) return false;
            if (i == 1) for (const jage::test::HangDeadline limit; !mask->load() && limit.open();) p::sleep_ns(200'000);
            bytes = *body;
            ++*reads;
            return true;
        };
        indices.push_back(store.add_derived(key, tail));
        store.attach_head(key, std::move(head));
        JAGE_CHECK(indices.back() && store.mip_count(key) == 3);
    }
    store.want_head_detail(std::span(uses).first(2), 0.75, true, true);
    for (std::size_t i = 2; i < uses.size(); ++i)
        store.want_head_detail(std::span(uses).subspan(i, 1), 0.1 / static_cast<double>(i), false, false);
    store.want_head_detail(std::span(uses).subspan(29, 1), 0.6, true, false);
    const auto step = [&](std::int64_t until = rn::FrameTime::kWhole) {
        device->begin_frame();
        {
            jage::core::FrameThread frame("texture bodies");
            (void)store.load_details(loaders, until);
            store.end_hand_over();
        }
        device->end_frame();
    };
    const auto before = jage::core::frame_load_waits().count;
    step();
    for (const jage::test::HangDeadline limit; (reads->load() < 59 || (slots && store.loading_details() > 1)) && limit.open();) p::sleep_ns(200'000);
    step(0);
    if (slots) {
        JAGE_CHECK(store.mip_count(uses[29].first) == 7);
        JAGE_CHECK(std::ranges::count_if(uses, [&](const auto& use) { return store.mip_count(use.first) == 7; }) == 1);
    }
    JAGE_CHECK(store.mip_count(uses[0].first) == 3 && store.mip_count(uses[1].first) == 3);
    mask->store(true);
    for (const jage::test::HangDeadline limit; store.loading_details() && limit.open();) p::sleep_ns(200'000);
    JAGE_CHECK(!store.loading_details() && reads->load() == 60);
    step();
    for (std::size_t i = 0; i < uses.size(); ++i) {
        const auto& key = uses[i].first;
        JAGE_CHECK(store.head_whole(key) && store.mip_count(key) == 7 && store.find(key) == indices[i]);
    }
    JAGE_CHECK(store.mip_limit_stats().spilled_bytes == 0 && jage::core::frame_load_waits().count == before);
    if (slots) JAGE_CHECK(!static_cast<SlotTextures&>(*device).wrong_thread.load());
    device->wait_idle();
}
}  // namespace

JAGE_TEST(streamedassets, sixty_ready_texture_bodies_replace_their_heads_in_one_upload_step) {
    sixty_textures(false);
}

JAGE_TEST(streamedassets, sixty_texture_bodies_use_the_owning_threads_time_with_texture_slots) {
    sixty_textures(true);
}

JAGE_TEST(streamedassets, a_texture_from_the_local_cache_keeps_only_its_source_and_tail) {
    namespace a = jage::assets;
    jage::test::TempDir tmp{"cache-levels"};
    auto db = std::make_shared<a::Database>(tmp.path());
    JAGE_CHECK(jage::platform::create_directories(jage::platform::join(tmp.path(), "assets")) && db->open());
    a::TextureBlob image;
    image.format = jage::rhi::Format::RGBA8Unorm;
    image.width = image.height = 32;
    for (std::uint32_t n = 32; n; n /= 2)
        image.mips.push_back({n, n, std::vector<std::uint8_t>(n * n * 4, static_cast<std::uint8_t>(n))});
    const auto bytes = a::serialize_texture(image);
    const auto key = jage::core::sha256(bytes);
    JAGE_CHECK(db->derivations().write(key, bytes));
    a::TextureHead head;
    rn::HeadReads::local_texture(head, image, db, key);
    JAGE_CHECK(head.read && head.local.empty() && image.width == 4);
    if (!head.read) return;
    std::vector<std::uint8_t> range;
    std::string error;
    JAGE_CHECK(head.read(head.offset(1), 1024, range, error) && range == std::vector<std::uint8_t>(1024, 16));
    JAGE_CHECK(!head.read(bytes.size() - 1, 2, range, error));
    db.reset();
    JAGE_CHECK(!head.read(head.offset(0), 16, range, error));
}

namespace {
struct MipSource {
    std::shared_ptr<std::atomic<bool>> missing = std::make_shared<std::atomic<bool>>(false);
    std::shared_ptr<std::atomic<unsigned>> reads = std::make_shared<std::atomic<unsigned>>(0);
    std::shared_ptr<std::atomic<bool>> hold = std::make_shared<std::atomic<bool>>(false);
    std::uint32_t bind(rn::TextureStore& store, const std::string& key) const {
        namespace a = jage::assets;
        a::TextureBlob image, tail;
        image.width = image.height = 32;
        for (auto n = image.width; n; n /= 2)
            image.mips.push_back({n, n, std::vector<std::uint8_t>(4 * n * n, static_cast<std::uint8_t>(n))});
        a::TextureHead head;
        if (!a::read_texture_head(a::texture_head(image), head, tail)) return 0;
        head.read = [data = a::serialize_texture(image), gate = hold, calls = reads, failed = missing, owner = std::this_thread::get_id()]
                    (std::uint64_t at, std::size_t count, auto& bytes, auto&) {
            if (owner == std::this_thread::get_id() || at > data.size() || count > data.size() - at) return false;
            ++*calls;
            if (failed->load()) return false;
            for (const jage::test::HangDeadline limit; gate->load() && limit.open();) jage::platform::sleep_ns(200'000);
            const auto part = std::span(data).subspan(static_cast<std::size_t>(at), count);
            bytes.assign(part.begin(), part.end());
            return true;
        };
        const auto index = store.add_derived(key, tail);
        store.attach_head(key, std::move(head));
        return index;
    }
};
}  // namespace

JAGE_TEST(streamedassets, quitting_a_coarse_start_cancels_the_queued_bodies) {
    auto device = jage::test::try_create_native_device("cancel-start", true);
    if (!jage::test::require_graphics_device(device, "cancelling the start")) return;
    const jage::jobs::ScopedStart jobs;
    for (int mode = 0; mode < 3; ++mode) {
        const bool remove = mode == 1;
        MipSource source;
        std::atomic<unsigned> held{0};
        std::atomic<bool> leaving{false};
        auto renderer = std::make_unique<rn::Renderer>(*device);
        renderer->set_coarse_loading(true);
        auto& store = renderer->textures();
        auto& loaders = renderer->loader_threads();
        std::vector<int> lanes(loaders.queue_width());
        for (auto& lane : lanes) loaders.run(&lane, [&](auto*, auto) {
            ++held;
            for (const jage::test::HangDeadline limit; !leaving.load() && limit.open();) jage::platform::sleep_ns(200'000);
            jage::platform::sleep_ns(30'000'000);
        });
        for (const jage::test::HangDeadline limit; held.load() < lanes.size() && limit.open();) jage::platform::sleep_ns(200'000);
        JAGE_CHECK(!lanes.empty() && held.load() == lanes.size());
        const std::pair<std::string, std::string> uses[] = {{"left", ""}, {"right", ""}};
        for (const auto& pair : uses) JAGE_CHECK(source.bind(store, pair.first));
        renderer->submit_texture_uploads();
        if (mode == 2) {
            const rn::TextureStore::MipDemand pair[] = {{store.find("left"), 32}, {store.find("right"), 32}};
            store.stream_mips(pair, 2 * 5460, 0);
            JAGE_CHECK(store.staged_mip_chains() == 2);
        } else {
            store.want_head_detail(uses, 0.02, false, false);
            (void)store.load_details(loaders, std::numeric_limits<std::int64_t>::max());
            JAGE_CHECK(store.loading_details() == 2);
        }
        if (remove) JAGE_CHECK(store.remove("left"));
        leaving.store(true);
        if (remove) {
            for (const jage::test::HangDeadline limit; store.loading_details() && limit.open();) jage::platform::sleep_ns(200'000);
        }
        renderer.reset();
        JAGE_CHECK(source.reads->load() == (remove ? 1u : 0u));
    }
}

JAGE_TEST(streamedassets, a_failed_rebind_retries_both_fine_bodies_without_failing_the_sources) {
    auto inner = jage::test::try_create_native_device("retry-start", true);
    if (!jage::test::require_graphics_device(inner, "retrying a fine body")) return;
    const jage::jobs::ScopedStart jobs;
    SlotTextures device(std::move(inner));
    rn::Renderer renderer(device);
    auto& store = renderer.textures();
    auto& loaders = renderer.loader_threads();
    MipSource source;
    const auto colour = source.bind(store, "colour");
    const auto mask = source.bind(store, "mask");
    renderer.submit_texture_uploads();
    const std::pair<std::string, std::string> uses[] = {{"colour", ""}, {"mask", ""}};
    store.want_head_detail(uses, 1, true, true);
    device.refused = mask;
    const auto step = [&] { (void)store.load_details(loaders, std::numeric_limits<std::int64_t>::max()); };
    for (const jage::test::HangDeadline limit; !device.refusals && limit.open();) { step(); jage::platform::sleep_ns(200'000); }
    device.refused = 0;
    JAGE_CHECK(device.refusals == 1 && source.reads->load() == 2);
    for (int i = 1; i < 60; ++i) step();
    JAGE_CHECK(source.reads->load() == 2 && !store.head_whole("colour") && store.head_pending("mask"));
    JAGE_CHECK(store.mip_count("colour") == 3 && store.mip_count("mask") == 3);
    for (const jage::test::HangDeadline limit; !store.head_whole("mask") && limit.open();) { step(); jage::platform::sleep_ns(200'000); }
    JAGE_CHECK(source.reads->load() == 4 && store.head_whole("colour") && store.head_whole("mask"));
    JAGE_CHECK(store.find("colour") == colour && store.find("mask") == mask && store.mip_count("mask") == 6);
    device.wait_idle();
}

JAGE_TEST(streamedassets, a_failed_middle_level_releases_the_cut_and_both_chains_can_shrink) {
    auto device = jage::test::try_create_native_device("failed-cut", true);
    if (!jage::test::require_graphics_device(device, "failed cutout")) return;
    const jage::jobs::ScopedStart jobs;
    for (bool mask : {false, true}) {
        rn::Renderer renderer(*device);
        auto& store = renderer.textures();
        MipSource colour, alpha;
        const auto index = colour.bind(store, "colour"), cut = alpha.bind(store, "mask");
        renderer.submit_texture_uploads();
        rn::TextureStore::MipDemand pair[] = {{index, 16, 255, cut}};
        const auto settle = [&](std::uint64_t bytes) {
            for (int i = 0; i < 20; ++i) {
                store.stream_mips(pair, bytes, 0);
                renderer.submit_texture_uploads();
                store.wait_mip_limit();
                if (!store.streaming_stats().pending) break;
            }
            JAGE_CHECK(!store.streaming_stats().pending);
        };
        settle(2 * 5460);
        JAGE_CHECK(store.mip_count("colour") == 5 && store.mip_count("mask") == 5);
        auto& failed = mask ? alpha : colour;
        failed.missing->store(true);
        pair[0].pixels = 32;
        settle(2 * 5460);
        JAGE_CHECK(failed.reads->load() == 2 && store.head_whole(mask ? "mask" : "colour"));
        JAGE_CHECK(store.mip_count(mask ? "mask" : "colour") == 5);
        settle(2 * 84);
        JAGE_CHECK(store.mip_count("colour") == 3 && store.mip_count("mask") == 3);
        JAGE_CHECK(store.streaming_stats().resident_bytes == 168 && !store.streaming_stats().reserved_bytes);
        settle(2 * 5460);
        JAGE_CHECK(failed.reads->load() == 2 && store.mip_count(mask ? "colour" : "mask") == 6);
        device->wait_idle();
    }
}

JAGE_TEST(streamedassets, a_failed_camera_create_retries_after_sixty_frames_and_warns_once) {
    auto inner = jage::test::try_create_native_device("camera-retry", true);
    if (!jage::test::require_graphics_device(inner, "camera retry")) return;
    const jage::jobs::ScopedStart jobs;
    SlotTextures device(std::move(inner));
    rn::Renderer renderer(device);
    auto& store = renderer.textures();
    MipSource source;
    const rn::TextureStore::MipDemand demand[] = {{source.bind(store, "low-memory"), 32}};
    renderer.submit_texture_uploads();
    std::atomic<unsigned> messages{0};
    void* user = nullptr;
    const auto previous = jage::core::diagnostic_sink(&user);
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* context) {
        if (d.message.find("texture low-memory") != std::string_view::npos) ++*static_cast<std::atomic<unsigned>*>(context);
    }, &messages);
    device.no_memory = true;
    const auto step = [&] {
        store.stream_mips(demand, 5460, 0);
        renderer.submit_texture_uploads();
        store.wait_mip_limit();
    };
    for (unsigned attempt : {1u, 2u}) {
        for (int i = 0; i < 5 && device.refusals < attempt; ++i) step();
        JAGE_CHECK(device.refusals == attempt && !store.head_whole("low-memory"));
        for (int i = 1; i < 60; ++i) step();
        JAGE_CHECK(source.reads->load() == attempt && !store.streaming_stats().reserved_bytes);
        JAGE_CHECK(!store.head_whole("low-memory") && store.streaming_stats().pending == 1);
    }
    device.no_memory = false;
    for (int i = 0; i < 6 && !store.head_whole("low-memory"); ++i) step();
    jage::core::set_diagnostic_sink(previous, user);
    JAGE_CHECK(messages.load() == 1 && source.reads->load() == 3);
    JAGE_CHECK(store.head_whole("low-memory") && store.mip_count("low-memory") == 6);
    device.wait_idle();
}

JAGE_TEST(streamedassets, a_refused_copy_or_device_loss_never_publishes_the_new_texture) {
    auto inner = jage::test::try_create_native_device("camera-copy", true);
    if (!jage::test::require_graphics_device(inner, "camera copy")) return;
    const jage::jobs::ScopedStart jobs;
    const auto wrapped = CopyQueueDevice::wrap(std::move(inner));
    auto& device = static_cast<CopyQueueDevice&>(*wrapped);
    for (bool lost : {false, true}) {
        rn::Renderer renderer(device);
        auto& store = renderer.textures();
        MipSource source;
        const auto index = source.bind(store, "in-flight");
        const rn::TextureStore::MipDemand demand[] = {{index, 32}};
        renderer.submit_texture_uploads();
        if (lost) device.hold = true;
        else device.refuse = 1;
        store.stream_mips(demand, 5460, 0);
        if (lost) {
            for (const jage::test::HangDeadline limit; !source.reads->load() && limit.open();) jage::platform::sleep_ns(200'000);
            device.gone = true;
            device.hold = false;
        }
        store.wait_mip_limit();
        store.stream_mips(demand, 5460, 0);
        JAGE_CHECK(store.mip_count("in-flight") == 3 && !store.head_whole("in-flight"));
        JAGE_CHECK(!store.streaming_stats().reserved_bytes && store.find("in-flight") == index);
        device.gone = false;
        device.wait_idle();
        for (int i = 0; i < 65 && !store.head_whole("in-flight"); ++i) {
            store.stream_mips(demand, 5460, 0);
            renderer.submit_texture_uploads();
            store.wait_mip_limit();
        }
        JAGE_CHECK(source.reads->load() == 2 && store.mip_count("in-flight") == 6);
    }
}

JAGE_TEST(streamedassets, a_cancelled_camera_read_keeps_its_room_until_it_ends) {
    auto device = jage::test::try_create_native_device("cancel-view", true);
    if (!jage::test::require_graphics_device(device, "camera cancellation")) return;
    const jage::jobs::ScopedStart jobs;
    rn::Renderer renderer(*device);
    auto& store = renderer.textures();
    MipSource old, next;
    old.hold->store(true);
    rn::TextureStore::MipDemand demand[] = {{old.bind(store, "departing"), 32}};
    renderer.submit_texture_uploads();
    store.stream_mips(demand, 5460, 0);
    for (const jage::test::HangDeadline limit; !old.reads->load() && limit.open();) jage::platform::sleep_ns(200'000);
    JAGE_CHECK(old.reads->load() == 1 && store.remove("departing"));
    demand[0].index = next.bind(store, "arriving");
    renderer.submit_texture_uploads();
    store.stream_mips(demand, 5460, 0);
    JAGE_CHECK(store.streaming_stats().reserved_bytes == 5460 && store.staged_mip_chains() == 0);
    old.hold->store(false);
    for (const jage::test::HangDeadline limit; !store.head_whole("arriving") && limit.open();) {
        store.stream_mips(demand, 5460, 0);
        renderer.submit_texture_uploads();
        JAGE_CHECK(store.streaming_stats().reserved_bytes <= 5460);
        jage::platform::sleep_ns(200'000);
    }
    JAGE_CHECK(next.reads->load() == 1 && store.mip_count("arriving") == 6);
    device->wait_idle();
}

JAGE_TEST(streamedassets, camera_turns_reuse_resident_levels_and_a_read_still_in_flight) {
    namespace p = jage::platform;
    auto device = jage::test::try_create_native_device("camera-turn", true);
    if (!jage::test::require_graphics_device(device, "camera turns")) return;
    const jage::jobs::ScopedStart jobs;
    rn::Renderer renderer(*device);
    auto& store = renderer.textures();
    MipSource slow, others;
    slow.hold->store(true);
    const auto waiting = slow.bind(store, "turn/waiting");
    std::vector<rn::TextureStore::MipDemand> group[2];
    for (unsigned i = 0; i < 24; ++i) group[i % 2].push_back({others.bind(store, "turn/" + std::to_string(i)), 32});
    group[0].push_back({waiting, 64});
    renderer.submit_texture_uploads();
    constexpr std::uint64_t budget = 25 * 5460;
    std::string measure;
    const bool paced = p::get_env("JAGE_MIP_BURST", measure) && measure == "1";
    const auto before = jage::core::frame_load_waits().count;
    for (unsigned n = 0; n < 600; ++n) {
        const auto start = p::monotonic_ns();
        device->begin_frame();
        {
            jage::core::FrameThread frame("turn");
            store.stream_mips(group[(n / 10) % 2], budget, n < 20 ? 0u : 12u);
            renderer.submit_texture_uploads();
        }
        device->end_frame();
        if (n == 0) {
            JAGE_CHECK(store.staged_mip_chains() == 13);
            for (const jage::test::HangDeadline limit; !slow.reads->load() && limit.open();) p::sleep_ns(200'000);
            JAGE_CHECK(slow.reads->load() == 1);
        }
        if (n == 20) slow.hold->store(false);
        if (!paced && n >= 20) store.wait_mip_limit();
        if (paced) {
            const auto left = start + 1'000'000'000 / 60 - p::monotonic_ns();
            if (left > 0) p::sleep_ns(left);
        }
    }
    std::printf("    600 frames, 60 views, %u reads of the held chain, %u of the other 24\n", slow.reads->load(), others.reads->load());
    JAGE_CHECK(slow.reads->load() == 1 && others.reads->load() <= 48);
    JAGE_CHECK(store.streaming_stats().resident_bytes == budget && !store.streaming_stats().pending);
    JAGE_CHECK(jage::core::frame_load_waits().count == before && !store.mip_limit_stats().spilled_bytes);
    device->wait_idle();
}

JAGE_TEST(streamedassets, a_camera_on_texture_slots_spends_the_remaining_time_on_ready_changes) {
    auto inner = jage::test::try_create_native_device("camera-slots", true);
    if (!jage::test::require_graphics_device(inner, "camera on texture slots")) return;
    const jage::jobs::ScopedStart jobs;
    SlotTextures device(std::move(inner));
    rn::Renderer renderer(device);
    auto& store = renderer.textures();
    MipSource source;
    std::vector<rn::TextureStore::MipDemand> requests;
    for (unsigned i = 0; i < 20; ++i) requests.push_back({source.bind(store, "slot/" + std::to_string(i)), 32});
    requests[12].pixels = 128;
    renderer.submit_texture_uploads();
    const auto step = [&](std::int64_t until) {
        store.mip_deadline(until);
        store.stream_mips(requests, 20 * 5460, 0);
        renderer.submit_texture_uploads();
        store.wait_mip_limit();
    };
    step(0);
    JAGE_CHECK(source.reads->load() == 20);
    step(0);
    step(rn::FrameTime::kWhole);
    JAGE_CHECK(store.mip_count("slot/12") == 6 && store.streaming_stats().rebound == 1);
    step(rn::FrameTime::kWhole);
    JAGE_CHECK(store.streaming_stats().rebound == 19 && !store.streaming_stats().pending);
    JAGE_CHECK(!device.wrong_thread.load() && store.streaming_stats().resident_bytes == 20 * 5460);
    device.wait_idle();
}

JAGE_TEST(streamedassets, two_camera_budgets_share_one_read_and_only_spend_a_demotion_after_exchange) {
    auto device = jage::test::try_create_native_device("camera-pair", true);
    if (!jage::test::require_graphics_device(device, "camera shared level")) return;
    const jage::jobs::ScopedStart jobs;
    rn::Renderer renderer(*device);
    auto& store = renderer.textures();
    MipSource shared, own;
    const auto both = shared.bind(store, "both");
    const auto left = own.bind(store, "left"), right = own.bind(store, "right"), incoming = own.bind(store, "incoming");
    JAGE_CHECK(store.add_alias("also", "both"));
    renderer.submit_texture_uploads();
    constexpr std::uint64_t each = 5460, tail = 84, one = 2 * each + 2 * tail;
    rn::TextureStore::MipDemand a[] = {{both, 32}, {left, 32}, {incoming, 0}};
    rn::TextureStore::MipDemand b[] = {{store.find("also"), 16}, {right, 32}};
    const rn::TextureStore::MipView cameras[] = {{11, a, one, 0}, {12, b, each + 1364 + 2 * tail, 0}};
    const auto step = [&] {
        store.stream_views(cameras);
        renderer.submit_texture_uploads();
        store.wait_mip_limit();
        const auto s = store.streaming_stats();
        JAGE_CHECK(s.resident_bytes <= 3 * each + tail && s.reserved_bytes <= 3 * each + tail);
        return s;
    };
    for (int i = 0; i < 6 && step().pending; ++i) {}
    JAGE_CHECK(shared.reads->load() == 1 && own.reads->load() == 2 && store.find("also") == both);
    JAGE_CHECK(store.mip_count("both") == 6 && store.mip_count("left") == 6 && store.mip_count("right") == 6);
    a[1].pixels = 0;
    a[2].pixels = 32;
    const auto turning = step();
    JAGE_CHECK(turning.pending == 2 && turning.reserved_bytes == tail && own.reads->load() == 2);
    for (int i = 0; i < 6 && step().pending; ++i) {}
    JAGE_CHECK(store.mip_count("left") == 3 && store.mip_count("incoming") == 6 && !store.streaming_stats().pending);
    JAGE_CHECK(own.reads->load() == 3 && shared.reads->load() == 1);
    device->wait_idle();
}

JAGE_TEST(streamedassets, incoming_levels_reserve_only_the_space_that_has_already_been_released) {
    auto device = jage::test::try_create_native_device("camera-budget", true);
    if (!jage::test::require_graphics_device(device, "camera budget")) return;
    const jage::jobs::ScopedStart jobs;
    rn::Renderer renderer(*device);
    auto& store = renderer.textures();
    MipSource source;
    std::vector<rn::TextureStore::MipDemand> demands;
    for (unsigned i = 0; i < 5; ++i) demands.push_back({source.bind(store, "budget/" + std::to_string(i)), i < 2 ? 32u : 0u});
    renderer.submit_texture_uploads();
    constexpr std::uint64_t extra = 5460 - 84, budget = 5 * 84 + 3 * extra;
    const auto step = [&] {
        store.stream_mips(demands, budget, 0);
        renderer.submit_texture_uploads();
        store.wait_mip_limit();
        const auto stats = store.streaming_stats();
        JAGE_CHECK(stats.resident_bytes <= budget && stats.reserved_bytes <= budget);
        return stats;
    };
    for (int i = 0; i < 10 && step().pending; ++i) {}
    JAGE_CHECK(store.streaming_stats().resident_bytes == budget - extra && source.reads->load() == 2);
    for (auto& demand : demands) demand.pixels = demand.pixels ? 0u : 32u;
    const auto first = step();
    JAGE_CHECK(first.reserved_bytes == 5460 + 2 * 84 && first.resident_bytes == budget - extra);
    JAGE_CHECK(store.staged_mip_chains() == 3 && source.reads->load() == 3);
    for (int i = 0; i < 10 && step().pending; ++i) {}
    JAGE_CHECK(!store.streaming_stats().pending && store.streaming_stats().resident_bytes == budget);
    JAGE_CHECK(source.reads->load() == 5 && store.mip_limit_stats().spilled_bytes == 0);
    device->wait_idle();
}

namespace {
// The place of a map, the materials that wear it, and textures as a tool's own passes make them.
struct ToolPlace {
    Env& env;
    rn::ToolTexturePlace place;
    std::vector<std::uint64_t> wearers;
    ToolPlace(Env& e, const std::string& picture) : env(e) {
        jage::assets::Database db(std::string(e.project.folder()));
        JAGE_CHECK(db.open());
        place = rn::ToolTexturePlace::map(*db.manifest_snapshot(), picture);
        for (const std::uint64_t id : e.report.materials) {
            const rn::MaterialAsset* const m = e.renderer->material_asset(id);
            if (m != nullptr && std::ranges::any_of(m->textures, [&](const auto& t) { return t.second == picture; })) wearers.push_back(id);
        }
    }
    [[nodiscard]] jage::rhi::TextureHandle texture(std::uint32_t side) const {
        jage::rhi::TextureDesc d;
        d.width = d.height = side;
        d.mips = 3;
        d.format = jage::rhi::Format::RGBA8Srgb;
        d.usage = jage::rhi::TextureUsage::Sampled | jage::rhi::TextureUsage::Bindless | jage::rhi::TextureUsage::Storage;
        if (!env.device->supports_format(d.format, d.usage)) d.format = jage::rhi::Format::RGBA8Unorm;
        d.residency = jage::rhi::BindlessResidency::Global;
        d.name = "tool-map";
        return env.device->create_texture(d);
    }
    // every wearer's record reads the index, or one of its aliases
    [[nodiscard]] bool worn(std::uint32_t index) const {
        env.renderer->sync_runtime_assets();
        return !wearers.empty() && std::ranges::all_of(wearers, [&](std::uint64_t id) {
            const rn::GpuMaterial* const r = env.renderer->materials().record(env.renderer->bound_material(id));
            return r != nullptr && r->base_map == index;
        });
    }
};
}  // namespace

// A tool's finished texture, and the next one, are read by every material of the map from the next frame on; the map is back once the tool ends.
JAGE_TEST(streamedassets, a_tools_texture_takes_the_place_of_a_map_until_the_tool_ends) {
    Env env;
    if (!jage::test::require_graphics_device(env.ok(), "streamed assets")) return;
    ChangedFiles f(env);
    const std::string picture = "streaming/texture_0.png";
    auto& store = env.renderer->textures();
    const ToolPlace at(env, picture);
    const std::uint32_t own = store.find(picture);
    const auto size = store.size(picture);
    JAGE_CHECK(own != 0 && at.worn(own));
    const jage::rhi::TextureHandle first = at.texture(128), second = at.texture(256);
    {
        rn::ToolTextures tool(*env.device);
        const rn::ToolTextures::Shown one[] = {{at.place, first}};
        JAGE_CHECK(tool.show(one, f.error) && at.worn(env.device->bindless_index(first)) && store.size(picture)[0] == 128 && store.mip_count(picture) == 3);
        const rn::ToolTextures::Shown next[] = {{at.place, second}};
        JAGE_CHECK(tool.show(next, f.error) && at.worn(env.device->bindless_index(second)) && store.size(picture)[0] == 256);
        env.device->destroy(first);
        // the tool ends here, as after an error of its own
    }
    JAGE_CHECK(at.worn(own) && store.size(picture) == size && env.device->gpu_errors() == 0);
    env.device->destroy(second);
}

// The project's file changes under a tool's texture: the tool's stays, and its end shows the new file.
JAGE_TEST(streamedassets, a_map_that_changes_under_a_tools_texture_is_the_new_one_afterwards) {
    Env env;
    if (!jage::test::require_graphics_device(env.ok(), "streamed assets")) return;
    ChangedFiles f(env);
    const std::string picture = "streaming/texture_0.png";
    auto& store = env.renderer->textures();
    const ToolPlace at(env, picture);
    const jage::rhi::TextureHandle made = at.texture(128);
    rn::ToolTextures tool(*env.device);
    const rn::ToolTextures::Shown one[] = {{at.place, made}};
    JAGE_CHECK(tool.show(one, f.error) && at.worn(env.device->bindless_index(made)));
    JAGE_CHECK(write_grey(f.file("texture_0.png"), 32, 90));
    f.take();
    JAGE_CHECK(at.worn(env.device->bindless_index(made)) && store.size(picture)[0] == 128);
    tool.let_go();
    env.renderer->sync_runtime_assets();  // the file's own index stands from here on
    JAGE_CHECK(at.worn(store.find(picture)) && store.size(picture)[0] == 32 && !store.covers(picture) && env.device->gpu_errors() == 0);
    env.device->destroy(made);
}

// Bug: a copy made while a tool showed its texture kept the tool's key, so its own map was gone once the tool let go.
JAGE_TEST(streamedassets, a_copy_of_a_material_gets_its_map_back_when_the_tool_lets_go) {
    Env env;
    if (!jage::test::require_graphics_device(env.ok(), "streamed assets")) return;
    ChangedFiles f(env);
    const ToolPlace at(env, "streaming/texture_0.png");
    JAGE_CHECK(!at.wearers.empty());
    if (at.wearers.empty()) return;
    const std::uint64_t material = at.wearers.front();
    const jage::rhi::TextureHandle base = at.texture(64);
    std::uint64_t copy = 0;
    {
        rn::ToolTextures tool(*env.device);
        const rn::ToolTextures::Shown set[] = {{rn::ToolTexturePlace::slot_of(material, "_BaseMap"), base}};
        JAGE_CHECK(tool.show(set, f.error));
        env.renderer->sync_runtime_assets();
        copy = env.renderer->create_material("copy", rn::RuntimeMaterial(*env.renderer->material_asset(material)));
        JAGE_CHECK(env.renderer->runtime_material(copy)->texture("_BaseMap") != "streaming/texture_0.png");
        // what is drawn into a shown texture asks for a picture and changes no place
        const rn::ToolTexturesNow before = rn::tool_textures_now(*env.device);
        tool.drawn();
        const rn::ToolTexturesNow after = rn::tool_textures_now(*env.device);
        JAGE_CHECK(after.version != before.version && after.places == before.places && after.slots == before.slots && after.slots.at(material).contains("_BaseMap"));
        env.renderer->sync_runtime_assets();
        JAGE_CHECK(env.renderer->tool_textures_seen() == after.version);
    }
    env.renderer->sync_runtime_assets();
    JAGE_CHECK(env.renderer->runtime_material(copy)->texture("_BaseMap") == "streaming/texture_0.png" && env.device->gpu_errors() == 0);
    env.device->destroy(base);
}

// Bug: a map painted for a material whose numbers scale maps to nothing showed nothing: a glTF material without a roughness is at smoothness 0.
JAGE_TEST(streamedassets, a_tools_texture_brings_the_numbers_it_is_read_with_and_gives_them_back) {
    Env env;
    if (!jage::test::require_graphics_device(env.ok(), "streamed assets")) return;
    ChangedFiles f(env);
    const ToolPlace at(env, "streaming/texture_0.png");
    JAGE_CHECK(!at.wearers.empty());
    if (at.wearers.empty()) return;
    const std::uint64_t material = at.wearers.front();
    const auto record = [&](std::uint64_t id) { env.renderer->sync_runtime_assets(); return *env.renderer->materials().record(env.renderer->bound_material(id)); };
    const rn::GpuMaterial before = record(material);
    const jage::rhi::TextureHandle mask = at.texture(64);
    const auto with = [&](float smoothness) {
        return rn::ToolTexturePlace::slot_of(material, "_MetallicGlossMap", {{"_Smoothness", {smoothness}}, {"_EmissionColor", {1, 0.5f, 0.25f, 1}}, {"_BaseMap_ST", {3, 2, 0, 0}}, {"_NoSuchNumber", {1}}});
    };
    std::uint64_t copy = 0;
    {
        rn::ToolTextures tool(*env.device);
        const rn::ToolTextures::Shown one[] = {{with(0.125f), mask}}, other[] = {{with(0.75f), mask}};
        JAGE_CHECK(before.smoothness != 0.125f && before.smoothness != 0.75f && tool.show(one, f.error));
        const rn::GpuMaterial first = record(material);
        JAGE_CHECK(first.metallic_gloss_map == env.device->bindless_index(mask) && first.smoothness == 0.125f && first.emission_color[1] == 0.5f && first.tiling_offset[0] == 3 && first.tiling_offset[1] == 2);
        // the same place and texture with another number
        JAGE_CHECK(tool.show(other, f.error) && record(material).smoothness == 0.75f);
        for (const std::uint64_t id : env.report.materials) if (id != material && env.renderer->material_asset(id) != nullptr) JAGE_CHECK(record(id).smoothness != 0.75f);
        copy = env.renderer->create_material("copy", rn::RuntimeMaterial(*env.renderer->material_asset(material)));
        // a game's own write while the tool shows its map stays
        JAGE_CHECK(env.renderer->asset_material_editable(material)->set_color("_EmissionColor", {0, 0, 1, 1}));
    }
    const rn::GpuMaterial after = record(material);
    JAGE_CHECK(after.smoothness == before.smoothness && after.metallic_gloss_map == before.metallic_gloss_map && after.tiling_offset[0] == before.tiling_offset[0]);
    JAGE_CHECK(after.emission_color[0] == 0 && after.emission_color[2] == 1);
    float smoothness = 0;
    JAGE_CHECK(env.renderer->runtime_material(copy)->get_float("_Smoothness", smoothness) && smoothness == before.smoothness && env.device->gpu_errors() == 0);
    env.device->destroy(mask);
}

// A slot without a map: the one material reads the tool's texture there, its other maps and other materials stay, and the slot is empty afterwards.
JAGE_TEST(streamedassets, a_tools_texture_fills_the_empty_slot_of_one_material) {
    Env env;
    if (!jage::test::require_graphics_device(env.ok(), "streamed assets")) return;
    ChangedFiles f(env);
    const ToolPlace at(env, "streaming/texture_0.png");
    JAGE_CHECK(!at.wearers.empty());
    if (at.wearers.empty()) return;
    const std::uint64_t material = at.wearers.front();
    const auto record = [&](std::uint64_t id) { env.renderer->sync_runtime_assets(); return *env.renderer->materials().record(env.renderer->bound_material(id)); };
    const rn::GpuMaterial before = record(material);
    const jage::rhi::TextureHandle normal = at.texture(64), base = at.texture(128);
    const std::size_t textures = env.renderer->textures().count();
    {
        rn::ToolTextures tool(*env.device);
        const rn::ToolTextures::Shown set[] = {{rn::ToolTexturePlace::slot_of(material, "_EmissionMap"), normal}, {at.place, base}};
        JAGE_CHECK(before.emission_map == 0 && tool.show(set, f.error));
        JAGE_CHECK(record(material).smoothness == before.smoothness);
        const rn::GpuMaterial now = record(material);
        JAGE_CHECK(now.emission_map == env.device->bindless_index(normal) && now.base_map == env.device->bindless_index(base));
        for (const std::uint64_t id : env.report.materials)
            if (id != material && env.renderer->material_asset(id) != nullptr) JAGE_CHECK(record(id).emission_map != env.device->bindless_index(normal));
    }
    const rn::GpuMaterial after = record(material);
    JAGE_CHECK(after.emission_map == 0 && after.base_map == before.base_map && env.renderer->textures().count() == textures && env.device->gpu_errors() == 0);
    env.device->destroy(normal);
    env.device->destroy(base);
}
