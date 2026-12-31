// The strict stop rule of particle systems (manual 31, "Stop actions"): one test per rule.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>
#include <string>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/ecs/stable_id.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/transform.hpp"
#include "jage/sim/sim.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "jage/vfx/curves.hpp"
#include "jage/vfx/stop.hpp"
#include "jage/vfx/vfx.hpp"

namespace v = jage::vfx;
namespace sc = jage::schema;
using jage::ecs::Entity;

namespace {
constexpr std::uint32_t kHz = 60;
constexpr std::int64_t kFrameNs = 1'000'000'000 / kHz;

Entity effect(jage::ecs::World& w, v::ParticleStopAction action) {
    v::link_vfx_components();
    const Entity e = w.create<jage::scene::Transform, v::ParticleEmitter>();
    v::ParticleEmitter& m = *w.get<v::ParticleEmitter>(e);
    m.auto_random_seed = false;
    m.seed = 7;
    m.loop = false;
    m.duration = 0.5f;
    m.start_lifetime = v::constant(0.25f);
    m.emission_rate = v::constant(40);
    m.stop_action = action;
    return e;
}

struct Hasher final : jage::sim::StepObserver {
    std::vector<std::uint64_t>* out = nullptr;
    void before_step(jage::sim::Simulation&, std::uint64_t) override {}
    void after_step(jage::sim::Simulation& s, std::uint64_t) override { out->push_back(jage::ecs::world_hash(s.world())); }
};

// a gameplay entity made in step 60 of every run
struct Maker { std::uint64_t made = 0; };
void add_maker(jage::sim::Simulation& sim, Maker& maker) {
    jage::sim::System s;
    s.name = "test-stop-maker";
    s.main = [](jage::ecs::World& w, const jage::sim::Tick& t, void* user) { if (t.step == 60) static_cast<Maker*>(user)->made = w.create<jage::scene::Transform>().id(); };
    s.user = &maker;
    JAGE_CHECK(sim.add(std::move(s)) != jage::sim::kNoSystem);
}

enum class Drive { EveryStep, FrameLate, Headless, LodCulled, BudgetCut, OutOfView, Scaled2x, SeekedPaused };
struct StopRun { std::vector<std::uint64_t> hashes; std::uint64_t made = 0; bool alive = true; };

StopRun stop_run(Drive d) {
    StopRun out;
    jage::ecs::World w;
    jage::sim::Simulation sim(w, kHz);
    const Entity e = effect(w, v::ParticleStopAction::Destroy);
    // every run has the same hashed settings: the drives differ in the camera, the view and the budget alone
    w.get<v::ParticleEmitter>(e)->culling = v::ParticleCulling::Pause;
    (void)w.add(e, jage::ecs::type_id<v::ParticleLod>());
    w.get<v::ParticleLod>(e)->cull_distance = 10;
    v::System* sys = v::system_of(w);
    JAGE_CHECK(sys != nullptr);
    if (sys == nullptr) return out;
    if (d == Drive::LodCulled || d == Drive::OutOfView) sys->set_view({1000, 0, 0}, true);
    if (d == Drive::BudgetCut) { v::Budget b = sys->budget(); b.max_emitters = 0; sys->set_budget(b); }
    Maker maker;
    add_maker(sim, maker);
    Hasher h;
    h.out = &out.hashes;
    sim.set_observer(&h);
    sim.stop_at(90);
    if (d == Drive::Scaled2x) JAGE_CHECK(sim.set_time_scale(2));
    if (d == Drive::SeekedPaused) sim.pause(true);
    while (sim.step() < 90) {
        // a viewer's seeks of 7 steps on a paused clock, three drawn frames between them
        if (d == Drive::SeekedPaused) {
            (void)sim.run_until(std::min<std::uint64_t>(sim.step() + 7, 90));
            for (int f = 0; f < 3; ++f) (void)sim.frame(kFrameNs);
            continue;
        }
        if (d == Drive::Scaled2x) { (void)sim.frame(kFrameNs); continue; }
        (void)sim.step_once();
        if (d == Drive::FrameLate) (void)sim.step_once();
        if (d == Drive::Headless) continue;
        if (d == Drive::OutOfView) if (auto* st = w.get<v::ParticleState>(e)) st->visible = false;
        sim.present(d == Drive::FrameLate ? 2 * kFrameNs : kFrameNs);
    }
    sim.set_observer(nullptr);
    out.made = maker.made;
    out.alive = w.alive(e);
    return out;
}
}  // namespace

// Destroy fires at the bound step however the effect draws (frame late, headless, culled, cut, 2x, seeked while paused), with the hash
// sequence and the next gameplay id of the run that draws every step.
JAGE_TEST(stop, destroy_fires_at_the_bound_step_however_the_effect_draws) {
    const StopRun base = stop_run(Drive::EveryStep);
    JAGE_CHECK(base.hashes.size() == 90 && !base.alive && base.made != 0);
    for (const Drive d : {Drive::FrameLate, Drive::Headless, Drive::LodCulled, Drive::BudgetCut, Drive::OutOfView, Drive::Scaled2x, Drive::SeekedPaused}) {
        const StopRun r = stop_run(d);
        std::printf("    drive %d: alive %d, made %llx (base %llx), hashes equal %d\n", static_cast<int>(d), r.alive ? 1 : 0, static_cast<unsigned long long>(r.made),
                    static_cast<unsigned long long>(base.made), r.hashes == base.hashes ? 1 : 0);
        JAGE_CHECK(!r.alive && r.made == base.made && r.hashes == base.hashes);
    }
}

// An emitter a Presentation script makes in a zero-step frame without its presentation components gets them in the next step,
// never in a frame: one and two frames per step give the same hash sequence.
namespace {
struct Spawner { bool made = false; Entity e{}; std::uint64_t at_step = 10; };
std::vector<std::uint64_t> late_emitter_run(int frames_per_step, bool& lacked_after_frame) {
    std::vector<std::uint64_t> hashes;
    jage::ecs::World w;
    jage::sim::Simulation sim(w, kHz);
    v::link_vfx_components();
    Spawner sp;
    jage::sim::System s;
    s.name = "test-stop-presentation-spawner";
    s.group = jage::sim::Group::Presentation;
    s.order = std::numeric_limits<std::int32_t>::max();
    s.main = [](jage::ecs::World& w, const jage::sim::Tick& t, void* user) {
        auto* p = static_cast<Spawner*>(user);
        if (p->made || t.step != p->at_step) return;
        p->made = true;
        p->e = w.create<jage::scene::Transform, v::ParticleEmitter>();
        for (const jage::ecs::TypeId x : {jage::ecs::type_id<v::ParticleState>(), jage::ecs::type_id<v::ParticleData>(), jage::ecs::type_id<v::ParticleTrailData>()}) w.remove(p->e, x);
        w.get<v::ParticleEmitter>(p->e)->emission_rate = v::constant(30);
    };
    s.user = &sp;
    JAGE_CHECK(sim.add(std::move(s)) != jage::sim::kNoSystem);
    Hasher h;
    h.out = &hashes;
    sim.set_observer(&h);
    lacked_after_frame = false;
    while (sim.step() < 30) {
        (void)sim.step_once();
        for (int f = 0; f < frames_per_step; ++f) sim.present(kFrameNs / frames_per_step);
        if (sim.step() == sp.at_step) lacked_after_frame = sp.made && !w.has<v::ParticleState>(sp.e);
    }
    sim.set_observer(nullptr);
    JAGE_CHECK(sp.made && w.has<v::ParticleState>(sp.e) && w.has<v::ParticleData>(sp.e) && w.has<v::ParticleTrailData>(sp.e));
    return hashes;
}
}  // namespace

JAGE_TEST(stop, an_emitter_a_presentation_script_makes_gets_its_components_in_the_next_step) {
    bool lacked_one = false, lacked_two = false;
    const std::vector<std::uint64_t> one = late_emitter_run(1, lacked_one);
    const std::vector<std::uint64_t> two = late_emitter_run(2, lacked_two);
    std::printf("    lacked after the frame: %d %d, hashes equal %d\n", lacked_one ? 1 : 0, lacked_two ? 1 : 0, one == two ? 1 : 0);
    JAGE_CHECK(lacked_one && lacked_two && one.size() == 30 && one == two);
}

namespace {
// a project on disk with one particle asset (the built-in splash) under `id`
void write_project(const std::string& root, const char* hex) {
    namespace pf = jage::platform;
    namespace json = jage::core::json;
    JAGE_CHECK(pf::create_directories(pf::join(root, "assets/vfx")));
    JAGE_CHECK(pf::write_text(pf::join(root, "project.json"), R"({"format": "jage-project", "version": 1, "name": "Stop", "documents": [], "settings": {}})"));
    JAGE_CHECK(pf::write_text(pf::join(root, "assets.manifest.json"), std::string(R"({"version": 1, "default_licence": "proprietary", "entries": [{"id": ")") + hex +
                                                                          R"(", "path": "vfx/puff.particles.json", "licence": "proprietary", "settings": {}}]})"));
    v::ParticleAsset puff;
    JAGE_CHECK(v::builtin_effect("splash", puff) && !puff.nodes.empty());
    JAGE_CHECK(pf::write_text(pf::join(root, "assets/vfx/puff.particles.json"), json::write(v::asset_to_json(puff))));
}

std::unique_ptr<jage::assets::Database>& test_database() {
    static std::unique_ptr<jage::assets::Database> db;
    return db;
}
bool resolve_test_database(std::uint64_t id, std::string& error) { return v::bind_database_asset(*test_database(), id, error); }
}  // namespace

// A placed effect whose asset no renderer bound spawns from the project's database through the registered resolver.
JAGE_TEST(stop, an_asset_no_renderer_bound_spawns_through_the_resolver) {
    v::link_vfx_components();
    const jage::test::TempDir temp("vfx-stop-project");
    write_project(temp.path(), "d71b0e5ca1e5f101");
    constexpr std::uint64_t kPuff = 0xd71b0e5ca1e5f101ull;
    JAGE_CHECK(v::bound_asset(kPuff) == nullptr);
    test_database() = std::make_unique<jage::assets::Database>(temp.path());
    JAGE_CHECK(test_database()->open());
    test_database()->scan();
    const v::AssetResolver before = v::asset_resolver();
    v::set_asset_resolver(&resolve_test_database);
    {
        jage::ecs::World w;
        jage::sim::Simulation sim(w, kHz);
        const Entity fx = w.create<jage::scene::Transform, v::ParticleEffect>();
        w.get<v::ParticleEffect>(fx)->asset.id = kPuff;
        (void)sim.run(2);
        const std::size_t children = jage::ecs::children_of(w, fx).size();
        std::printf("    spawned %d, children %zu\n", w.get_read<v::ParticleEffect>(fx)->spawned ? 1 : 0, children);
        JAGE_CHECK(w.get_read<v::ParticleEffect>(fx)->spawned && children == 1 && v::bound_asset(kPuff) != nullptr);
    }
    v::set_asset_resolver(before);
    test_database().reset();
}

// A recording whose code places an effect verifies through `jage run verify --project` with no renderer; without the project the
// spawn finds no asset and the replay diverges.
JAGE_TEST(stop, a_recording_that_places_an_effect_verifies_with_its_project) {
    const jage::test::TempDir temp("vfx-stop-record");
    const std::string root = jage::platform::join(temp.path(), "project");
    write_project(root, "d71b0e5ca1e5f102");
    const std::string dir = jage::platform::join(temp.path(), "run");
    const std::string_view record[] = {"run", "record", "--scenario", "vfx-stop", "--params", R"({"asset": "d71b0e5ca1e5f102"})", "--entities", "4", "--steps", "120",
                                       "--keyframe-every", "40", "--out", dir, "--project", root};
    jage::platform::ProcessResult out;
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, record, out, 0, temp.path()));
    JAGE_CHECK(out.stdout_text.find("project: " + jage::platform::normalize(root)) != std::string::npos);
    const std::string_view verify[] = {"run", "verify", dir, "--project", root};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, verify, out, 0, temp.path()));
    JAGE_CHECK(out.stdout_text.find("verified: 120 steps") != std::string::npos && out.stdout_text.find("project: " + jage::platform::normalize(root)) != std::string::npos);
    const std::string_view bare[] = {"run", "verify", dir};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, bare, out, 1, root));  // no default: the working directory's project is not bound
    JAGE_CHECK(out.stdout_text.find("project:") == std::string::npos && out.stdout_text.find("diverged") != std::string::npos);
}

namespace {
// a world on a 60 Hz Simulation with the vfx system attached
struct Rig {
    jage::ecs::World w;
    jage::sim::Simulation sim{w, kHz};
    v::System& sys() { return *v::system_of(w); }
    const v::ParticleStop& stop(Entity e) const { static const v::ParticleStop none; const auto* p = w.get_read<v::ParticleStop>(e); return p != nullptr ? *p : none; }
};
constexpr std::int64_t kStep = v::kStopStep;
// the step of a run that first finds the entity dead or disabled, 0 when none within `steps`
std::uint64_t ended_at(Rig& r, Entity e, std::uint64_t steps) {
    for (std::uint64_t k = 0; k < steps; ++k) {
        (void)r.sim.step_once();
        if (!r.w.alive(e) || !r.w.enabled(e)) return r.sim.step();
    }
    return 0;
}
}  // namespace

// Destroy and Disable fire at start + ceil((delay + duration + lifetime bound) x 60) steps: 45 here, so at step 46.
JAGE_TEST(stop, destroy_and_disable_fire_at_the_bound_step) {
    for (const v::ParticleStopAction a : {v::ParticleStopAction::Destroy, v::ParticleStopAction::Disable}) {
        Rig r;
        const Entity e = effect(r.w, a);
        JAGE_CHECK(v::stop_end(*r.w.get_read<v::ParticleEmitter>(e), kHz) == 45 * kStep);
        JAGE_CHECK(ended_at(r, e, 100) == 46);
        if (a == v::ParticleStopAction::Disable) JAGE_CHECK(r.stop(e).state == v::ParticleStopState::Fired && v::stop_finished(r.w, e) && v::stop_ticks_remaining(r.w, e) == 0);
    }
    // a lifetime curve counts with its bound: the Hermite segment between keys 0 and 1 rises above both
    Rig r;
    const Entity e = effect(r.w, v::ParticleStopAction::Destroy);
    v::ParticleEmitter& m = *r.w.get<v::ParticleEmitter>(e);
    m.start_lifetime = v::curve({{0, 0.5f, 4, 4}, {1, 0.5f, -4, -4}}, 1);
    const float bound = v::curve_bound(m.start_lifetime);
    const std::int64_t end = v::stop_end(m, kHz);
    std::printf("    curve bound %.6f, curve_max %.6f, end %lld\n", static_cast<double>(bound), static_cast<double>(v::curve_max(m.start_lifetime)), static_cast<long long>(end));
    JAGE_CHECK(bound >= 1.49f && bound <= 1.51f);
    JAGE_CHECK(ended_at(r, e, 200) == 1 + static_cast<std::uint64_t>(end / kStep + (end % kStep != 0 ? 1 : 0)));
}

// curve_bound: the keys, a segment's interior extremum, the step and zero-width shortcuts, and a negative multiplier stays a bound
JAGE_TEST(stop, curve_bound_covers_extrema_shortcuts_and_a_negative_multiplier) {
    JAGE_CHECK(v::curve_bound(v::constant(-2)) == 2 && v::curve_bound(v::between(-3, 1)) == 3);
    const v::ParticleCurve bump = v::curve({{0, 0, 4, 4}, {1, 0, -4, -4}}, -2);  // h(0.5) = 1, times -2
    JAGE_CHECK(std::fabs(v::curve_bound(bump) - 2) < 1e-5f);
    const v::ParticleCurve step = v::curve({{0, 1, 0, std::numeric_limits<float>::infinity()}, {1, 3, 0, 0}}, 1);
    JAGE_CHECK(v::curve_bound(step) == 3);
    const v::ParticleCurve flat_zero = v::curve({{0.5f, 1, 0, 0}, {0.5f, 7, 0, 0}}, 1);
    JAGE_CHECK(v::curve_bound(flat_zero) == 7);
    JAGE_CHECK(v::stop_ticks(std::numeric_limits<double>::quiet_NaN()) == 0 && v::stop_ticks(-1) == 0);
    v::ParticleEmitter m;
    m.duration = std::numeric_limits<float>::quiet_NaN();
    JAGE_CHECK(v::stop_end(m, kHz) == 0);
    m.duration = -5;
    JAGE_CHECK(v::stop_end(m, kHz) == 0);
}

// Time scale 0.5 and 2 fire at the same game step, also for a system on unscaled time; simulation_speed 2 halves the steps; speed 0
// never fires.
JAGE_TEST(stop, time_scale_leaves_the_step_and_simulation_speed_scales_it) {
    struct Death final : jage::sim::StepObserver {
        Entity e{};
        std::uint64_t at = 0;
        void before_step(jage::sim::Simulation&, std::uint64_t) override {}
        void after_step(jage::sim::Simulation& s, std::uint64_t k) override { if (at == 0 && !s.world().alive(e)) at = k; }
    };
    for (const double scale : {0.5, 2.0})
        for (const bool unscaled : {false, true}) {
            Rig r;
            Death d;
            d.e = effect(r.w, v::ParticleStopAction::Destroy);
            r.w.get<v::ParticleEmitter>(d.e)->use_unscaled_time = unscaled;
            JAGE_CHECK(r.sim.set_time_scale(scale));
            r.sim.set_observer(&d);
            for (int f = 0; f < 400 && d.at == 0; ++f) (void)r.sim.frame(kFrameNs);
            r.sim.set_observer(nullptr);
            std::printf("    time scale %.1f, unscaled %d: destroyed in step %llu\n", scale, unscaled ? 1 : 0, static_cast<unsigned long long>(d.at));
            JAGE_CHECK(d.at == 46);
        }
    Rig fast;
    const Entity e = effect(fast.w, v::ParticleStopAction::Destroy);
    fast.w.get<v::ParticleEmitter>(e)->simulation_speed = 2;
    JAGE_CHECK(ended_at(fast, e, 100) == 24);
    Rig still;
    const Entity s = effect(still.w, v::ParticleStopAction::Destroy);
    still.w.get<v::ParticleEmitter>(s)->simulation_speed = 0;
    JAGE_CHECK(ended_at(still, s, 200) == 0 && still.stop(s).state == v::ParticleStopState::Running);
}

// Each start: play on awake on the first enabled step, an authored playing, a Play request, a child of a started parent. Callback
// and None start no count.
JAGE_TEST(stop, every_start_trigger_starts_the_count) {
    Rig r;
    const Entity awake = effect(r.w, v::ParticleStopAction::Destroy);
    const Entity authored = effect(r.w, v::ParticleStopAction::Destroy);
    r.w.get<v::ParticleEmitter>(authored)->play_on_awake = false;
    r.w.get<v::ParticleEmitter>(authored)->playing = true;
    const Entity requested = effect(r.w, v::ParticleStopAction::Disable);
    r.w.get<v::ParticleEmitter>(requested)->play_on_awake = false;
    const Entity child = effect(r.w, v::ParticleStopAction::Destroy);
    r.w.get<v::ParticleEmitter>(child)->play_on_awake = false;
    JAGE_CHECK(jage::ecs::set_parent(r.w, child, awake));
    const Entity callback = effect(r.w, v::ParticleStopAction::Callback);
    (void)r.sim.step_once();
    JAGE_CHECK(r.stop(awake).state == v::ParticleStopState::Running && r.stop(authored).state == v::ParticleStopState::Running);
    JAGE_CHECK(r.stop(child).state == v::ParticleStopState::Running && r.stop(requested).state == v::ParticleStopState::None);
    JAGE_CHECK(!r.stop(callback).counted && !v::stop_finished(r.w, callback) && v::stop_ticks_remaining(r.w, callback) == -1);
    JAGE_CHECK(v::stop_finished(r.w, requested) && v::stop_ticks_remaining(r.w, requested) == -1);
    r.sys().play(requested, true);
    (void)r.sim.step_once();
    JAGE_CHECK(r.stop(requested).state == v::ParticleStopState::Running && r.w.get_read<v::ParticleEmitter>(requested)->playing && !v::stop_finished(r.w, requested));
    JAGE_CHECK(r.w.get_read<v::ParticleState>(requested)->playing);
}

// Each request row: Play on a running emitting system, Play after Stop, after the emission ended and after Pause, Pause, Stop,
// Stop(clear), Stop on a system that never started, and both Simulate ops.
JAGE_TEST(stop, every_request_row_moves_the_count_as_its_table_says) {
    Rig r;
    const Entity e = effect(r.w, v::ParticleStopAction::Disable);
    const Entity idle = effect(r.w, v::ParticleStopAction::Disable);
    r.w.get<v::ParticleEmitter>(idle)->play_on_awake = false;
    (void)r.sim.run(5);  // started in step 1: four steps counted
    JAGE_CHECK(r.stop(e).ticks == 4 * kStep);
    r.sys().play(e, false);
    (void)r.sim.step_once();
    JAGE_CHECK(r.stop(e).ticks == 5 * kStep);  // running and emitting: nothing
    r.sys().pause(e, false);
    (void)r.sim.run(3);
    JAGE_CHECK(r.stop(e).state == v::ParticleStopState::Paused && r.stop(e).ticks == 5 * kStep && r.w.get_read<v::ParticleState>(e)->paused);
    r.sys().play(e, false);
    (void)r.sim.step_once();
    JAGE_CHECK(r.stop(e).state == v::ParticleStopState::Running && r.stop(e).ticks == 6 * kStep && !r.w.get_read<v::ParticleState>(e)->paused);  // resumed
    r.sys().stop(e, false, false);
    (void)r.sim.step_once();
    JAGE_CHECK(r.stop(e).stopped && r.stop(e).end == 6 * kStep + 15 * kStep && r.stop(e).ticks == 7 * kStep);  // the longest lifetime after the stop
    r.sys().play(e, false);
    (void)r.sim.step_once();
    JAGE_CHECK(!r.stop(e).stopped && r.stop(e).ticks == kStep && r.stop(e).end == 45 * kStep);  // restarted after the stop
    (void)r.sim.run(30);
    JAGE_CHECK(r.stop(e).ticks == 31 * kStep);  // the emission (30 steps) ended
    r.sys().play(e, false);
    (void)r.sim.step_once();
    JAGE_CHECK(r.stop(e).ticks == kStep);  // restarted
    r.sys().stop(idle, false, false);
    (void)r.sim.step_once();
    JAGE_CHECK(r.stop(idle).state == v::ParticleStopState::None && r.stop(idle).end == 0 && !r.stop(idle).stopped);  // never started: nothing
    r.sys().simulate(e, 0.5f, false, true);
    (void)r.sim.step_once();
    JAGE_CHECK(r.stop(e).ticks == 30 * kStep + kStep);  // restarted at 0, half a second added, then the step
    r.sys().simulate(e, 0.1f, false, false);
    (void)r.sim.step_once();
    JAGE_CHECK(r.stop(e).ticks == 31 * kStep + 6 * kStep + kStep && r.stop(e).state == v::ParticleStopState::Running);
    r.sys().stop(e, false, true);
    (void)r.sim.step_once();
    JAGE_CHECK(r.stop(e).state == v::ParticleStopState::Fired && !r.w.enabled(e));  // Stop(clear) fires at the next step
}

// Re-enabled after its Disable fired, a play-on-awake system restarts its drawing and its count.
JAGE_TEST(stop, re_enable_after_disable_restarts_drawing_and_count) {
    Rig r;
    const Entity e = effect(r.w, v::ParticleStopAction::Disable);
    JAGE_CHECK(ended_at(r, e, 100) == 46);
    JAGE_CHECK(r.w.get_read<v::ParticleState>(e)->finished && r.w.get_read<v::ParticleData>(e)->particles.empty());
    r.w.set_enabled(e, true);
    (void)r.sim.step_once();
    JAGE_CHECK(r.stop(e).state == v::ParticleStopState::Running && r.stop(e).ticks == 0);
    JAGE_CHECK(r.w.get_read<v::ParticleState>(e)->playing && !r.w.get_read<v::ParticleState>(e)->finished);
    JAGE_CHECK(ended_at(r, e, 100) == 47 + 45);
}

// A running system without a count that gains one (loop turned off, stop action None set to Destroy or Disable) counts from that
// step and fires its bound later, never in the step it gains the count.
JAGE_TEST(stop, a_running_system_that_gains_a_count_counts_from_then) {
    enum class Change { LoopOff, NoneToDestroy, NoneToDisable };
    for (const Change c : {Change::LoopOff, Change::NoneToDestroy, Change::NoneToDisable}) {
        Rig r;
        const Entity e = effect(r.w, c == Change::LoopOff ? v::ParticleStopAction::Destroy : v::ParticleStopAction::None);
        if (c == Change::LoopOff) r.w.get<v::ParticleEmitter>(e)->loop = true;
        (void)r.sim.run(30);
        JAGE_CHECK(r.stop(e).state == v::ParticleStopState::Running && !r.stop(e).counted);
        v::ParticleEmitter& m = *r.w.get<v::ParticleEmitter>(e);
        if (c == Change::LoopOff) m.loop = false;
        else m.stop_action = c == Change::NoneToDestroy ? v::ParticleStopAction::Destroy : v::ParticleStopAction::Disable;
        (void)r.sim.step_once();
        JAGE_CHECK(r.w.alive(e) && r.w.enabled(e) && r.stop(e).counted && r.stop(e).ticks == 0 && r.stop(e).end == 45 * kStep);
        const std::uint64_t at = ended_at(r, e, 100);
        std::printf("    change %d: ended in step %llu\n", static_cast<int>(c), static_cast<unsigned long long>(at));
        JAGE_CHECK(at == 31 + 45);
    }
}

// The stop action set to Destroy, then a stop, on a running system without a count: the action waits the longest lifetime.
JAGE_TEST(stop, stop_after_setting_destroy_waits_the_longest_lifetime) {
    Rig r;
    const Entity e = effect(r.w, v::ParticleStopAction::None);
    (void)r.sim.run(30);
    JAGE_CHECK(r.stop(e).state == v::ParticleStopState::Running && !r.stop(e).counted);
    r.w.get<v::ParticleEmitter>(e)->stop_action = v::ParticleStopAction::Destroy;
    r.sys().stop(e, false, false);
    (void)r.sim.step_once();
    JAGE_CHECK(r.w.alive(e) && r.stop(e).stopped && r.stop(e).end == 15 * kStep && r.stop(e).ticks == kStep);
    JAGE_CHECK(ended_at(r, e, 100) == 31 + 14);
}

// A Presentation script's request between steps changes no hash and no drawing until the next step applies it.
JAGE_TEST(stop, a_queued_request_changes_no_hash_until_the_next_step) {
    Rig r;
    const Entity e = effect(r.w, v::ParticleStopAction::Destroy);
    (void)r.sim.run(3);
    r.sim.present(kFrameNs);
    const std::uint64_t before = jage::ecs::world_hash(r.w);
    r.sys().stop(e, true, false);
    r.sim.present(kFrameNs);
    JAGE_CHECK(jage::ecs::world_hash(r.w) == before);
    JAGE_CHECK(!r.stop(e).stopped && r.w.get_read<v::ParticleState>(e)->emitting);
    (void)r.sim.step_once();
    JAGE_CHECK(r.stop(e).stopped && !r.w.get_read<v::ParticleState>(e)->emitting);
}

// A trail renderer's autodestruct fires `time` of steps after its last move.
JAGE_TEST(stop, trail_autodestruct_fires_time_after_the_last_move) {
    Rig r;
    v::link_vfx_components();
    const Entity t = r.w.create<jage::scene::Transform, v::TrailRenderer>();
    r.w.get<v::TrailRenderer>(t)->autodestruct = true;
    r.w.get<v::TrailRenderer>(t)->time = 0.5f;
    for (int k = 1; k <= 10; ++k) {
        r.w.get<jage::scene::Transform>(t)->position.x = static_cast<float>(k);
        (void)r.sim.step_once();
    }
    JAGE_CHECK(r.w.get_read<v::TrailStop>(t) != nullptr && r.w.get_read<v::TrailStop>(t)->idle == 0);
    JAGE_CHECK(ended_at(r, t, 100) == 40);
}

// TrailStop copies the trail's settings, so a trail whose time differs on one machine shows in the world hash.
JAGE_TEST(stop, a_trail_stop_divergence_shows_in_the_hash) {
    std::uint64_t hashes[2] = {};
    for (int k = 0; k < 2; ++k) {
        Rig r;
        v::link_vfx_components();
        const Entity t = r.w.create<jage::scene::Transform, v::TrailRenderer>();
        r.w.get<v::TrailRenderer>(t)->time = k == 0 ? 0.5f : 0.6f;
        (void)r.sim.step_once();
        hashes[k] = jage::ecs::world_hash(r.w);
    }
    JAGE_CHECK(hashes[0] != hashes[1]);
}

// The GPU path's drawing moves the stop step no more than the CPU path's (the renderer job).
JAGE_TEST(stopgpu, destroy_on_the_gpu_path_fires_at_the_bound_step) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("vfx-tests", true, "the GPU path's stop step");
    if (!dev) return;
    if (!jage::jobs::started()) jage::jobs::start();
    jage::renderer::Renderer rn(*dev);
    std::string error;
    JAGE_CHECK(rn.init(error));
    v::attach_renderer(rn);
    {
        Rig r;
        jage::renderer::TestScene ts;
        JAGE_CHECK(jage::renderer::build_test_scene(rn, r.w, ts, error));
        const Entity e = effect(r.w, v::ParticleStopAction::Destroy);
        v::ParticleEmitter& m = *r.w.get<v::ParticleEmitter>(e);
        m.path = v::ParticlePath::Gpu;
        m.max_particles = 2000;
        m.emission_rate = v::constant(300);
        // a device without the GPU simulation holds the same bound on the CPU path
        const bool form = v::gpu_simulates(rn);
        if (!form) std::printf("    %s simulates no particle on the GPU: the emitter takes the CPU path\n", dev->capabilities().device_name.c_str());
        r.sys().set_gpu(form);
        std::vector<std::uint8_t> img;
        bool on_gpu = false;
        std::uint64_t died = 0;
        for (int k = 0; k < 60 && died == 0; ++k) {
            (void)r.sim.step_once();
            if (!r.w.alive(e)) { died = r.sim.step(); break; }
            r.sim.present(kFrameNs);
            on_gpu = on_gpu || r.w.get_read<v::ParticleState>(e)->on_gpu;
            JAGE_CHECK(rn.render_to_image(r.w, jage::renderer::test_scene_settings(), img, error));
        }
        std::printf("    on the GPU path %d, destroyed at step %llu\n", on_gpu ? 1 : 0, static_cast<unsigned long long>(died));
        JAGE_CHECK(on_gpu == form && died == 46);
    }
    v::detach_renderer(rn);
    jage::jobs::stop();
}

// A view that plays an edited world: the effect that ends takes no authored entity along, and nothing of it stays.
JAGE_TEST(stop, an_edit_view_keeps_the_entities_of_an_effect_that_ends) {
    jage::ecs::World w;
    std::vector<jage::ecs::Entity> es;
    for (const v::ParticleStopAction action : {v::ParticleStopAction::Destroy, v::ParticleStopAction::Disable}) {
        const jage::ecs::Entity e = w.create<jage::scene::Transform, jage::ecs::StableId, v::ParticleEmitter>();
        w.get<jage::ecs::StableId>(e)->value = 7 + es.size();
        v::ParticleEmitter& m = *w.get<v::ParticleEmitter>(e);
        m.loop = false;
        m.duration = 0.2f;
        m.stop_action = action;
        es.push_back(e);
    }
    v::System& sys = v::system_for(w);
    sys.set_edit_view(true);
    std::uint32_t played = 0;
    for (int i = 0; i < 600; ++i) { sys.update(1.0f / 60); played += sys.stats().emitted; }
    const auto components = [&] { return w.has<v::ParticleState>(es[0]) || w.has<v::ParticleStop>(es[0]) || w.has<v::ParticleData>(es[1]); };
    JAGE_CHECK(played > 0 && components());
    for (const jage::ecs::Entity e : es) JAGE_CHECK(w.alive(e) && w.enabled(e));
    v::release_presentation(w);
    JAGE_CHECK(!components() && v::system_of(w) == nullptr && w.entity_count() == es.size());
}
