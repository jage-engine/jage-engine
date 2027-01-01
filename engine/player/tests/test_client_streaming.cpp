// The streamed world of the player, frame by frame: what holds a step and what a loading screen is told (manual 26, "Which world is streamed").
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <iterator>
#include <memory>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include "../src/client_streaming.hpp"
#include "jage/animation/clip.hpp"
#include "jage/animation/components.hpp"
#include "jage/animation/graph.hpp"
#include "jage/animation/system.hpp"
#include "jage/assets/assets.hpp"
#include "jage/assets/image.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/ecs/stable_id.hpp"
#include "jage/geo/geo.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/physics/physics.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/ground_patch.hpp"
#include "jage/renderer/streamed_assets.hpp"
#include "jage/replication/replication.hpp"
#include "jage/replication/session.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/origin.hpp"
#include "jage/scene/synthetic.hpp"
#include "jage/scene/transform.hpp"
#include "jage/scripting/bindings.hpp"
#include "jage/sim/sim.hpp"
#include "jage/player/world_start.hpp"
#include "jage/streaming/index.hpp"
#include "jage/streaming/pack.hpp"
#include "jage/test/project.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"
#include "../../renderer/tests/probe_reader.hpp"
#include "../../rhi/tests/pausable_device.hpp"
#include "jage/weather/cloud_ground.hpp"

namespace {

namespace e = jage::ecs;
namespace pl = jage::player;
namespace rp = jage::replication;
namespace sc = jage::scene;
namespace st = jage::streaming;

struct Jobs {
    bool mine = !jage::jobs::started();
    Jobs() { if (mine) jage::jobs::start(); }
    ~Jobs() { if (mine) jage::jobs::stop(); }
    Jobs(const Jobs&) = delete;
    Jobs& operator=(const Jobs&) = delete;
};

constexpr float kCell = 64;
constexpr double kProgramSeconds = 600;  // the first pictures with an empty shader cache: up to 235 s under a sanitizer on a software device

e::Entity camera_in(e::World& w, std::uint32_t chunk) {
    const e::Entity c = w.create<sc::Transform, sc::LocalToWorld, jage::renderer::Camera, st::StreamingSource>();
    w.get<sc::Transform>(c)->position = {kCell * (static_cast<float>(chunk) + 0.5f), 10, kCell / 2};
    w.get<st::StreamingSource>(c)->linger_s = 0;
    return c;
}

e::Entity character_in(e::World& w, std::uint32_t chunk) {
    const e::Entity b = w.create<sc::Transform, sc::LocalToWorld, jage::physics::CharacterMotor>();
    w.get<sc::Transform>(b)->position = {kCell * (static_cast<float>(chunk) + 0.5f), 2, kCell / 2};
    return b;
}

// No package is read but those `spared` names.
struct HeldReads {
    explicit HeldReads(bool (*spared)(std::uint32_t unit)) { st::Residency::fault_reads(st::Residency::ReadFault::Held, spared); }
    ~HeldReads() { st::Residency::fault_reads(st::Residency::ReadFault::None); }
    HeldReads(const HeldReads&) = delete;
    HeldReads& operator=(const HeldReads&) = delete;
};

// A row of twelve chunks, each with one box and two trees on the world's second layer, streamed as a played game streams it.
struct Rig {
    Jobs jobs;
    jage::test::TempDir dir{"player-client-streaming", false};
    sc::Project project;
    std::unique_ptr<jage::rhi::Device> device;
    std::unique_ptr<jage::renderer::Renderer> renderer;
    e::World home;
    e::Entity camera = camera_in(home, 1);
    sc::TransformSystem transforms;
    pl::ClientStreaming stream;
    std::uint64_t tick = 0;
    std::int64_t gate_ns = 0;  // how long the render thread keeps the frame
    std::function<bool()> changes;  // what a test adds to the world before it is packed
    std::uint32_t terrain = 0;      // every chunk's height samples along a side, 0 none
    float origin = 0;          // metres of a floating origin along the row

    bool start(const std::function<void()>& opening = {}) {
        if (!device) device = jage::test::try_create_native_device("player-client-streaming", true);
        if (!device) { std::printf("    skipped: no native graphics device\n"); return false; }
        renderer = std::make_unique<jage::renderer::Renderer>(*device);
        jage::physics::link_physics_components();
        st::link_streaming_components();
        sc::WorldSpec spec;
        spec.count_x = 12;
        spec.count_z = 1;
        spec.cell = static_cast<std::uint32_t>(kCell);
        spec.entities = spec.colliders = sc::Distribution{1, 1, 1, 1, 12};
        spec.vegetation = 2;
        spec.terrain = terrain;
        sc::WorldReport made;
        std::string error;
        const bool ok = renderer->init(error) && sc::generate_synthetic_world(dir.path(), spec, made, error) && project.open(dir.path(), error) && (!changes || changes()) &&
                        (stream.set_read_delay_ns(20'000'000), true) && stream.start(home, *renderer, project, "world", "desktop", false, {}, [this] { if (gate_ns > 0) jage::platform::sleep_ns(gate_ns); }, error);
        if (!ok) std::printf("    %s\n", error.c_str());
        if (ok && opening) opening();
        for (const jage::test::HangDeadline opens; ok && opens.open() && !stream.started();) if (!frame(&home)) break;
        JAGE_CHECK(ok && stream.started());
        return ok && stream.started();
    }
    bool frame(e::World* shown) {
        std::string error;
        const bool ok = stream.frame(home, shown, ++tick, error);
        if (!ok) std::printf("    %s\n", error.c_str());
        stream.upload();
        if (!stream.holds_steps()) (void)transforms.update(home);
        jage::platform::sleep_ns(1'000'000);
        return ok;
    }
    bool settle() {
        const jage::test::HangDeadline settles;
        do { JAGE_CHECK(frame(&home)); } while (settles.open() && (!stream.residency()->settled() || stream.loading(&home)));
        return settles.open();
    }
    // The colliders of this chunk are in the world, and no chunk beside it is.
    bool ground_alone(std::uint32_t chunk) { return stands(chunk) && !stands(chunk - 1) && !stands(chunk + 1); }
    bool stands(std::uint32_t chunk) { return jage::physics::static_block_resident(home, chunk); }
    void put(e::Entity who, std::uint32_t chunk) { home.get<sc::Transform>(who)->position.x = kCell * (static_cast<float>(chunk) + 0.5f) - origin; }
};

// A surface material with one texture for the project's terrain: the start binds the texture in a frame of its own.
bool textured_ground(Rig& rig) {
    namespace pf = jage::platform;
    constexpr std::string_view kGraph = R"({"format": "jage-shadergraph", "version": 1, "name": "Ground", "kind": "shader",
  "target": {"material": "lit", "surface": "opaque", "alpha_clip": false}, "fragment_blocks": ["b1"],
  "properties": [{"id": "p0", "name": "Detail", "reference": "_Detail", "type": "texture2d", "exposed": true}],
  "nodes": [{"id": "b1", "kind": "Block", "settings": {"descriptor": "SurfaceDescription.BaseColor"}}, {"id": "n1", "kind": "TerrainSurface"},
            {"id": "t0", "kind": "Property", "settings": {"property": "p0"}}, {"id": "s0", "kind": "SampleTexture2D", "settings": {}}],
  "edges": [{"from": ["t0", 0], "to": ["s0", 1]}, {"from": ["n1", 7], "to": ["s0", 2]}, {"from": ["s0", 0], "to": ["b1", 0]}]})";
    const std::string assets = pf::join(rig.dir.path(), "assets");
    jage::assets::Image detail;
    detail.width = detail.height = 16;
    detail.format = jage::assets::PixelFormat::RGBA8;
    detail.pixels.assign(16 * 16 * 4, 200);
    const bool written = pf::create_directories(assets) && pf::write_text(pf::join(assets, "ground.shadergraph.json"), kGraph) &&
                         pf::write_text(pf::join(assets, "ground.material.json"), R"({"shader": "ShaderGraph", "graph": "ground.shadergraph.json", "properties": {}, "textures": {"_Detail": "detail.png"}})") &&
                         pf::write_file(pf::join(assets, "detail.png"), jage::assets::encode_png(detail));
    namespace j = jage::core::json;
    j::Object client, streaming;
    client.emplace_back("terrain_surface_material", j::Value("ground.material.json"));
    streaming.emplace_back("client", j::Value(std::move(client)));
    rig.project.settings().set("streaming", j::Value(std::move(streaming)));
    std::string error;
    return written && rig.project.save(error);
}

}  // namespace

JAGE_TEST(client_streaming, opening_a_world_keeps_the_far_tiles_until_the_device_answers) {
    Rig rig;
    rig.terrain = 129;
    auto native = jage::test::try_create_native_device("player-far-tiles", true);
    if (!jage::test::require_graphics_device(native != nullptr, "a streamed world's far tiles")) return;
    const auto caps = native->capabilities();
    auto gpu = std::make_unique<jage::rhi::testing::PausableDevice>(std::move(native), caps);
    auto& pause = *gpu;
    rig.device = std::move(gpu);
    pl::StreamingReport report;
    if (!rig.start([&] {
        for (const jage::test::HangDeadline deadline; deadline.open() && !report.terrain && !rig.stream.started();) {
            if (!rig.frame(&rig.home)) break;
            if (rig.stream.start_state().stage == pl::StreamStage::Opening) rig.stream.report(report);
        }
        JAGE_CHECK(report.terrain && report.far_tiles == 0);
        pause.pause_for_checks(32);
        const auto waits = jage::core::frame_load_waits().count;
        {
            const jage::core::FrameThread frame("opening a world");
            for (int i = 0; i < 2; ++i) JAGE_CHECK(rig.frame(&rig.home));
        }
        pause.resume();
        rig.stream.report(report);
        std::printf("    opening during a pause: %u far tiles, %llu refused submits\n", report.far_tiles, static_cast<unsigned long long>(pause.refused_submits()));
        JAGE_CHECK(report.far_tiles == 0 && pause.refused_submits() == 0 && jage::core::frame_load_waits().count == waits);
    })) return;
    rig.stream.report(report);
    std::printf("    far tiles after recovery: %u\n", report.far_tiles);
    JAGE_CHECK(report.far_tiles > 0 && pause.refused_submits() == 0);
}

JAGE_TEST(client_streaming, finished_chunks_go_in_at_once_in_play_and_behind_a_game_cover) {
    namespace rn = jage::renderer;
    namespace b = jage::scripting::bindings;
    Jobs jobs;
    auto device = jage::test::try_create_native_device("chunk-uploads", true);
    if (!jage::test::require_graphics_device(device != nullptr, "chunk uploads")) return;
    jage::test::TempDir dir{"chunk-uploads", false};
    constexpr std::uint32_t count = 16;
    sc::WorldSpec spec;
    spec.count_x = spec.count_z = 4;
    spec.cell = 64;
    spec.entities = spec.colliders = sc::Distribution{1, 1, 1, 1, count};
    spec.render = {JAGE_CHUNK_MODEL, JAGE_CHUNK_PICTURE};
    spec.render_copies = count;
    sc::WorldReport made;
    sc::Project project;
    std::string error;
    const bool created = sc::generate_synthetic_world(dir.path(), spec, made, error) && project.open(dir.path(), error) && made.meshes.size() == count;
    JAGE_CHECK(created);
    if (!created) return;
    {
        jage::assets::Database db(dir.path());
        JAGE_CHECK(db.open());
        db.scan();
        JAGE_CHECK(db.save());
    }
    struct Result { unsigned frames = 0; std::uint64_t bytes = 0; };
    const auto run = [&](bool covered) {
        rn::Renderer renderer(*device);
        Result result;
        const bool ok = renderer.init(error);
        JAGE_CHECK(ok);
        if (!ok) return result;
        rn::StreamedAssets assets(renderer, project);
        JAGE_CHECK(assets.start(error));
        for (std::uint32_t i = 0; i < count; ++i) assets.want(i, std::span(&made.meshes[i], 1));
        for (const jage::test::HangDeadline deadline; assets.counters().ready < count && deadline.open();) jage::platform::sleep_ns(200'000);
        for (const jage::test::HangDeadline deadline; assets.counters().copies_in_flight != 0 && deadline.open();) jage::platform::sleep_ns(200'000);
        JAGE_CHECK(assets.counters().ready == count);
        if (covered) b::begin_cover();
        const auto began = jage::platform::monotonic_ns();
        for (const jage::test::HangDeadline deadline; assets.counters().in_flight != 0 && deadline.open();) {
            const auto limits = pl::frame_uploads(false, false);
            JAGE_CHECK(limits.unbounded == covered && !limits.whole);
            assets.upload(limits.time(16'666'667, 0));
            ++result.frames;
        }
        const double seconds = static_cast<double>(jage::platform::monotonic_ns() - began) / 1e9;
        if (covered) b::end_cover();
        JAGE_CHECK(!pl::frame_uploads(false, false).unbounded);
        const auto stats = assets.counters();
        JAGE_CHECK(stats.failed == 0 && stats.bound == count);
        for (std::uint32_t i = 0; i < count; ++i) JAGE_CHECK(assets.ready(i));
        result.bytes = stats.upload_bytes;
        std::printf("    %u chunks %s: %u frames, %.6f s at 60 Hz, %.6f s wall, %llu bytes\n", count, covered ? "covered" : "in play",
                    result.frames, static_cast<double>(result.frames) / 60, seconds, static_cast<unsigned long long>(result.bytes));
        return result;
    };
    const Result play = run(false), cover = run(true);
    const bool loaders = device->capabilities().binding != jage::rhi::BindingModel::TextureSlots;
    JAGE_CHECK(play.bytes == cover.bytes && play.bytes != 0 && (!loaders || (play.frames == 1 && cover.frames == 1)));
}

JAGE_TEST(client_streaming, an_upload_step_has_what_its_frame_leaves) {
    constexpr std::int64_t kPeriod = 16'000'000;
    const auto still = pl::frame_uploads(true, false), moving = pl::frame_uploads(true, false, true), wait = pl::frame_uploads(false, true), play = pl::frame_uploads(false, false);
    JAGE_CHECK(still.unbounded && still.time(kPeriod, 35'000'000).left_ns == jage::renderer::FrameTime::kWhole && still.time(kPeriod, 0).covered);
    JAGE_CHECK(!wait.unbounded && wait.time(kPeriod, 35'000'000).left_ns == jage::renderer::FrameTime::kWhole && wait.time(kPeriod, 0).covered);
    JAGE_CHECK(moving.unbounded && moving.time(kPeriod, 5'000'000).left_ns == 11'000'000 && moving.time(kPeriod, 5'000'000).covered);
    JAGE_CHECK(!play.unbounded && play.time(kPeriod, 5'000'000).left_ns == 11'000'000 && !play.time(kPeriod, 5'000'000).covered);
    JAGE_CHECK(play.time(kPeriod, 35'000'000).left_ns == 2'000'000);  // a late frame gives an eighth
}

JAGE_TEST(client_streaming, a_character_moved_far_in_the_hosts_world_takes_no_step_before_its_ground_is_in) {
    Rig rig;
    if (!rig.start()) return;
    const e::Entity body = rig.home.create<sc::Transform, sc::LocalToWorld, jage::physics::CharacterMotor>();
    rig.home.get<sc::Transform>(body)->position = {0, 2, kCell / 2};
    rig.put(body, 1);
    const st::Residency& chunks = *rig.stream.residency();
    const jage::test::HangDeadline start;
    for (int i = 0; start.open() && (i < 3 || !chunks.settled()); ++i) JAGE_CHECK(rig.frame(&rig.home));
    JAGE_CHECK(chunks.activated(1) && !rig.stream.holds_steps());
    // the character beside the camera's chunk, a walk back under the camera, both to a chunk that is read but not in, the camera a frame before
    struct Move { std::uint32_t camera, body; bool jump, read; int after; };
    for (const Move m : {Move{6, 7, true, false, 0}, Move{6, 6, false, false, 0}, Move{8, 8, true, true, 0}, Move{1, 1, true, false, 1}}) {
        JAGE_CHECK((chunks.state(m.body) == st::ChunkState::Loaded) == m.read && chunks.activated(m.body) == !m.jump);
        rig.put(rig.camera, m.camera);
        int held = 0, fell = 0, told = 0, frames = 0;
        const jage::test::HangDeadline moved;
        for (; moved.open(); ++frames) {
            if (frames == m.after) rig.put(body, m.body);
            JAGE_CHECK(rig.frame(&rig.home));
            const bool holds = rig.stream.holds_steps(), in = chunks.activated(m.body), loading = rig.stream.loading(&rig.home);
            held += holds ? 1 : 0;
            fell += frames >= m.after && !holds && !rig.stands(m.body) ? 1 : 0;
            told += loading ? 1 : 0;
            if (frames > 2 && in && !holds && !loading && chunks.settled()) break;
        }
        std::printf("    camera to chunk %u, character to %u: %d frames held, %d steps without ground, %d frames loading\n", m.camera, m.body, held, fell, told);
        JAGE_CHECK(moved.open() && fell == 0 && (held == 0 || m.jump) && (told == 0 || !m.read));
    }
}

namespace { struct BakeProbe { float v = 0; }; }
namespace jage::schema { void set_drain_bound_for_tests(std::int64_t ns) noexcept; }
// Bug: a start that waited for the project's own bakes held the types, which the bakes read too: one that changed meanwhile was refused.
JAGE_TEST(client_streaming, a_type_changes_while_a_start_waits_for_the_worlds_bakes) {
    const Jobs jobs;
    const jage::test::TempDir dir("player-bakes-and-types", false);
    sc::WorldSpec spec;
    spec.count_x = 4;
    spec.count_z = 1;
    spec.cell = static_cast<std::uint32_t>(kCell);
    spec.entities = spec.colliders = sc::Distribution{1, 1, 1, 1, 4};
    sc::WorldReport made;
    sc::Project project, own;
    std::string error, why;
    st::PackResult later;
    const bool packed = sc::generate_synthetic_world(dir.path(), spec, made, error) && project.open(dir.path(), error) && own.open(dir.path(), error) &&
                        st::pack_world(project, "world", st::PackageTarget::Client, 0, later, error, 0, nullptr, true) && later.pending != nullptr;
    JAGE_CHECK(packed);
    if (!packed) { std::printf("    %s\n", error.c_str()); return; }
    pl::PreparedWorld files;
    std::atomic<bool> begun{false};
    bool ready = false, taken = true;
    std::thread start([&] { begun = true; ready = pl::prepare_world({.project = &own, .world = "world"}, files, why); });
    while (!begun) jage::platform::sleep_ns(1'000'000);
    jage::platform::sleep_ns(100'000'000);
    jage::schema::set_drain_bound_for_tests(2'000'000'000);
    for (const double most : {1.0, 2.0}) {
        jage::schema::Type changed = jage::schema::declare<BakeProbe>("PlayerBakeProbe", 1, true, false, [](jage::schema::Builder<BakeProbe>& b) {
            b.internal();
            JAGE_FIELD(v).range(0, 1);
        }, {});
        changed.fields[0].max = most;
        taken = jage::schema::register_type(std::move(changed)) && taken;
    }
    jage::schema::set_drain_bound_for_tests(0);
    later.pending->start();
    later.pending->wait();
    start.join();
    if (!ready) std::printf("    %s\n", why.c_str());
    JAGE_CHECK(taken && ready);
}

// The ground alone holds the first step and a landing: what is drawn around it comes while the game runs.
JAGE_TEST(client_streaming, the_game_steps_on_its_ground_while_the_chunks_around_it_are_still_read) {
    Rig rig;
    const e::Entity body = character_in(rig.home, 1);
    const auto runs_on = [&](std::uint32_t chunk) {
        int held = 0;
        for (int i = 0; i < 30; ++i) { JAGE_CHECK(rig.frame(&rig.home)); held += rig.stream.holds_steps() || rig.stream.waits_for_ground() ? 1 : 0; }
        std::printf("    chunk %u: %d of 30 steps held, ground alone %d, loading %d, %.2f of it in\n", chunk, held, rig.ground_alone(chunk), rig.stream.loading(&rig.home), static_cast<double>(rig.stream.progress()));
        return held == 0 && rig.ground_alone(chunk) && rig.stream.loading(&rig.home) && rig.stream.progress() < 1;
    };
    {
        const HeldReads far([](std::uint32_t unit) { return unit % 12 == 1; });
        if (!rig.start()) return;
        JAGE_CHECK(runs_on(1));
    }
    const st::Residency& chunks = *rig.stream.residency();
    JAGE_CHECK(rig.settle() && chunks.activated(0) && chunks.activated(1) && chunks.activated(2) && rig.stream.progress() == 1);
    {
        const HeldReads far([](std::uint32_t unit) { return unit % 12 == 6; });
        rig.put(rig.camera, 6);
        rig.put(body, 6);
        int held = 0, fell = 0;
        const jage::test::HangDeadline lands;
        do {
            JAGE_CHECK(rig.frame(&rig.home));
            const bool holds = rig.stream.holds_steps();
            held += holds ? 1 : 0;
            fell += (!holds && !rig.stands(6)) || rig.stream.waits_for_ground() != holds ? 1 : 0;
        } while (lands.open() && (rig.stream.holds_steps() || !rig.stands(6)));
        std::printf("    landed after %d held frames, %d steps without ground\n", held, fell);
        JAGE_CHECK(lands.open() && held > 0 && fell == 0 && runs_on(6));
    }
    JAGE_CHECK(rig.settle() && chunks.activated(5) && chunks.activated(6) && chunks.activated(7));
    // a source at the landing place before the body comes: nothing is left to wait for
    const e::Entity ahead = rig.home.create<sc::Transform, sc::LocalToWorld, st::StreamingSource>();
    rig.home.get<sc::Transform>(ahead)->position = {0, 10, kCell / 2};
    rig.put(ahead, 10);
    JAGE_CHECK(rig.settle() && chunks.activated(6) && chunks.activated(10));
    rig.put(rig.camera, 10);
    rig.put(body, 10);
    int held = 0;
    for (int i = 0; i < 10; ++i) { JAGE_CHECK(rig.frame(&rig.home)); held += rig.stream.holds_steps() || rig.stream.loading(&rig.home) ? 1 : 0; }
    JAGE_CHECK(held == 0);
}

// Bug: a probe whose render a script asked for while its ground was still read held the bare background for ever. The camera and the
// probe stand in a chunk the streaming has not read: the render comes with the ground, once.
JAGE_TEST(client_streaming, a_probe_render_waits_for_the_ground_that_is_still_read) {
    namespace rn = jage::renderer;
    Rig rig;
    rig.terrain = 65;
    if (!rig.start() || !rig.settle()) return;
    constexpr std::uint32_t kFar = 8;
    const auto probe_in = [&](std::uint32_t chunk) {
        const e::Entity made = rig.home.create<sc::Transform, sc::LocalToWorld, rn::ReflectionProbe>();
        rig.home.get<sc::Transform>(made)->position = {kCell * (static_cast<float>(chunk) + 0.5f), 200, kCell / 2};
        rn::ReflectionProbe& pr = *rig.home.get<rn::ReflectionProbe>(made);
        pr.type = rn::ReflectionProbeType::Realtime; pr.refresh_mode = rn::ReflectionProbeRefreshMode::ViaScripting;
        pr.time_slicing = rn::ReflectionProbeTimeSlicing::NoTimeSlicing; pr.resolution = 16;
        pr.clear_flags = rn::ReflectionProbeClearFlags::SolidColor; pr.background = {0, 0, 1, 1};
        return made;
    };
    rn::RenderSettings s;
    s.width = 64; s.height = 36; s.msaa = 1; s.post = false;
    std::vector<std::uint8_t> px;
    std::string error;
    std::uint32_t faces = 0;
    const auto frame = [&] {
        JAGE_CHECK(rig.frame(&rig.home) && rig.renderer->render_to_image(rig.home, s, px, error));
        faces += rig.renderer->stats().probe_faces;
    };
    // a render waits 20 s for its ground, so another probe on ground that is in has every program made before
    const e::Entity ready = probe_in(1);
    rig.home.advance_tick();
    for (int i = 0; i < 4; ++i) frame();
    std::uint32_t id = rig.renderer->render_reflection_probe(ready.id());
    for (const jage::test::HangDeadline programs(kProgramSeconds); programs.open() && !rig.renderer->reflection_probe_finished(id);) frame();
    JAGE_CHECK(rig.renderer->reflection_probe_finished(id) && faces == 6);
    rig.home.destroy(ready);
    faces = 0;
    const e::Entity p = probe_in(kFar);
    {
        const HeldReads held(nullptr);
        rig.put(rig.camera, kFar);
        rig.home.advance_tick();
        for (int i = 0; i < 4; ++i) frame();
        id = rig.renderer->render_reflection_probe(p.id());
        for (int i = 0; i < 6; ++i) frame();
        std::printf("    the chunk is %s: %u faces drawn\n", rig.stream.residency()->state(kFar) == st::ChunkState::Loading ? "read" : "not read", faces);
        JAGE_CHECK(faces == 0 && !rig.renderer->reflection_probe_finished(id) && rig.renderer->reflection_probes_come());
    }
    const jage::test::HangDeadline comes;
    while (comes.open() && !rig.renderer->reflection_probe_finished(id)) frame();
    for (int i = 0; i < 20; ++i) frame();
    rn::ReflectionProbeReadback read;
    JAGE_CHECK(rig.renderer->read_reflection_probe(p.id(), read) && read.has_content);
    const std::array<float, 3> down = rn::test::chain_texel(read, 0.05f, -1, 0.05f), up = rn::test::chain_texel(read, 0.05f, 1, 0.05f);
    std::printf("    %u faces, %.3f %.3f %.3f below the probe, %.3f %.3f %.3f above it\n", faces, static_cast<double>(down[0]), static_cast<double>(down[1]), static_cast<double>(down[2]), static_cast<double>(up[0]),
                static_cast<double>(up[1]), static_cast<double>(up[2]));
    JAGE_CHECK(comes.open() && faces == 6 && down[2] < 0.8f && down[1] > 0.01f && up[2] > 0.9f);
}

// Bug: a body that walked to a chunk that was still read stepped into it and fell.
JAGE_TEST(client_streaming, a_body_on_its_way_to_ground_that_is_still_read_stands_before_the_border) {
    Rig rig;
    const e::Entity body = character_in(rig.home, 1);
    if (!rig.start()) return;
    const st::Residency& chunks = *rig.stream.residency();
    const auto walk_to = [&](std::uint32_t chunk) {
        rig.put(rig.camera, chunk);
        rig.put(body, chunk);
        const jage::test::HangDeadline walks;
        do { JAGE_CHECK(rig.frame(&rig.home)); } while (walks.open() && !chunks.activated(chunk + (chunk < 5 ? 1 : 0)));
    };
    for (std::uint32_t c = 2; c < 4; ++c) walk_to(c);
    JAGE_CHECK(rig.settle() && chunks.state(5) == st::ChunkState::Loaded);
    pl::StreamingReport before, report;
    rig.stream.report(before);  // the walk so far can have met a late chunk too
    {
        const HeldReads all(nullptr);
        for (std::uint32_t c = 4; c < 6; ++c) walk_to(c);
        rig.home.get<jage::physics::CharacterMotor>(body)->velocity = {10, 0, 0};
        int early = 0, held = 0;
        for (int i = 0; i < 10; ++i) { JAGE_CHECK(rig.frame(&rig.home)); early += rig.stream.holds_steps() ? 1 : 0; }
        rig.home.get<sc::Transform>(body)->position.x = 6 * kCell - 2;
        for (int i = 0; i < 10; ++i) { JAGE_CHECK(rig.frame(&rig.home)); held += rig.stream.holds_steps() && rig.stream.waits_for_ground() && rig.stream.loading(&rig.home) ? 1 : 0; }
        rig.stream.report(report);
        std::printf("    %d of 10 steps held 32 m before the late chunk, %d of 10 held 2 m before it at 10 m/s; %llu late grounds\n", early, held, static_cast<unsigned long long>(report.ground_holds - before.ground_holds));
        JAGE_CHECK(early == 0 && held == 10 && report.ground_holds == before.ground_holds + 1 && !rig.stands(6));
    }
    const jage::test::HangDeadline comes;
    do { JAGE_CHECK(rig.frame(&rig.home)); } while (comes.open() && rig.stream.holds_steps());
    JAGE_CHECK(comes.open() && rig.stands(6));
    rig.home.get<sc::Transform>(body)->position.x = 6 * kCell + 2;
    JAGE_CHECK(rig.frame(&rig.home) && !rig.stream.holds_steps());
}

// Bug: ground was looked up at the Transform's numbers, so a move of the origin was a jump that held the game, and a landing after it fell.
JAGE_TEST(client_streaming, a_moved_origin_is_no_jump_and_a_landing_after_it_waits_for_its_ground) {
    Rig rig;
    sc::set_world_space(rig.home, sc::WorldSpace::Flat);
    JAGE_CHECK(jage::geo::rebase_origin_immediate(rig.home, {0, 0, 0}));
    const e::Entity body = character_in(rig.home, 1);
    if (!rig.start()) return;
    const st::Residency& chunks = *rig.stream.residency();
    rig.put(rig.camera, 8);
    rig.put(body, 8);
    const jage::test::HangDeadline leaves;
    do { JAGE_CHECK(rig.settle()); } while (leaves.open() && (!chunks.activated(8) || chunks.activated(0) || chunks.requested(0)));
    pl::StreamingReport before, report;
    rig.stream.report(before);
    rig.origin = 8 * kCell;
    JAGE_CHECK(jage::geo::rebase_origin_immediate(rig.home, {static_cast<double>(rig.origin), 0, 0}) && rig.home.get_read<sc::Transform>(body)->position.x == kCell / 2);
    auto* assets = rig.stream.assets();
    JAGE_CHECK(assets != nullptr);
    if (assets) {
        const jage::renderer::StreamedAssets::Place place{rig.home.id(), 0, static_cast<double>(kCell) / 2, static_cast<double>(kCell) / 2, true};
        JAGE_CHECK(assets->ready(place, jage::renderer::LoadDetail::Coarse));
        JAGE_CHECK(assets->wait(place, jage::renderer::LoadDetail::Whole).is_ready());
    }
    int held = 0, fell = 0;
    for (int i = 0; i < 10; ++i) { JAGE_CHECK(rig.frame(&rig.home)); held += rig.stream.holds_steps() || rig.stream.loading(&rig.home) ? 1 : 0; }
    rig.stream.report(report);
    std::printf("    %d of 10 steps held after the move, %llu jumps\n", held, static_cast<unsigned long long>(report.jumps - before.jumps));
    JAGE_CHECK(leaves.open() && held == 0 && report.jumps == before.jumps && chunks.activated(8));
    rig.put(rig.camera, 2);
    rig.put(body, 2);
    held = 0;
    const jage::test::HangDeadline lands;
    do {
        JAGE_CHECK(rig.frame(&rig.home));
        held += rig.stream.holds_steps() ? 1 : 0;
        fell += !rig.stream.holds_steps() && !rig.stands(2) ? 1 : 0;
    } while (lands.open() && (rig.stream.holds_steps() || !rig.stands(2)));
    rig.stream.report(report);
    std::printf("    landed after %d held frames, %d steps without ground\n", held, fell);
    JAGE_CHECK(lands.open() && held > 0 && fell == 0 && report.jumps == before.jumps + 1);
}

JAGE_TEST(client_streaming, a_layer_that_turns_on_around_a_joined_body_opens_no_loading_screen) {
    std::int64_t now = 0;
    rp::LocalHostOptions options;
    options.clients = 1;
    options.clock = [&now] { return now; };
    options.setup = [](rp::Session& s) { if (rp::ClientReplication* c = s.client()) s.world().add(c->connection(), e::type_id<rp::NetInGame>()); };
    rp::LocalHost host(options);
    Rig rig;
    if (!rig.start()) return;
    rp::ServerReplication& server = *host.server().server();
    e::World& joined = host.client(0).world();
    const std::uint8_t off[] = {2, 0}, on[] = {2, 2};
    server.set_layer_states(off);
    (void)camera_in(joined, 1);
    const st::Residency& chunks = *rig.stream.residency();
    const std::uint32_t trees = rig.stream.index()->unit_of(1, 1);
    JAGE_CHECK(trees != 1 && rig.stream.index()->unit_present(trees));
    const auto frame = [&] {
        host.update(now += 1'000'000'000 / 60);
        JAGE_CHECK(rig.frame(&joined));
        return rig.stream.loading(&joined);
    };
    int opening = 0;
    const jage::test::HangDeadline opens;
    while (opens.open() && (frame() || host.client(0).client()->layer_states().size() != std::size(off) || !chunks.settled())) ++opening;
    JAGE_CHECK(opening > 0 && opens.open() && chunks.activated(1) && !chunks.activated(trees));
    server.set_layer_states(on);
    int told = 0, frames = 0;
    const jage::test::HangDeadline grows;
    for (; grows.open() && !chunks.activated(trees); ++frames) told += frame() ? 1 : 0;
    pl::StreamingReport report;
    rig.stream.report(report);
    std::printf("    the layer's trees are in after %d frames, %d of them loading; %llu changes of world, %llu jumps\n", frames, told, static_cast<unsigned long long>(report.world_changes),
                static_cast<unsigned long long>(report.jumps));
    JAGE_CHECK(chunks.activated(trees) && told == 0 && report.world_changes == 1 && report.jumps == 0);
    // a second source far away, without a body: its chunks come, and the prediction goes on
    const e::Entity ahead = joined.create<sc::Transform, sc::LocalToWorld, st::StreamingSource>();
    joined.get<sc::Transform>(ahead)->position = {kCell * 8.5f, 10, kCell / 2};
    int stood = 0;
    const jage::test::HangDeadline comes;
    while (comes.open() && (frame() || !chunks.activated(8))) stood += rig.stream.waits_for_ground() ? 1 : 0;
    JAGE_CHECK(chunks.activated(8) && stood == 0);
}

// Bug: the slice that brings the first ground in began before the wait for the render thread, so where a frame drew longer than the slice no chunk came in and the start stood.
JAGE_TEST(client_streaming, a_start_whose_frames_draw_longer_than_the_slice_gets_its_ground) {
    Rig rig;
    rig.gate_ns = 12'000'000;
    if (!rig.start()) return;
    JAGE_CHECK(rig.stream.residency()->activated(1));
}

namespace {
namespace an = jage::animation;

// An object of a chunk whose graph lifts its bone object "Hip" by half a metre a second, for eight seconds; the graph finds the bone by its name.
struct Lifted {
    static constexpr std::uint32_t kChunk = 6;
    std::uint64_t body = 0, hip = 0;

    explicit Lifted(Rig& rig) {
        rig.changes = [this, &rig] { return write(rig.dir.path()) && (jage::scripting::bindings::bind_project_root(rig.project.resolved_root()), true); };
    }
    ~Lifted() { an::set_lod_view_source({}); jage::scripting::bindings::bind_project_root(nullptr); }
    Lifted(const Lifted&) = delete;
    Lifted& operator=(const Lifted&) = delete;

    bool write(const std::string& dir) {
        namespace p = jage::platform;
        namespace j = jage::core::json;
        an::ClipSource lift;
        lift.name = "Lift";
        lift.duration = 8;
        lift.settings.loop = true;
        an::BoneCurves hips;
        hips.bone = "Hip";
        hips.has_t = true;
        for (int axis = 0; axis < 3; ++axis) {
            const float slope = axis == 1 ? 0.5f : 0.0f;
            hips.t[axis].keys = {{0, 0, slope, slope, false}, {8, 8 * slope, slope, slope, false}};
        }
        lift.bones.push_back(hips);
        if (!p::create_directories(p::join(dir, "assets")) || !p::write_text(p::join(dir, "assets/lift.clip.json"), j::write(an::clip_to_json(lift)))) return false;
        jage::assets::Database db(dir);
        if (!db.open()) return false;
        db.scan();
        const auto clip = db.find_path("lift.clip.json");
        if (clip == nullptr) return false;
        an::Graph graph;
        graph.name = "Lift";
        graph.motions.resize(1);
        graph.motions[0].name = "Lift";
        graph.motions[0].clip = clip->id.str();
        graph.layers.resize(1);
        graph.layers[0].name = "Base";
        graph.layers[0].machines.resize(1);
        graph.layers[0].machines[0].name = graph.layers[0].machines[0].path = "Base";
        graph.layers[0].machines[0].states = {0};
        graph.layers[0].machines[0].default_state = 0;
        graph.layers[0].states.resize(1);
        graph.layers[0].states[0].name = "Lift";
        graph.layers[0].states[0].path = "Base.Lift";
        graph.layers[0].states[0].motion = 0;
        if (!p::write_text(p::join(dir, "assets/lift.animgraph.json"), j::write(an::graph_to_json(graph)))) return false;
        db.scan();
        const auto stored = db.find_path("lift.animgraph.json");
        if (stored == nullptr || !db.save()) return false;
        const std::string folder = p::join(dir, "scenes/world/chunks/006_000");
        std::vector<sc::Issue> issues;
        sc::Document chunk;
        j::ParseError error;
        j::Value at, rest, animator;
        if (!chunk.load(folder, issues) || !j::parse(R"({"position": [416, 0, 32], "rotation": [0, 0, 0, 1], "scale": [1, 1, 1]})", at, error) ||
            !j::parse(R"({"position": [0, 0, 0], "rotation": [0, 0, 0, 1], "scale": [1, 1, 1]})", rest, error) || !j::parse("{\"graph\": \"" + stored->id.str() + "\", \"culling_mode\": \"CullUpdateTransforms\"}", animator, error)) return false;
        sc::Entity& root = chunk.create("Hero", {});
        const sc::LocalId parent = root.id;
        body = root.stable;
        root.components["Transform"] = at;
        root.components["Animator"] = animator;
        sc::Entity& bone = chunk.create("Hip", parent);
        hip = bone.stable;
        bone.components["Transform"] = rest;
        return chunk.save(folder, issues);
    }
    // How high the animator holds the bone in this world; below zero without one.
    float height(const e::World& w) const {
        const e::Entity at = e::find_stable(w, body), bone = e::find_stable(w, hip);
        const auto* worlds = an::presented(w).worlds;
        if (!at.valid() || !w.has(at, e::type_id<an::Animator>()) || !bone.valid() || worlds == nullptr) return -1;
        const auto posed = worlds->find(bone.id());
        return posed != worlds->end() ? posed->second.m[13] : -1;
    }
};

std::size_t names_in_chunks(const e::World& w) {
    std::size_t n = 0;
    for (const auto& a : w.archetypes()) if (a->has(e::type_id<sc::EntityName>()) && a->has(e::type_id<sc::SceneOwner>())) n += a->entity_count();
    return n;
}
}  // namespace

// Bug: a chunk's object lost its Animator on the way into the client's chunk, and with it the bones it moves by name: it stood in its rest pose, with no word about it.
JAGE_TEST(client_streaming, an_animator_comes_with_its_chunk_plays_from_its_start_and_goes_with_it) {
    Rig rig;
    Lifted lifted(rig);
    if (!rig.start()) return;
    jage::sim::Simulation sim(rig.home, 60);
    const st::Residency& chunks = *rig.stream.residency();
    const auto frame = [&] {
        JAGE_CHECK(rig.frame(&rig.home));
        if (!rig.stream.holds_steps()) (void)sim.frame(1'000'000'000 / 60);
    };
    const auto until = [&](const std::function<bool()>& done) {
        const jage::test::HangDeadline waits;
        while (waits.open() && !done()) frame();
        return waits.open();
    };
    JAGE_CHECK(until([&] { return chunks.settled() && !rig.stream.loading(&rig.home); }));
    JAGE_CHECK(!e::find_stable(rig.home, lifted.body).valid() && names_in_chunks(rig.home) == 0 && an::stats().animators == 0);
    // twice: what it left behind the first time is not what it starts from the second time
    for (int visit = 0; visit < 2; ++visit) {
        jage::core::reset_frame_load_waits();
        float first = -1;
        {
            const jage::core::FrameThread here("client-streaming");
            rig.put(rig.camera, Lifted::kChunk - 2);  // the ring reads the chunk before the camera is in it
            JAGE_CHECK(until([&] { return chunks.state(Lifted::kChunk) == st::ChunkState::Loaded; }));
            rig.put(rig.camera, Lifted::kChunk);
            JAGE_CHECK(until([&] { return (first = lifted.height(rig.home)) >= 0 || (chunks.activated(Lifted::kChunk) && !e::find_stable(rig.home, lifted.hip).valid()); }));
            for (int i = 0; i < 60; ++i) frame();
        }
        const jage::core::FrameLoadWaits waits = jage::core::frame_load_waits();
        const float later = lifted.height(rig.home);
        std::printf("    visit %d: the bone at %.3f m at first and %.3f m a second later, %u animators, %zu names in chunks, %llu waits for a file on the frame thread%s%s\n",
                    visit + 1, static_cast<double>(first), static_cast<double>(later), an::stats().animators, names_in_chunks(rig.home), static_cast<unsigned long long>(waits.count), waits.count != 0 ? ", the longest for " : "", waits.longest.c_str());
        JAGE_CHECK(first >= 0 && first < 0.1f && std::fabs(later - first - 0.5f) < 0.02f && an::stats().animators == 1);
        JAGE_CHECK(names_in_chunks(rig.home) == 1 && waits.count == 0);
        rig.put(rig.camera, 1);
        JAGE_CHECK(until([&] { return !e::find_stable(rig.home, lifted.body).valid(); }));
        for (int i = 0; i < 3; ++i) frame();
        JAGE_CHECK(an::stats().animators == 0 && names_in_chunks(rig.home) == 0);
    }
}

// The project's AnimationBudget counts the characters of the chunks as any other: one outside the view keeps its clock and takes no pose.
JAGE_TEST(client_streaming, the_animation_budget_counts_the_characters_of_the_chunks) {
    Rig rig;
    Lifted lifted(rig);
    if (!rig.start()) return;
    jage::sim::Simulation sim(rig.home, 60);
    (void)rig.home.create<an::AnimationBudget>();
    static bool seen;
    seen = false;
    an::set_lod_view_source([](e::World&) { return [](an::Vec3, float) { return an::LodProjection{10, 0.2f, seen}; }; });
    rig.put(rig.camera, Lifted::kChunk);
    const jage::test::HangDeadline comes;
    const auto frame = [&] {
        JAGE_CHECK(rig.frame(&rig.home));
        if (!rig.stream.holds_steps()) (void)sim.frame(1'000'000'000 / 60);
    };
    while (comes.open() && !rig.stream.residency()->activated(Lifted::kChunk)) frame();
    for (int i = 0; i < 30; ++i) frame();
    const an::Stats hidden = an::stats();
    seen = true;
    for (int i = 0; i < 2; ++i) frame();
    const an::Stats shown = an::stats();
    std::printf("    out of view %u ticked, %u hidden, %u posed; in view %u posed, %lld us reserved, the bone at %.3f m\n", hidden.ticked, hidden.hidden, hidden.evaluated, shown.evaluated,
                static_cast<long long>(shown.reserved_us), static_cast<double>(lifted.height(rig.home)));
    JAGE_CHECK(hidden.ticked == 1 && hidden.hidden == 1 && hidden.evaluated == 0);
    JAGE_CHECK(shown.evaluated == 1 && shown.hidden == 0 && shown.reserved_us > 0 && lifted.height(rig.home) > 0.2f);
}

// Bug: the ground's texture loaders asked a database that had gone with the start, so the first frame with relief read freed memory
JAGE_TEST(client_streaming, the_ground_makes_its_relief_after_the_starts_data_has_gone) {
    namespace rn = jage::renderer;
    Rig rig;
    rig.terrain = 65;
    rig.changes = [&rig] { return textured_ground(rig); };
    if (!rig.start() || !rig.settle()) return;
    const jage::rhi::Capabilities& caps = rig.device->capabilities();
    if (caps.binding == jage::rhi::BindingModel::TextureSlots || !caps.non_uniform_textures) return;
    JAGE_CHECK(rig.renderer->textures().find("detail.png") != 0);
    const float high = sc::synthetic_terrain_height(96, 32, sc::WorldSpec{}.seed);
    rn::GpuMaterial white;
    white.sampler = rig.renderer->textures().sampler();
    white.base_map = rig.renderer->textures().add_rgba8("relief-patch", 4, 4, std::vector<std::uint8_t>(64, 255), true);
    white.parallax_map = rig.renderer->textures().add_rgba8("relief-patch-height", 4, 4, std::vector<std::uint8_t>(64, 255), false);
    rn::GroundPatchDraw patch;
    patch.material = rig.renderer->materials().add("relief-patch", white, "lit.slang", false, false);
    patch.cuts = rn::ground_patch_cuts(std::vector<jage::schema::Vec3d>{{94, 0, 32}, {98, 0, 32}}, 3.0f);
    rig.renderer->set_ground_patches({patch});
    sc::Transform& eye = *rig.home.get<sc::Transform>(rig.camera);
    eye.position.y = high + 4;
    eye.rotation = {-0.35f, 0, 0, 0.94f};
    rn::RenderSettings s;
    s.width = 64; s.height = 36; s.msaa = 1; s.post = false; s.terrain_relief = true;
    std::vector<std::uint8_t> px;
    std::string error;
    float ground = 0, over = 0;
    bool raised = false;
    for (const jage::test::HangDeadline comes(kProgramSeconds); !raised && comes.open(); raised = rig.renderer->terrain_relief(96, 32, ground, over) && over > 0.05f)
        JAGE_CHECK(rig.frame(&rig.home) && rig.renderer->render_to_image(rig.home, s, px, error));
    std::printf("    the ground at %.2f m (%.2f in the heights), its relief %.3f m\n", static_cast<double>(ground), static_cast<double>(high), static_cast<double>(over));
    JAGE_CHECK(raised && error.empty());
}

// Bug: the land under the weather's clouds went to the player's own world alone, so a client that joined a server in the mountains drew its
// clouds as over level country and answered the game so, while the server knew the mountains
JAGE_TEST(client_streaming, a_joined_world_has_the_land_under_its_clouds) {
    std::int64_t now = 0;
    rp::LocalHostOptions options;
    options.clients = 1;
    options.clock = [&now] { return now; };
    options.setup = [](rp::Session& s) { if (rp::ClientReplication* c = s.client()) s.world().add(c->connection(), e::type_id<rp::NetInGame>()); };
    rp::LocalHost host(options);
    Rig rig;
    rig.terrain = 33;
    rig.changes = [&rig] { return textured_ground(rig); };
    if (!rig.start()) return;
    e::World& joined = host.client(0).world();
    (void)camera_in(joined, 3);
    const std::shared_ptr<const jage::weather::CloudGround> home = jage::weather::cloud_ground(rig.home);
    JAGE_CHECK(home != nullptr && jage::weather::cloud_ground(joined) == nullptr);
    const jage::test::HangDeadline comes;
    while (comes.open() && !rig.stream.residency()->activated(3)) { host.update(now += 1'000'000'000 / 60); JAGE_CHECK(rig.frame(&joined)); }
    JAGE_CHECK(jage::weather::cloud_ground(joined) == home);
}

// With a server: the joined world streams the same chunk, and its own simulation plays the character, which the server does not replicate.
JAGE_TEST(client_streaming, a_joined_world_plays_the_animator_of_a_chunk_of_its_own) {
    std::int64_t now = 0;
    rp::LocalHostOptions options;
    options.clients = 1;
    options.clock = [&now] { return now; };
    options.setup = [](rp::Session& s) { if (rp::ClientReplication* c = s.client()) s.world().add(c->connection(), e::type_id<rp::NetInGame>()); };
    rp::LocalHost host(options);
    Rig rig;
    Lifted lifted(rig);
    if (!rig.start()) return;
    e::World& joined = host.client(0).world();
    (void)camera_in(joined, Lifted::kChunk);
    const auto frame = [&] { host.update(now += 1'000'000'000 / 60); JAGE_CHECK(rig.frame(&joined)); };
    const jage::test::HangDeadline comes;
    float first = -1;
    while (comes.open() && (first = lifted.height(joined)) < 0 && !(rig.stream.residency()->activated(Lifted::kChunk) && !e::find_stable(joined, lifted.hip).valid())) frame();
    for (int i = 0; i < 60; ++i) frame();
    const float later = lifted.height(joined);
    std::printf("    in the joined world the bone is at %.3f m at first and %.3f m a second later; at home %.3f m\n", static_cast<double>(first), static_cast<double>(later), static_cast<double>(lifted.height(rig.home)));
    JAGE_CHECK(first >= 0 && std::fabs(later - first - 0.5f) < 0.05f && !e::find_stable(rig.home, lifted.body).valid());
}
