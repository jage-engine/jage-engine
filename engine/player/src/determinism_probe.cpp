// On-device determinism probe (--determinism-probe): hashes physics, sim, ecs, geo and vfx across 1 and 4 workers.
#include "jage/player/determinism_probe.hpp"

#include <memory>
#include <string>
#include <utility>

#include "jage/core/diagnostics.hpp"
#include "jage/ecs/determinism.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/geo/geo.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/physics/physics.hpp"
#include "jage/sim/sim.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/transform.hpp"
#include "jage/vfx/curves.hpp"
#include "jage/vfx/preview.hpp"

namespace jage::player {
namespace {

std::uint64_t mix_hash(std::uint64_t a, std::uint64_t b) noexcept {
    constexpr std::uint64_t kPrime = 1099511628211ULL;
    std::uint64_t h = 14695981039346656037ULL;
    for (std::uint64_t v : {a, b}) {
        for (int i = 0; i < 8; ++i) {
            h ^= (v >> (i * 8)) & 0xFFULL;
            h *= kPrime;
        }
    }
    return h;
}

template <typename Fn>
DeterminismProbeEntry run_group(const char* name, Fn&& run_once) {
    DeterminismProbeEntry out;
    out.group = name;
    std::uint64_t h1 = 0, h4 = 0;
    std::string err1, err4;
    const bool ok1 = run_once(1u, h1, err1);
    if (!ok1) {
        out.error = err1.empty() ? "1-worker run failed" : err1;
        return out;
    }
    const bool ok4 = run_once(4u, h4, err4);
    if (!ok4) {
        out.error = err4.empty() ? "4-worker run failed" : err4;
        return out;
    }
    if (h1 != h4) {
        out.error = "1-worker hash " + ecs::hash_text(h1) + " != 4-worker hash " + ecs::hash_text(h4);
        return out;
    }
    out.hash = h1;
    out.ok = true;
    return out;
}

bool run_sim_scenario(std::string_view scenario, std::uint64_t seed, std::size_t entities, std::uint64_t steps, unsigned workers, std::uint64_t& hash, std::string& error) {
    jobs::start(workers);
    bool ok = false;
    {
        ecs::World w;
        sim::Simulation s(w, 100);
        const std::unique_ptr<sim::ScenarioData> data = sim::create_scenario(scenario, s, w, seed, entities, error);
        if (data != nullptr) {
            (void)s.run(steps);
            hash = ecs::world_hash(w);
            ok = true;
        }
    }
    jobs::stop();
    return ok;
}

}  // namespace

DeterminismProbeReport run_determinism_probe() {
    const bool had_jobs = jobs::started();
    const std::uint32_t prev_workers = had_jobs ? jobs::worker_count() : 0u;
    if (had_jobs) jobs::stop();

    DeterminismProbeReport rep;
    rep.entries.reserve(5);

    rep.entries.push_back(run_group("physics", [](unsigned workers, std::uint64_t& hash, std::string&) {
        jobs::start(workers);
        const physics::SceneReport sr = physics::run_scene(120, 30, 1);
        const physics::PileReport pr = physics::run_pile(64, 60, 1);
        jobs::stop();
        hash = mix_hash(sr.hash, pr.hash);
        return true;
    }));

    rep.entries.push_back(run_group("sim", [](unsigned workers, std::uint64_t& hash, std::string& error) {
        return run_sim_scenario("multirate", 7, 200, 300, workers, hash, error);
    }));

    rep.entries.push_back(run_group("ecs", [](unsigned workers, std::uint64_t& hash, std::string& error) {
        const ecs::Scenario* sc = ecs::find_scenario("ecs-churn");
        if (sc == nullptr) {
            error = "ecs-churn scenario is not registered";
            return false;
        }
        ecs::ScenarioOptions o;
        o.seed = 17;
        o.entities = 500;
        o.steps = 200;
        o.workers = workers;
        const std::vector<std::uint64_t> hashes = ecs::run_scenario(*sc, o);
        if (hashes.empty()) {
            error = "ecs-churn produced no hashes";
            return false;
        }
        hash = hashes.back();
        return true;
    }));

    rep.entries.push_back(run_group("geo", [](unsigned workers, std::uint64_t& hash, std::string& error) {
        geo::link_ships_scenario();
        return run_sim_scenario("geo-ships", 19, 64, 300, workers, hash, error);
    }));

    rep.entries.push_back(run_group("vfx", [](unsigned workers, std::uint64_t& hash, std::string& error) {
        jobs::start(workers);
        vfx::link_vfx_components();
        ecs::World world;
        for (std::uint32_t i = 1; i <= 16; ++i) {
            const auto entity = world.create<scene::Transform, vfx::ParticleEmitter>();
            auto& emitter = *world.get<vfx::ParticleEmitter>(entity);
            emitter.auto_random_seed = false;
            emitter.seed = i;
            emitter.emission_rate = vfx::constant(60);
        }
        scene::TransformSystem transforms;
        auto& system = vfx::system_for(world);
        for (int step = 0; step < 60; ++step) {
            (void)transforms.update(world);
            system.update(1.0f / 60.0f, 1);
        }
        const bool ok = system.stats().particles != 0;
        if (ok) hash = vfx::state_hash(world);
        else error = "no particles emitted";
        vfx::release_system(world);
        jobs::stop();
        return ok;
    }));

    rep.ok = true;
    for (const DeterminismProbeEntry& e : rep.entries) {
        if (!e.ok) {
            rep.ok = false;
            break;
        }
    }

    if (had_jobs) jobs::start(prev_workers);
    return rep;
}

int emit_determinism_probe() {
    const DeterminismProbeReport rep = run_determinism_probe();
    for (const DeterminismProbeEntry& e : rep.entries) {
        if (e.ok) core::emit(core::Severity::Info, "player", "determinism: " + e.group + " hash " + ecs::hash_text(e.hash));
        else core::emit(core::Severity::Error, "player", "determinism: " + e.group + " FAILED (" + e.error + ")");
    }
    core::emit(rep.ok ? core::Severity::Info : core::Severity::Error, "player",
               rep.ok ? "determinism: all 5 groups matched across worker counts" : "determinism: FAILED");
    return rep.ok ? 0 : 1;
}

}  // namespace jage::player
