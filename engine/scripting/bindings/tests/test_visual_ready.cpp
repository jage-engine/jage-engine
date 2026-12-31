// World.IsVisualReady through the render bindings: refused inside any simulation step, answered outside every step (manual 22).
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <span>
#include <string>
#include <vector>
#include <string_view>
#include <thread>
#include <utility>

#include "jage/assets/assets.hpp"
#include "jage/assets/model.hpp"
#include "jage/assets/model_reads.hpp"
#include "jage/assets/sprite.hpp"
#include "jage/assets/image.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/core/json.hpp"
#include "jage/core/profiler.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/renderer/environment.hpp"
#include "jage/renderer/graph_materials.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/streamed_assets.hpp"
#include "jage/renderer/project_assets.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/transform.hpp"
#include "jage/schema/schema.hpp"
#include "jage/shadergraph/tools.hpp"
#include "jage/scripting/bindings.hpp"
#include "jage/scripting/scripting.hpp"
#include "jage/sim/sim.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"

struct VisualReadyMark {
    std::uint32_t value = 0;
};
JAGE_COMPONENT(VisualReadyMark, 1) { JAGE_FIELD(value); }

namespace {

namespace sc = jage::scripting;

constexpr std::uint64_t kHeldGroup = 0x1566;

struct ErrorCount {
    std::atomic<int> errors{0};
    jage::core::DiagnosticSink prev = nullptr;
    void* prev_user = nullptr;
    ErrorCount() {
        prev = jage::core::diagnostic_sink(&prev_user);
        jage::core::set_diagnostic_sink(&ErrorCount::sink, this);
    }
    ~ErrorCount() { jage::core::set_diagnostic_sink(prev, prev_user); }
    ErrorCount(const ErrorCount&) = delete;
    ErrorCount& operator=(const ErrorCount&) = delete;
    static void sink(const jage::core::Diagnostic& d, void* user) {
        if (d.severity == jage::core::Severity::Error && d.message.find("IsVisualReady") != std::string_view::npos)
            static_cast<ErrorCount*>(user)->errors.fetch_add(1, std::memory_order_relaxed);
    }
};

// A renderer bound to the scripts, on the machine's device or the null one, holding one entity of a world as a pending prefab.
struct HeldPrefab {
    std::unique_ptr<jage::rhi::Device> dev;
    std::unique_ptr<jage::renderer::Renderer> renderer;
    explicit HeldPrefab(jage::ecs::World& w, jage::ecs::Entity e) {
        jage::rhi::DeviceDesc dd;
        dd.name = "services-visual-ready";
        dev = jage::rhi::create_device(dd);
        if (dev != nullptr) renderer = std::make_unique<jage::renderer::Renderer>(*dev);
        if (renderer == nullptr) return;
        sc::bindings::bind_renderer(renderer.get(), dev.get());
        renderer->hold_entity_group(w.id(), e.id(), kHeldGroup);
    }
    ~HeldPrefab() {
        if (renderer == nullptr) return;
        renderer->release_entity_group(kHeldGroup);
        sc::bindings::bind_renderer(nullptr, nullptr);
    }
    HeldPrefab(const HeldPrefab&) = delete;
    HeldPrefab& operator=(const HeldPrefab&) = delete;
};


// A project holding a data asset, a decal material, a sky material and a material file that does not parse (it binds as the default
// material), scanned, bound to the scripts.
struct BindKinds {
    jage::test::TempDir dir{"services-assets-bind-kinds", false};
    jage::scene::Project project;
    std::uint64_t data = 0, decal = 0, sky = 0, unparsed = 0;
    BindKinds() {
        namespace p = jage::platform;
        const std::string& root = dir.path();
        std::string error;
        if (!jage::scene::Project::create(root, "kinds", error) || !project.open(root, error)) return;
        const std::string assets = p::join(root, "assets");
        if (!p::create_directories(p::join(assets, "data")) || !p::create_directories(p::join(assets, "materials"))) return;
        if (!p::write_text(p::join(assets, "data/tuning.json"), R"({"speed": 3, "names": ["sloop", "brig"]})") ||
            !p::write_text(p::join(assets, "materials/scorch.material.json"), R"({"format": "jage-material", "version": 2, "name": "Scorch", "shader": "Decal", "textures": {}})") ||
            !p::write_text(p::join(assets, "materials/sky.skybox.json"), jage::core::json::write(jage::renderer::default_sky().to_json())) ||
            !p::write_text(p::join(assets, "materials/bad.material.json"),
                           R"({"format": "jage-material", "version": 2, "name": "Bad", "shader": "Lit", "properties": {"_Metallic": 999}, "textures": {}})"))
            return;
        jage::assets::Database db(root);
        if (!db.open()) return;
        db.scan();
        if (!db.save()) return;
        const auto d = db.find_path("data/tuning.json"), m = db.find_path("materials/scorch.material.json"), s = db.find_path("materials/sky.skybox.json");
        const auto b = db.find_path("materials/bad.material.json");
        if (d == nullptr || m == nullptr || s == nullptr || b == nullptr) return;
        data = d->id.value;
        decal = m->id.value;
        sky = s->id.value;
        unparsed = b->id.value;
        sc::bindings::bind_project(root);
    }
    ~BindKinds() { sc::bindings::bind_project({}); }
    BindKinds(const BindKinds&) = delete;
    BindKinds& operator=(const BindKinds&) = delete;
    [[nodiscard]] bool ok() const { return data != 0 && decal != 0 && sky != 0 && unparsed != 0; }
};

// A project of a sheet of two 16 x 16 frames one atlas packs and a Single icon outside it, scanned, bound to the scripts.
struct BindSprites {
    jage::test::TempDir dir{"services-assets-bind-sprites", false};
    std::uint64_t frame = 0, atlas = 0, icon = 0;
    BindSprites() {
        namespace p = jage::platform;
        namespace a = jage::assets;
        const std::string& root = dir.path();
        std::string error;
        if (!jage::scene::Project::create(root, "sprites", error) || !p::create_directories(p::join(root, "assets/sheet")) || !p::create_directories(p::join(root, "assets/loose"))) return;
        const auto png = [](std::uint32_t w) {
            a::Image img;
            img.width = w; img.height = 16; img.format = a::PixelFormat::RGBA8; img.srgb = true;
            img.pixels.assign(static_cast<std::size_t>(w) * 16u * 4u, 200);
            return a::encode_png(img);
        };
        if (!p::write_file(p::join(root, "assets/sheet/frames.png"), png(32)) || !p::write_file(p::join(root, "assets/loose/icon.png"), png(16)) ||
            !p::write_text(p::join(root, "assets/sheet/frames.spriteatlas.json"), R"({"include": ["sheet"], "compression": "none", "filter_mode": "point"})"))
            return;
        a::Database db(root);
        if (!db.open()) return;
        db.scan();
        const auto set = [&](std::string_view path, std::string_view settings) {
            jage::core::json::Value v;
            jage::core::json::ParseError pe;
            const auto rec = db.find_path(path);
            return rec != nullptr && jage::core::json::parse(settings, v, pe) && db.set_entry_settings(rec->id, v);
        };
        if (!set("sheet/frames.png", R"({"sprite_mode": "multiple", "pixels_per_unit": 16, "filter_mode": "point", "sprites": [{"name": "f0", "rect": [0, 0, 16, 16]}, {"name": "f1", "rect": [16, 0, 16, 16]}]})") ||
            !set("loose/icon.png", R"({"sprite_mode": "single", "pixels_per_unit": 16, "filter_mode": "point"})"))
            return;
        db.scan();
        if (!db.save()) return;
        const auto sheet = db.find_path("sheet/frames.png"), doc = db.find_path("sheet/frames.spriteatlas.json"), loose = db.find_path("loose/icon.png");
        if (sheet == nullptr || doc == nullptr || loose == nullptr) return;
        frame = a::AssetId::sub(sheet->id, a::sprite_subasset_name("f1")).value;
        atlas = doc->id.value;
        icon = loose->id.value;
        sc::bindings::bind_project(root);
    }
    ~BindSprites() { sc::bindings::bind_project({}); }
    BindSprites(const BindSprites&) = delete;
    BindSprites& operator=(const BindSprites&) = delete;
    [[nodiscard]] bool ok() const { return frame != 0 && atlas != 0 && icon != 0; }
};

// One Assets.Bind handle per id until it is done (a hang limit), then its Failed count and Assets.IsBound.
struct BindAnswer {
    std::uint32_t pending = 0, failed = 0;
    std::int32_t bound = 0;
};
BindAnswer bind_one(std::uint64_t id, jage::renderer::StreamedAssets* streamer) {
    const std::uint64_t ids[1] = {id};
    const std::uint64_t h = sc::api().assets_bind(ids, 1);
    BindAnswer a;
    a.pending = sc::api().assets_bind_state(h, &a.failed);
    for (const jage::test::HangDeadline deadline; a.pending != 0 && streamer != nullptr && deadline.open(); a.pending = sc::api().assets_bind_state(h, &a.failed)) {
        streamer->upload();
        jage::platform::sleep_ns(500'000);
    }
    a.bound = sc::api().asset_bound(id);
    sc::api().assets_bind_release(h);
    return a;
}

}  // namespace

JAGE_TEST(visual_ready, a_simulation_system_asking_about_another_world_is_refused) {
    jage::ecs::World a, b;
    const jage::ecs::Entity eb = b.create();
    const HeldPrefab held(b, eb);
    JAGE_CHECK(held.renderer != nullptr);
    JAGE_CHECK(sc::api().entity_visual_ready(sc::handle(b), eb.id()) == 0);  // outside every step: the real answer
    const ErrorCount cap;
    struct Probe { JageWorld* b; std::uint64_t eb; int ran = 0, ready = -1; } probe{sc::handle(b), eb.id()};
    jage::sim::Simulation sim(a);
    jage::sim::System sd;
    sd.name = "test.visual_ready.other_world";
    sd.group = jage::sim::Group::Simulation;
    sd.user = &probe;
    sd.main = [](jage::ecs::World&, const jage::sim::Tick&, void* u) {
        auto* p = static_cast<Probe*>(u);
        ++p->ran;
        p->ready = sc::api().entity_visual_ready(p->b, p->eb);
    };
    (void)sim.add(sd);
    (void)sim.step_once();
    std::printf("world B asked from world A's simulation system: %d, errors %d\n", probe.ready, cap.errors.load());
    JAGE_CHECK(probe.ran == 1 && probe.ready == 1 && cap.errors.load() == 1);
}

JAGE_TEST(visual_ready, a_thread_outside_every_step_is_answered_while_another_world_steps_on_another_thread) {
    jage::schema::record_owner_thread();
    jage::ecs::World own;
    const jage::ecs::Entity e = own.create();
    const HeldPrefab held(own, e);
    JAGE_CHECK(held.renderer != nullptr);
    const ErrorCount cap;
    struct Handshake { std::atomic<bool> stepping{false}, asked{false}, waited{false}; } hs;
    std::thread stepper([&hs] {
        jage::ecs::World a;
        jage::sim::Simulation sim(a);
        jage::sim::System sd;
        sd.name = "test.visual_ready.blocking_step";
        sd.group = jage::sim::Group::Simulation;
        sd.user = &hs;
        sd.main = [](jage::ecs::World&, const jage::sim::Tick&, void* u) {
            auto* h = static_cast<Handshake*>(u);
            h->stepping.store(true, std::memory_order_release);
            for (const jage::test::HangDeadline deadline; !h->asked.load(std::memory_order_acquire) && deadline.open();) std::this_thread::yield();
            h->waited.store(h->asked.load(std::memory_order_acquire), std::memory_order_release);
        };
        (void)sim.add(sd);
        (void)sim.step_once();
    });
    for (const jage::test::HangDeadline deadline; !hs.stepping.load(std::memory_order_acquire) && deadline.open();) std::this_thread::yield();
    const bool stepping = hs.stepping.load(std::memory_order_acquire);
    const std::int32_t ready = sc::api().entity_visual_ready(sc::handle(own), e.id());
    hs.asked.store(true, std::memory_order_release);
    stepper.join();
    std::printf("own world asked while another world steps on another thread: %d, errors %d\n", ready, cap.errors.load());
    JAGE_CHECK(stepping && hs.waited.load());
    JAGE_CHECK(ready == 0 && cap.errors.load() == 0);
}

JAGE_TEST(visual_ready, a_chunk_system_of_a_step_on_a_worker_is_refused) {
    jage::jobs::start(4);
    {
        jage::ecs::World a, b;
        const jage::ecs::Entity eb = b.create();
        const HeldPrefab held(b, eb);
        JAGE_CHECK(held.renderer != nullptr);
        for (int i = 0; i < 8192; ++i) (void)a.create<VisualReadyMark>();
        jage::ecs::Query q(a, jage::ecs::QueryDesc{{jage::ecs::type_id<VisualReadyMark>()}, {}, {}, {}, false});
        JAGE_CHECK(q.chunks().size() >= 2);
        a.set_phase_execution(jage::ecs::PhaseExecution::Parallel);
        const ErrorCount cap;
        struct Probe {
            JageWorld* b;
            std::uint64_t eb;
            std::thread::id stepping;
            std::atomic<int> off_thread{0}, answered{0}, calls{0};
        } probe{sc::handle(b), eb.id(), std::this_thread::get_id()};
        jage::sim::Simulation sim(a);
        jage::sim::System sd;
        sd.name = "test.visual_ready.chunks";
        sd.group = jage::sim::Group::Simulation;
        sd.query = &q;
        sd.reads = {jage::ecs::type_id<VisualReadyMark>()};
        sd.user = &probe;
        sd.each = [](jage::ecs::World&, jage::ecs::ChunkView&, const jage::sim::Tick&, void* u) {
            auto* p = static_cast<Probe*>(u);
            p->calls.fetch_add(1, std::memory_order_relaxed);
            if (std::this_thread::get_id() == p->stepping) {
                // the stepping thread's chunk waits until a worker has asked, so one call surely runs off this thread
                for (const jage::test::HangDeadline deadline; p->off_thread.load(std::memory_order_acquire) == 0 && deadline.open();) std::this_thread::yield();
                return;
            }
            if (sc::api().entity_visual_ready(p->b, p->eb) != 1) p->answered.fetch_add(1, std::memory_order_relaxed);
            p->off_thread.fetch_add(1, std::memory_order_release);
        };
        (void)sim.add(sd);
        (void)sim.step_once();
        std::printf("chunk calls %d, %d on a worker, %d answered, errors %d\n", probe.calls.load(), probe.off_thread.load(), probe.answered.load(), cap.errors.load());
        JAGE_CHECK(probe.off_thread.load() >= 1 && probe.answered.load() == 0 && cap.errors.load() == 1);
    }
    jage::jobs::stop();
}

// IsVisualReady of an entity whose MeshRenderer code wrote: 0 on the frame of the write and while a kept row draws, 1 once its ids
// are bound, and 1 for an id whose read ended (manual 22).
JAGE_TEST(visual_ready, a_code_named_asset_is_not_ready_until_it_is_bound_or_its_read_ended) {
    jage::renderer::link_renderer_components();
    jage::scene::link_builtin_components();
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("services-visual-ready-assets");
    std::unique_ptr<jage::renderer::Renderer> r = dev != nullptr ? std::make_unique<jage::renderer::Renderer>(*dev) : nullptr;
    std::string error;
    if (r != nullptr && !r->init(error)) r.reset();
    if (!jage::test::require_graphics_device(r != nullptr, "visual ready of code-named assets")) return;
    const bool own_jobs = !jage::jobs::started();
    if (own_jobs) jage::jobs::start();
    constexpr std::uint64_t kMesh = 0x5e1ea5e0000015b0ull, kNext = 0x5e1ea5e0000015b1ull;
    jage::ecs::World w;
    const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<jage::renderer::MeshRenderer>()};
    const jage::ecs::Entity e = w.create(types);
    w.get<jage::scene::Transform>(e)->position = {0, 0, -4};
    std::vector<std::uint64_t> wanted;
    sc::bindings::bind_renderer(r.get(), dev.get());
    r->set_await_assets(true);
    r->set_asset_awaiter([&wanted](std::span<const std::uint64_t> ids) { wanted.insert(wanted.end(), ids.begin(), ids.end()); });
    jage::renderer::RenderSettings rs;
    rs.width = rs.height = 16;
    const auto frame = [&] { std::vector<std::uint8_t> px; w.advance_tick(); return r->render_to_image(w, rs, px, error); };
    w.get<jage::renderer::MeshRenderer>(e)->mesh.id = kMesh;
    const std::int32_t at_write = sc::api().entity_visual_ready(sc::handle(w), e.id());
    JAGE_CHECK(frame());
    r->bind_mesh(kMesh, r->meshes().add_primitive("visual-ready/cube", jage::renderer::make_cube(1)));
    const std::int32_t bound = sc::api().entity_visual_ready(sc::handle(w), e.id());
    r->finish_awaited_asset(kMesh, true);
    JAGE_CHECK(frame());
    w.get<jage::renderer::MeshRenderer>(e)->mesh.id = kNext;  // drawn before: its row keeps the cube while kNext binds
    JAGE_CHECK(frame());
    const std::int32_t kept = sc::api().entity_visual_ready(sc::handle(w), e.id());
    r->finish_awaited_asset(kNext, false);  // its read failed: ended
    JAGE_CHECK(frame());
    const std::int32_t ended = sc::api().entity_visual_ready(sc::handle(w), e.id());
    std::printf("IsVisualReady: at the write %d, bound %d, kept row %d, ended %d; wanted %zu\n", at_write, bound, kept, ended, wanted.size());
    JAGE_CHECK(at_write == 0 && bound == 1 && kept == 0 && ended == 1 && wanted.size() == 2);
    r->set_asset_awaiter({});
    sc::bindings::bind_renderer(nullptr, nullptr);
    r.reset();
    if (own_jobs) jage::jobs::stop();
}

// Assets.Bind through the render bindings where nothing binds off the frame: bound at the call and done, each id pinned per handle
// until its release; a script unit that leaves (an unload, a reload) ends every open group.
JAGE_TEST(visual_ready, assets_bind_pins_per_handle_and_a_unit_that_leaves_ends_every_open_group) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("services-assets-bind");
    std::unique_ptr<jage::renderer::Renderer> r = dev != nullptr ? std::make_unique<jage::renderer::Renderer>(*dev) : nullptr;
    std::string error;
    if (r != nullptr && !r->init(error)) r.reset();
    if (!jage::test::require_graphics_device(r != nullptr, "Assets.Bind pins")) return;
    constexpr std::uint64_t kA = 0x5e1ea5e0000015e0ull, kB = 0x5e1ea5e0000015e1ull;
    r->bind_mesh(kA, r->meshes().add_primitive("assets-bind/a", jage::renderer::make_cube(1)));
    r->bind_mesh(kB, r->meshes().add_primitive("assets-bind/b", jage::renderer::make_cube(2)));
    sc::bindings::bind_renderer(r.get(), dev.get());
    const std::uint64_t both[2] = {kA, kB};
    const std::uint64_t first = sc::api().assets_bind(both, 2), second = sc::api().assets_bind(both, 1);
    std::uint32_t failed = 9;
    const std::uint32_t pending = sc::api().assets_bind_state(first, &failed);
    const std::size_t pinned = r->pinned_assets();
    sc::api().assets_bind_release(second);
    const bool a_still = r->pinned_asset(kA);
    sc::code_left();
    std::printf("Assets.Bind: pending %u, failed %u, bound %d, pinned %zu, kA pinned after one release %d, pinned after the unit left %zu\n", pending, failed,
                sc::api().asset_bound(kA), pinned, a_still ? 1 : 0, r->pinned_assets());
    JAGE_CHECK(first != 0 && second != 0 && pending == 0 && failed == 0 && sc::api().asset_bound(kA) == 1 && pinned == 2 && a_still && r->pinned_assets() == 0);
    sc::bindings::bind_renderer(nullptr, nullptr);
}

// Assets.Bind where ids bind at the call: Failed counts an id not bound as a mesh or a material the renderer draws, so a data
// asset fails and a decal, a sky and a default-bound material bind, on every handle, as Assets.IsBound says (manual 22).
JAGE_TEST(visual_ready, assets_bind_failed_means_not_bound_as_a_mesh_or_material_where_ids_bind_at_the_call) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("services-assets-bind-kinds");
    std::unique_ptr<jage::renderer::Renderer> r = dev != nullptr ? std::make_unique<jage::renderer::Renderer>(*dev) : nullptr;
    std::string error;
    if (r != nullptr && !r->init(error)) r.reset();
    if (!jage::test::require_graphics_device(r != nullptr, "Assets.Bind kinds at the call")) return;
    BindKinds k;
    JAGE_CHECK(k.ok());
    if (!k.ok()) return;
    sc::bindings::bind_renderer(r.get(), dev.get());
    const BindAnswer data = bind_one(k.data, nullptr), decal = bind_one(k.decal, nullptr), sky = bind_one(k.sky, nullptr);
    const BindAnswer unparsed = bind_one(k.unparsed, nullptr), unparsed_again = bind_one(k.unparsed, nullptr);
    std::printf("at the call: data asset failed %u bound %d, decal material failed %u bound %d, sky material failed %u bound %d, unparsed material failed %u then %u "
                "bound %d then %d\n", data.failed, data.bound, decal.failed, decal.bound, sky.failed, sky.bound, unparsed.failed, unparsed_again.failed, unparsed.bound,
                unparsed_again.bound);
    JAGE_CHECK(data.pending == 0 && data.failed == 1 && data.bound == 0);
    JAGE_CHECK(decal.pending == 0 && decal.failed == 0 && decal.bound == 1);
    JAGE_CHECK(sky.pending == 0 && sky.failed == 0 && sky.bound == 1);
    JAGE_CHECK(unparsed.failed == 0 && unparsed.bound == 1 && unparsed_again.failed == 0 && unparsed_again.bound == 1);
    sc::bindings::bind_renderer(nullptr, nullptr);
}

// Bug: the shader census, which binds at the call, read a model file twice for each mesh of it.
JAGE_TEST(visual_ready, assets_bind_reads_a_model_file_once_for_all_its_meshes_where_ids_bind_at_the_call) {
    namespace p = jage::platform;
    namespace a = jage::assets;
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("services-assets-bind-model");
    std::unique_ptr<jage::renderer::Renderer> r = dev != nullptr ? std::make_unique<jage::renderer::Renderer>(*dev) : nullptr;
    std::string error;
    if (r != nullptr && !r->init(error)) r.reset();
    if (!jage::test::require_graphics_device(r != nullptr, "Assets.Bind of a model's meshes at the call")) return;
    const jage::test::TempDir dir("services-assets-bind-model", false);
    const std::string& root = dir.path();
    JAGE_CHECK(jage::scene::Project::create(root, "model", error) && p::create_directories(p::join(root, "assets")));
    a::Model model;
    for (int m = 0; m < 12; ++m) {
        const float x = static_cast<float>(m);
        a::MeshPrimitive t;
        t.positions = {{x, 0, 0}, {x + 1, 0, 0}, {x, 1, 0}};
        t.normals = {{0, 0, 1}, {0, 0, 1}, {0, 0, 1}};
        t.indices = {0, 1, 2};
        t.bounds_min = {x, 0, 0};
        t.bounds_max = {x + 1, 1, 0};
        model.meshes.push_back(a::MeshData{"Tile" + std::to_string(m), {t}});
        a::NodeData n;
        n.name = "Node" + std::to_string(m);
        n.mesh = m;
        model.roots.push_back(m);
        model.nodes.push_back(n);
    }
    JAGE_CHECK(p::write_file(p::join(root, "assets/tiles.glb"), a::save_glb(model)));
    a::Database db(root);
    JAGE_CHECK(db.open());
    db.scan();
    JAGE_CHECK(db.save());
    const auto rec = db.find_path("tiles.glb");
    JAGE_CHECK(rec != nullptr);
    if (rec == nullptr) return;
    sc::bindings::bind_project(root);
    sc::bindings::bind_renderer(r.get(), dev.get());
    const std::uint64_t before = a::model_files_read();
    int bound = 0;
    for (const a::SubAsset& s : rec->subassets) if (s.name.starts_with("mesh:")) bound += bind_one(s.id.value, nullptr).bound;
    const std::uint64_t reads = a::model_files_read() - before;
    std::weak_ptr<const a::ParsedModel> held = a::read_model(*rec, error);
    const bool kept = !held.expired();
    sc::bindings::frame(1.0f / 60);
    std::printf("    %d meshes bound with %llu reads; the file is %s until the next frame and %s after it\n", bound, static_cast<unsigned long long>(reads), kept ? "held" : "gone", held.expired() ? "gone" : "held");
    JAGE_CHECK(bound == 12 && reads == 1 && kept && held.expired());
    sc::bindings::bind_renderer(nullptr, nullptr);
    sc::bindings::bind_project({});
}

// Assets.Bind where ids bind off the frame: the same answers once each handle is done, a second handle on the data asset fails
// too and a second one on the default-bound material does not.
JAGE_TEST(visual_ready, assets_bind_failed_means_not_bound_as_a_mesh_or_material_where_ids_bind_off_the_frame) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("services-assets-bind-kinds-streamed");
    std::unique_ptr<jage::renderer::Renderer> r = dev != nullptr ? std::make_unique<jage::renderer::Renderer>(*dev) : nullptr;
    std::string error;
    if (r != nullptr && !r->init(error)) r.reset();
    if (!jage::test::require_graphics_device(r != nullptr, "Assets.Bind kinds off the frame")) return;
    const bool own_jobs = !jage::jobs::started();
    if (own_jobs) jage::jobs::start();
    {
        BindKinds k;
        JAGE_CHECK(k.ok());
        if (k.ok()) {
            jage::renderer::StreamedAssets sa(*r, k.project);
            JAGE_CHECK(sa.start(error));
            sc::bindings::bind_renderer(r.get(), dev.get());
            sc::bindings::bind_prefab_streamer(&sa);
            r->set_await_assets(true);
            const BindAnswer data = bind_one(k.data, &sa), again = bind_one(k.data, &sa), decal = bind_one(k.decal, &sa), sky = bind_one(k.sky, &sa);
            const BindAnswer unparsed = bind_one(k.unparsed, &sa), unparsed_again = bind_one(k.unparsed, &sa);
            std::printf("off the frame: data asset failed %u bound %d, again failed %u, decal material failed %u bound %d, sky material failed %u bound %d, unparsed "
                        "material failed %u then %u bound %d then %d\n", data.failed, data.bound, again.failed, decal.failed, decal.bound, sky.failed, sky.bound,
                        unparsed.failed, unparsed_again.failed, unparsed.bound, unparsed_again.bound);
            JAGE_CHECK(data.pending == 0 && data.failed == 1 && data.bound == 0);
            JAGE_CHECK(again.pending == 0 && again.failed == 1 && again.bound == 0);
            JAGE_CHECK(decal.pending == 0 && decal.failed == 0 && decal.bound == 1);
            JAGE_CHECK(sky.pending == 0 && sky.failed == 0 && sky.bound == 1);
            JAGE_CHECK(unparsed.pending == 0 && unparsed.failed == 0 && unparsed.bound == 1 && unparsed_again.pending == 0 && unparsed_again.failed == 0 && unparsed_again.bound == 1);
            r->set_await_assets(false);
            sc::bindings::bind_prefab_streamer(nullptr);
            sc::bindings::bind_renderer(nullptr, nullptr);
        }
    }
    r.reset();
    if (own_jobs) jage::jobs::stop();
}

// Bug: what a game's Setup took before its world's streamer was there was bound and read on the window's thread. It waits for the streamer: a
// group, a copy, an edit, a queued draw and a sky, each drawn with its textures once it is in.
JAGE_TEST(visual_ready, what_a_setup_takes_before_the_streamer_comes_with_it_beside_the_frames) {
    namespace p = jage::platform;
    jage::renderer::link_renderer_components();
    jage::scene::link_builtin_components();
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("services-setup-waits");
    std::unique_ptr<jage::renderer::Renderer> r = dev != nullptr ? std::make_unique<jage::renderer::Renderer>(*dev) : nullptr;
    std::string error;
    if (r != nullptr && !r->init(error)) r.reset();
    if (!jage::test::require_graphics_device(r != nullptr, "what a Setup takes")) return;
    const jage::test::TempDir dir("services-setup-waits", false);
    jage::scene::Project project;
    jage::assets::Image green;
    green.width = green.height = 16;
    green.format = jage::assets::PixelFormat::RGBA8;
    green.srgb = true;
    for (int i = 0; i < 16 * 16; ++i) green.pixels.insert(green.pixels.end(), {0, 255, 0, 255});
    const std::string assets = p::join(dir.path(), "assets");
    JAGE_CHECK(jage::scene::Project::create(dir.path(), "setup", error) && project.open(dir.path(), error) && p::create_directories(p::join(assets, "art")));
    JAGE_CHECK(p::write_file(p::join(assets, "art/green.png"), jage::assets::encode_png(green)));
    const char* names[] = {"group", "copy", "edit", "draw"};
    for (const char* name : names) JAGE_CHECK(p::write_text(p::join(assets, std::string("art/") + name + ".material.json"),
        std::string(R"({"format": "jage-material", "version": 2, "name": ")") + name + R"(", "shader": "Unlit", "textures": {"_BaseMap": "art/green.png"}})"));
    JAGE_CHECK(p::write_text(p::join(assets, "art/sky.skybox.json"), jage::core::json::write(jage::renderer::default_sky().to_json())));
    std::uint64_t ids[4]{}, sky = 0;
    {
        jage::assets::Database db(dir.path());
        JAGE_CHECK(db.open());
        db.scan();
        JAGE_CHECK(db.save());
        for (int i = 0; i < 4; ++i) if (const auto rec = db.find_path(std::string("art/") + names[i] + ".material.json"); rec != nullptr) ids[i] = rec->id.value;
        if (const auto rec = db.find_path("art/sky.skybox.json"); rec != nullptr) sky = rec->id.value;
    }
    JAGE_CHECK(ids[0] != 0 && ids[1] != 0 && ids[2] != 0 && ids[3] != 0 && sky != 0);
    const bool own_jobs = !jage::jobs::started();
    if (own_jobs) jage::jobs::start();
    constexpr std::uint64_t kCube = 0x5e1ea5e000003826ull;
    r->bind_mesh(kCube, r->meshes().add_primitive("setup-waits/cube", jage::renderer::make_cube(1)));
    {
        jage::ecs::World w;
        jage::renderer::StreamedAssets sa(*r, project);
        JAGE_CHECK(sa.start(error));
        sc::bindings::bind_project(dir.path());
        sc::bindings::bind_renderer(r.get(), dev.get());
        r->set_await_assets(true, true);  // the state of a Play whose world starts after the game's code
        jage::core::reset_frame_load_waits();
        std::uint64_t group = 0, copy = 0;
        int is_sky = 0, set = 0;
        std::size_t asked_waits = 0;
        {
            const jage::core::FrameThread window("window");
            group = sc::api().assets_bind(ids, 1);
            (void)sc::api().material_asset_bind(ids[3]);
            is_sky = sc::api().material_is_skybox(sky);
            asked_waits = static_cast<std::size_t>(jage::core::frame_load_waits().count);
            // their values are answered in the call: one small document each, which the watchdog names
            copy = sc::api().material_create(nullptr, 0, ids[1]);
            const float cutoff = 0.25f;
            set = sc::api().material_set(ids[2], JAGE_MATERIAL_FLOAT, "_Cutoff", 7, &cutoff);
        }
        std::uint32_t failed = 9;
        const std::uint32_t pending = sc::api().assets_bind_state(group, &failed);
        const auto none_bound = [&] { for (const std::uint64_t id : ids) if (r->asset_bound_now(id)) return false; return !r->asset_bound_now(sky); };
        std::printf("    before the streamer: %u pending, %u failed, sky %d, edit %d, loading waits of the asks %zu\n", pending, failed, is_sky, set, asked_waits);
        JAGE_CHECK(group != 0 && pending == 1 && failed == 0 && copy != 0 && is_sky == 1 && set == 1 && asked_waits == 0 && none_bound());
        const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<jage::renderer::MeshRenderer>()};
        const std::uint64_t shown[] = {ids[0], copy, ids[2]};
        for (int i = 0; i < 3; ++i) {
            const jage::ecs::Entity e = w.create(types);
            w.get<jage::scene::Transform>(e)->position = {static_cast<float>(i) * 1.5f - 2.25f, 0, -5};
            w.get<jage::renderer::MeshRenderer>(e)->mesh.id = kCube;
            w.get<jage::renderer::MeshRenderer>(e)->material.id = shown[i];
        }
        const auto eye_in = [](jage::ecs::World& at) { (void)at.create<jage::scene::Transform, jage::scene::LocalToWorld, jage::renderer::Camera>(); };
        eye_in(w);
        jage::renderer::RenderSettings rs;
        rs.width = 64;
        rs.height = 16;
        std::vector<std::uint8_t> px;
        const auto frame = [&] {
            JageDrawParams draw{};
            draw.mesh = kCube;
            draw.material = ids[3];
            draw.layers = 1;
            const float at[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 2.25f, 0, -5, 1};
            sc::api().draw_mesh(&draw, at, 1, nullptr);
            w.advance_tick();
            return r->render_to_image(w, rs, px, error);
        };
        // the middle of each cube: green is its texture, what else differs from the empty picture is a cube without one
        std::vector<std::uint8_t> empty;
        const auto cubes = [&] {
            int seen = 0, plain = 0;
            for (int i = 0; i < 4; ++i) {
                const std::size_t x = static_cast<std::size_t>(32.0 + (i * 1.5 - 2.25) / 4.5 * 8.0 / std::tan(30.0 * 3.14159265 / 180.0)), at = (8 * 64 + x) * 4;
                const bool texture = px[at + 1] > 100 && px[at] < 60 && px[at + 2] < 60;
                seen += texture ? 1 : 0;
                int off = 0;
                for (std::size_t c = 0; c < 3; ++c) off = std::max(off, std::abs(int{px[at + c]} - int{empty[at + c]}));
                plain += !texture && off > 60 ? 1 : 0;
            }
            return std::pair{seen, plain};
        };
        {
            jage::ecs::World nothing;
            eye_in(nothing);
            JAGE_CHECK(r->render_to_image(nothing, rs, empty, error));
        }
        for (int i = 0; i < 3; ++i) JAGE_CHECK(frame());
        JAGE_CHECK(cubes() == std::pair(0, 0) && none_bound());
        sc::bindings::bind_prefab_streamer(&sa);
        r->set_asset_awaiter([&sa](std::span<const std::uint64_t> asked) { sa.want_assets(asked); });
        int plain = 0;
        for (const jage::test::HangDeadline deadline; cubes().first < 4 && deadline.open();) {
            sa.upload();
            JAGE_CHECK(frame());
            plain = std::max(plain, cubes().second);
            p::sleep_ns(500'000);
        }
        float cutoff = 0;
        const int got = sc::api().material_get(ids[2], JAGE_MATERIAL_FLOAT, "_Cutoff", 7, &cutoff);
        const auto after = cubes();
        std::printf("    with the streamer: %d cubes with their texture, at most %d without; the group has %u pending; the edit reads %g\n", after.first, plain,
                    sc::api().assets_bind_state(group, &failed), static_cast<double>(cutoff));
        JAGE_CHECK(after.first == 4 && plain == 0 && got == 1 && cutoff == 0.25f && failed == 0);
        for (const jage::test::HangDeadline deadline; !r->asset_bound_now(sky) && deadline.open(); p::sleep_ns(500'000)) sa.upload();
        JAGE_CHECK(r->asset_bound_now(sky) && sc::api().assets_bind_state(group, &failed) == 0);
        sc::api().material_destroy(copy);
        sc::api().assets_bind_release(group);
        r->set_asset_awaiter({});
        r->set_await_assets(false);
        sc::bindings::bind_prefab_streamer(nullptr);
        JAGE_CHECK(r->pinned_assets() == 0);
        sc::bindings::bind_renderer(nullptr, nullptr);
        sc::bindings::bind_project({});
    }
    r.reset();
    if (own_jobs) jage::jobs::stop();
}

// Assets.Bind of sprite ids where ids bind at the call (the renderer awaits no assets, as in a deterministic run): an atlas member,
// the atlas by its id and a Single texture by its id bind with their pages, none fails and Assets.IsBound answers for each.
JAGE_TEST(visual_ready, assets_bind_binds_sprite_and_atlas_ids_at_the_call) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("services-assets-bind-sprites");
    std::unique_ptr<jage::renderer::Renderer> r = dev != nullptr ? std::make_unique<jage::renderer::Renderer>(*dev) : nullptr;
    std::string error;
    if (r != nullptr && !r->init(error)) r.reset();
    if (!jage::test::require_graphics_device(r != nullptr, "Assets.Bind of sprites at the call")) return;
    BindSprites k;
    JAGE_CHECK(k.ok());
    if (!k.ok()) return;
    sc::bindings::bind_renderer(r.get(), dev.get());
    JAGE_CHECK(!r->awaiting_assets());
    const BindAnswer frame = bind_one(k.frame, nullptr), atlas = bind_one(k.atlas, nullptr), icon = bind_one(k.icon, nullptr);
    std::printf("at the call: atlas member failed %u bound %d, atlas failed %u bound %d, Single texture failed %u bound %d; page sprites %u\n", frame.failed, frame.bound, atlas.failed, atlas.bound,
                icon.failed, icon.bound, r->sprite_page_sprites(k.atlas));
    JAGE_CHECK(frame.pending == 0 && frame.failed == 0 && frame.bound == 1);
    JAGE_CHECK(atlas.pending == 0 && atlas.failed == 0 && atlas.bound == 1 && r->sprite_page_sprites(k.atlas) == 2);
    JAGE_CHECK(icon.pending == 0 && icon.failed == 0 && icon.bound == 1 && r->sprite_binding(k.icon) != nullptr);
    sc::bindings::bind_renderer(nullptr, nullptr);
}

JAGE_TEST(visual_ready, fixed_binds_and_additive_scenes_share_one_graph_index_per_manifest) {
    namespace p = jage::platform;
    namespace a = jage::assets;
    namespace sg = jage::shadergraph;
    namespace rn = jage::renderer;
    namespace json = jage::core::json;
    const jage::test::TempDir dir("services-bind-scale", false);
    std::string error;
    auto dev = jage::test::try_create_native_device("services-bind-scale");
    auto r = dev ? std::make_unique<rn::Renderer>(*dev) : nullptr;
    if (r && !r->init(error)) r.reset();
    if (!jage::test::require_graphics_device(r != nullptr, "fixed scene binds")) return;
    jage::scene::Project project;
    JAGE_CHECK(jage::scene::Project::create(dir.path(), "bind", error) && project.open(dir.path(), error));
    JAGE_CHECK(p::create_directories(dir.child("assets")));
    const auto id = [](unsigned i) { return a::AssetId{0x1abc000000000000ull + i}; };
    const auto path = [](unsigned i) { return std::to_string(i) + (i < 10 ? ".shadergraph.json" : ".material.json"); };
    auto graph = sg::new_graph("Plain", sg::TargetMaterial::Unlit);
    a::Manifest manifest;
    JAGE_CHECK(manifest.load(dir.child("assets.manifest.json")));
    const auto add = [&](unsigned i, const std::string& file) {
        a::ManifestEntry entry;
        entry.id = id(i);
        entry.path = file;
        entry.licence = "proprietary";
        manifest.add(std::move(entry));
    };
    for (unsigned i = 0; i < 2000; ++i) {
        add(i, path(i));
        const std::string file = dir.child("assets/" + path(i));
        if (i < 10) JAGE_CHECK(sg::save_graph(file, graph, error));
        else if (i < 32) JAGE_CHECK(p::write_text(file, json::write(sg::default_material(graph, path(i % 10), "Plain"))));
        else JAGE_CHECK(p::write_text(file, R"({"format":"jage-material","version":2,"name":"Plain","shader":"Lit","textures":{}})"));
    }
    JAGE_CHECK(manifest.save());
    const auto make_scene = [&](const char* name, const std::string& ref) {
        (void)project.add_document(name, "scene", false, false);
        jage::scene::Document doc;
        doc.set_name(name);
        json::Object mr;
        mr.emplace_back("material", json::Value(ref));
        doc.create("Surface", {}).components["MeshRenderer"] = json::Value(std::move(mr));
        std::string folder;
        std::vector<jage::scene::Issue> issues;
        JAGE_CHECK(project.scene_path(name, "", folder, error) && doc.save(folder, issues));
    };
    make_scene("warm", id(10).str());
    make_scene("case", "1ABC00000000000A");
    make_scene("next", id(30).str());
    make_scene("more", id(31).str());
    JAGE_CHECK(project.save(error));
    a::Database db(dir.path());
    JAGE_CHECK(db.open());
    db.ensure_indexed();
    JAGE_CHECK(db.manifest_snapshot()->entries().size() == 2000);
    const bool own_jobs = !jage::jobs::started(), fixed = sc::fixed_clock();
    if (own_jobs) jage::jobs::start();
    jage::ecs::World world;
    sc::set_fixed_clock(true);
    sc::bindings::bind_project(dir.path());
    sc::bindings::bind_assets(&db);
    sc::bindings::bind_renderer(r.get(), dev.get());
    const auto before = rn::graph_guid_maps_built();
    const auto binds = rn::project_asset_bind_count();
    for (unsigned i = 10; i < 30; ++i) {
        const auto answer = bind_one(id(i).value, nullptr);
        JAGE_CHECK(answer.bound == 1 && answer.pending == 0 && answer.failed == 0);
        JAGE_CHECK(rn::project_asset_bind_count() - binds == i - 9);
    }
    std::printf("    20 graph binds: %llu maps\n", static_cast<unsigned long long>(rn::graph_guid_maps_built() - before));
    JAGE_CHECK(rn::graph_guid_maps_built() - before == 1);
    const auto load = [&](const char* name, unsigned builds) {
        const auto maps = rn::graph_guid_maps_built(), reads = rn::project_graph_guids_read();
        const auto h = sc::api().scene_load(sc::handle(world), name, 4, 0, 1);
        sc::bindings::frame(1.0f / 60);
        JAGE_CHECK(h != 0 && sc::api().scene_state(sc::handle(world), h) == JAGE_SCENE_LOADED);
        const auto ns = jage::core::latest_value("scene.sync", false);
        std::printf("    %s finish %lld ns, %llu maps\n", name, static_cast<long long>(ns), static_cast<unsigned long long>(rn::graph_guid_maps_built() - maps));
        JAGE_CHECK(ns >= 0 && rn::graph_guid_maps_built() - maps == builds && rn::project_graph_guids_read() == reads);
    };
    load("warm", 0);
    const auto prebound = r->materials().find(id(10).str());
    JAGE_CHECK(prebound != 0xFFFFFFFFu);
    load("case", 0);
    JAGE_CHECK(r->bound_material(id(10).value) == prebound);
    load("next", 0);
    JAGE_CHECK(r->asset_bound_now(id(30).value));
    for (const unsigned n : {200u, 800u, 1600u}) {
        const auto parts = db.part_records_compared(), compared = a::Manifest::entries_compared(), calls = rn::project_asset_bind_count();
        std::vector<std::uint64_t> ids;
        for (unsigned i = 0; i < n; ++i) {
            const std::string file = path(32 + i);
            ids.push_back(sc::api().asset_find(file.data(), static_cast<std::uint32_t>(file.size()), JAGE_ASSET_BY_PATH));
            JAGE_CHECK(ids.back() == id(32 + i).value);
        }
        const auto group = sc::api().assets_bind(ids.data(), n);
        std::uint32_t failed = 0;
        JAGE_CHECK(sc::api().assets_bind_state(group, &failed) == 0 && failed == 0);
        sc::api().assets_bind_release(group);
        const unsigned added = n == 200 ? 200 : n == 800 ? 600 : 800;
        std::printf("    %u Lit ids, %llu fresh binds, %llu owner candidates, %llu manifest comparisons\n", n,
                    static_cast<unsigned long long>(rn::project_asset_bind_count() - calls), static_cast<unsigned long long>(db.part_records_compared() - parts),
                    static_cast<unsigned long long>(a::Manifest::entries_compared() - compared));
        JAGE_CHECK(rn::project_asset_bind_count() - calls == added && db.part_records_compared() == parts);
        JAGE_CHECK(a::Manifest::entries_compared() - compared <= 16 * n && rn::graph_guid_maps_built() == before + 1);
    }
    const std::string extra = "extra.shadergraph.json";
    JAGE_CHECK(sg::save_graph(dir.child("assets/" + extra), graph, error));
    add(2000, extra);
    JAGE_CHECK(manifest.save());
    a::Database changed(dir.path());
    JAGE_CHECK(changed.open());
    sc::bindings::bind_assets(&changed);
    load("more", 1);
    const auto material = r->read_asset_material(id(31).value);
    const auto* source = material.value ? material.value->graph() : nullptr;
    JAGE_CHECK(source && source->guids && source->guids->contains(id(2000).str()));
    sc::bindings::reset();
    sc::bindings::bind_renderer(nullptr, nullptr);
    sc::bindings::bind_assets(nullptr);
    sc::bindings::bind_project({});
    sc::set_fixed_clock(fixed);
    r.reset();
    if (own_jobs) jage::jobs::stop();
}

JAGE_TEST(visual_ready, a_scene_waits_for_its_own_uploads_and_a_fixed_scene_arrives_next_frame) {
    namespace rn = jage::renderer;
    namespace p = jage::platform;
    namespace a = jage::assets;
    namespace json = jage::core::json;
    constexpr unsigned count = 200;
    const bool own_jobs = !jage::jobs::started(), fixed = sc::fixed_clock();
    if (own_jobs) jage::jobs::start();
    jage::test::timing_holds("additive scene with 200 new materials", "at 60 Hz no frame takes more than twice either neighbour", [&]() -> jage::test::TimingMeasure {
        const jage::test::TempDir dir("services-scene-uploads", false);
        std::string error;
        auto dev = jage::test::try_create_native_device("services-scene-uploads");
        auto r = dev ? std::make_unique<rn::Renderer>(*dev) : nullptr;
        if (r && !r->init(error)) r.reset();
        if (!jage::test::require_graphics_device(r != nullptr, "scene uploads")) return {true, "no graphics device"};
        jage::scene::Project project;
        JAGE_CHECK(jage::scene::Project::create(dir.path(), "uploads", error) && project.open(dir.path(), error));
        a::Manifest manifest;
        JAGE_CHECK(manifest.load(dir.child("assets.manifest.json")));
        const auto id = [](unsigned i) { return a::AssetId{0x1cab000000000001ull + i}; };
        for (const unsigned base : {0u, count}) {
            const char* name = base == 0 ? "wall" : "step";
            (void)project.add_document(name, "scene", false, false);
            jage::scene::Document doc;
            doc.set_name(name);
            for (unsigned i = base; i < base + count; ++i) {
                a::ManifestEntry entry;
                entry.id = id(i);
                entry.licence = "proprietary";
                entry.path = std::to_string(i) + ".material.json";
                JAGE_CHECK(p::write_text(dir.child("assets/" + entry.path), R"({"format":"jage-material","version":2,"name":"Tile","shader":"Lit","textures":{}})"));
                json::Object mr;
                mr.emplace_back("material", json::Value(entry.id.str()));
                doc.create("Tile", {}).components["MeshRenderer"] = json::Value(std::move(mr));
                manifest.add(std::move(entry));
            }
            std::string folder;
            std::vector<jage::scene::Issue> issues;
            JAGE_CHECK(project.scene_path(name, "", folder, error) && doc.save(folder, issues));
        }
        JAGE_CHECK(manifest.save() && project.save(error));
        jage::ecs::World world;
        rn::StreamedAssets stream(*r, project);
        JAGE_CHECK(stream.start(error));
        sc::bindings::bind_project(dir.path());
        sc::bindings::bind_renderer(r.get(), dev.get());
        sc::bindings::bind_prefab_streamer(&stream);
        sc::set_fixed_clock(false);
        r->set_await_assets(true);
        const auto all = [&](unsigned base) {
            for (unsigned i = base; i < base + count; ++i) if (!r->asset_bound_now(id(i).value)) return false;
            return true;
        };
        jage::core::reset_frame_load_waits();
        const auto before = rn::project_asset_bind_count();
        std::uint32_t h = 0, state = JAGE_SCENE_LOADING;
        const auto w = sc::handle(world);
        std::vector<std::int64_t> frames;
        unsigned uploads = 0, after = 0;
        bool partial = false;
        const jage::test::HangDeadline deadline;
        while (deadline.open()) {
            const auto start = p::monotonic_ns();
            {
                const jage::core::FrameThread frame("main");
                sc::bindings::frame(1.0f / 60);
                if (frames.size() == 1) {
                    h = sc::api().scene_load(w, "wall", 4, 0, 1);
                    JAGE_CHECK(h != 0);
                    if (h == 0) break;
                }
                if (h != 0) state = sc::api().scene_state(w, h);
                if (state != JAGE_SCENE_LOADING) ++after;
                if (world.entity_count() != 0 && !all(0)) partial = true;
            }
            const auto prepared = stream.counters().prepared;
            {
                const jage::core::FrameThread frame("render");
                stream.upload({.left_ns = 0, .recorded = false});
            }
            if (stream.counters().prepared > prepared) ++uploads;
            if (const auto left = 16'666'667 - (p::monotonic_ns() - start); left > 0) p::sleep_ns(left);
            frames.push_back(p::monotonic_ns() - start);
            if (after == 2) break;  // the activation frame has both neighbours
        }
        const auto waits = jage::core::frame_load_waits();
        JAGE_CHECK(state == JAGE_SCENE_LOADED && world.entity_count() == count && all(0) && !partial);
        JAGE_CHECK(uploads > 1 && rn::project_asset_bind_count() == before && waits.count == 0);
        double worst = 0;
        for (std::size_t i = 1; i + 1 < frames.size(); ++i)
            worst = std::max(worst, static_cast<double>(frames[i]) / static_cast<double>(std::min(frames[i - 1], frames[i + 1])));
        sc::set_fixed_clock(true);
        r->set_await_assets(false);
        const auto step = sc::api().scene_load(w, "step", 4, 0, 1);
        JAGE_CHECK(sc::api().scene_state(w, step) == JAGE_SCENE_LOADING && !all(count));
        sc::bindings::frame(1.0f / 60);
        JAGE_CHECK(sc::api().scene_state(w, step) == JAGE_SCENE_LOADED && all(count) && world.entity_count() == 2 * count);
        sc::bindings::bind_prefab_streamer(nullptr);
        sc::bindings::reset();
        sc::bindings::bind_renderer(nullptr, nullptr);
        sc::bindings::bind_project({});
        sc::set_fixed_clock(fixed);
        return {worst <= 2.0, std::to_string(frames.size()) + " frames, " + std::to_string(uploads) + " upload frames, " +
            std::to_string(waits.count) + " waits, peak ratio " + std::to_string(worst)};
    });
    if (own_jobs) jage::jobs::stop();
}
