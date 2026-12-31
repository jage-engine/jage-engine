// Vessel wakes as data (manual 37, "Wakes"): the tracks a world registers each step and the WakeEmitter's system that keeps one.
#include <algorithm>
#include <atomic>
#include <cmath>
#include <deque>
#include <memory>
#include <mutex>
#include <unordered_map>

#include "jage/core/detmath.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/saturate.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/origin.hpp"
#include "jage/sim/sim.hpp"
#include "jage/water/dry.hpp"
#include "jage/water/water.hpp"
#include "jage/weather/weather.hpp"
#include "phase.hpp"

using WakeEmitter = jage::water::WakeEmitter;
JAGE_COMPONENT_IMPL(WakeEmitter, 1) {
    b.doc("a vessel that keeps its own wake: its Transform sampled in simulation time, each sample moved with the flow of the lake or river where it was laid, its track registered each step and drawn into the water surface (manual 37, \"Wakes\")");
    JAGE_FIELD(length).range(0.5, 500).doc("m, the hull at the waterline");
    JAGE_FIELD(beam).range(0.2, 80).doc("m, the hull's width");
    JAGE_FIELD(bluntness).range(0, 1).doc("0 a sharp bow, 1 a square one: a blunter bow raises the bow wave and the divergent waves");
    JAGE_FIELD(propeller).range(0, 1).doc("the propeller's wash behind the stern: 0 none, 1 a tug's");
    JAGE_FIELD(history).range(1, 600).doc("seconds of track kept: the wake fades to nothing at its end");
    JAGE_FIELD(load).range(0, 1).doc("the propeller's load now (0 stopped to 1 full), written into each new sample: the wash follows it, at rest too");
}

namespace jage::water {
namespace {
namespace dm = core::detmath;

// the vessel's state between steps and its stored samples, newest first, each with the moment it was taken and the flow where it was laid
struct Stored { double x = 0, z = 0; float y = 0, heading = 0, speed = 0; double at = 0; float flow_x = 0, flow_z = 0, load = 1; };
struct Emitter {
    bool started = false;
    Stored previous, current;
    double interval = 1;
    std::deque<Stored> samples;
    std::int64_t slot = 0;
    std::size_t track = 0;
};
struct WorldWakes {
    std::vector<WakeTrack> tracks;
    std::size_t first_emitted = SIZE_MAX;
    std::unordered_map<std::uint64_t, Emitter> emitters;
    std::unique_ptr<scene::OriginWatch> origin;
};
std::mutex g_mutex;
std::unordered_map<std::uint64_t, WorldWakes> g_worlds;

void release(ecs::World& world) {
    const std::lock_guard<std::mutex> lock(g_mutex);
    g_worlds.erase(world.id());
}

std::atomic<std::uint64_t> g_emit_ns{0}, g_emit_runs{0};

void follow_origin(ecs::World& world, WorldWakes& wakes) {
    if (!wakes.origin) wakes.origin = std::make_unique<scene::OriginWatch>(world);
    if (!wakes.origin->moved() || wakes.origin->space() == scene::WorldSpace::Flat) return;  // a Flat world keeps its wakes in world coordinates
    const scene::OriginWatch& origin = *wakes.origin;
    const auto mapped_heading = [&](float heading) {
        const double a = static_cast<double>(heading) * 3.14159265358979323846 / 180.0;
        const schema::Vec3 d = origin.map_direction({static_cast<float>(dm::sin(a)), 0, static_cast<float>(dm::cos(a))});
        return static_cast<float>(dm::atan2(static_cast<double>(d.x), static_cast<double>(d.z)) * 180.0 / 3.14159265358979323846);
    };
    for (WakeTrack& track : wakes.tracks)
        for (WakeSample& sample : track.samples) {
            const core::Vec3d p = origin.map(core::Vec3d{sample.x, 0, sample.z});
            sample.x = p.x; sample.z = p.z; sample.heading = mapped_heading(sample.heading);
        }
    for (auto& [id, emitter] : wakes.emitters) {
        (void)id;
        const auto move = [&](Stored& sample) {
            const core::Vec3d sp = origin.map(core::Vec3d{sample.x, static_cast<double>(sample.y), sample.z});
            const schema::Vec3 flow = origin.map_direction({sample.flow_x, 0, sample.flow_z});
            sample.x = sp.x; sample.y = static_cast<float>(sp.y); sample.z = sp.z;
            sample.heading = mapped_heading(sample.heading);
            sample.flow_x = flow.x; sample.flow_z = flow.z;
        };
        move(emitter.previous);
        move(emitter.current);
        for (Stored& sample : emitter.samples) move(sample);
    }
}

void emit_wakes(ecs::World& world, const sim::Tick& tick, std::uint32_t base_hz) {
    JAGE_PROFILE_ZONE("water.wake.emit", "water");
    const std::int64_t t0 = platform::monotonic_ns();
    struct Row { ecs::Entity entity; WakeEmitter emitter; scene::Transform transform; };
    std::vector<Row> rows;
    {
        ecs::Query q(world, ecs::QueryDesc{{ecs::type_id<WakeEmitter>(), ecs::type_id<scene::Transform>()}, {}, {}, {}, false});
        for (ecs::ChunkView& v : q.chunks())
            for (std::uint32_t r = 0; r < v.count; ++r)
                if (v.enabled(r)) rows.push_back({v.entities()[r], v.get_read<WakeEmitter>()[r], v.get_read<scene::Transform>()[r]});
    }
    {
        const std::lock_guard<std::mutex> lock(g_mutex);
        follow_origin(world, g_worlds[world.id()]);
    }
    if (rows.empty()) return;
    std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.entity.id() < b.entity.id(); });
    const double dt = tick.dt > 0 ? tick.dt : 1.0 / std::max(1u, base_hz);
    // the water's clock: the game's surface time when set (a replay's recording time), else the simulation's
    double clock = tick.elapsed;
    (void)surface_time(world, clock);
    std::vector<WakeTrack> made;
    std::unordered_map<std::uint64_t, Emitter> kept;
    {
        const std::lock_guard<std::mutex> lock(g_mutex);
        kept = std::move(g_worlds[world.id()].emitters);
    }
    // a vessel in a dry volume of others moves through no water: its track goes on at rest
    OceanBinding ocean = ocean_at(world, tick.step, base_hz, false);
    if (!ocean.present) ocean.dry = dry_volumes(world);
    const scene::SceneOrigin* scene_origin = scene::find_scene_origin(world);
    const bool flat = scene::world_space(world) == scene::WorldSpace::Flat, flat_origin = flat && scene_origin != nullptr;
    for (const Row& row : rows) {
        Emitter& em = kept[row.entity.id()];
        const scene::Transform& t = row.transform;
        const scene::WorldPosition* wp = flat ? world.get_read<scene::WorldPosition>(row.entity) : nullptr;
        double x = static_cast<double>(t.position.x), z = static_cast<double>(t.position.z);
        float y = t.position.y;
        schema::Quatd q{static_cast<double>(t.rotation.x), static_cast<double>(t.rotation.y), static_cast<double>(t.rotation.z), static_cast<double>(t.rotation.w)};
        if (wp != nullptr) {
            x = wp->ecef.x;
            z = wp->ecef.z;
            y = static_cast<float>(wp->ecef.y);
            q = wp->rotation;
        } else if (flat_origin) {
            x += scene_origin->ecef.x;
            z += scene_origin->ecef.z;
            y = static_cast<float>(static_cast<double>(y) + scene_origin->ecef.y);
        }
        // those past the history go; the others drift with the flow sampled where they were laid (a step samples the flow once,
        // at the vessel)
        const double history = static_cast<double>(std::max(1.0f, row.emitter.history));
        while (!em.samples.empty() && clock - em.samples.back().at > history) em.samples.pop_back();
        // speed through the water: the velocity over ground less the flow here
        schema::Vec2 f{};
        const auto point = flat_origin ? scene::to_local(*scene_origin, {x, double(y), z}) : schema::Vec3{static_cast<float>(x), y, static_cast<float>(z)};
        const bool blocked = !wake_flow(world, ocean, point, row.entity, f);
        double vx = 0, vz = 0;
        const bool first = !em.started;
        if (em.started) { vx = (x - em.current.x) / dt; vz = (z - em.current.z) / dt; }
        em.track = made.size();
        em.started = true;
        // the first step has no velocity yet: its sample is at rest
        const bool still = first || blocked;
        const double rx = still ? 0.0 : vx - static_cast<double>(f.x), rz = still ? 0.0 : vz - static_cast<double>(f.y);
        // the hull's forward axis (+z of its rotation) in the xz plane
        const double qx = q.x, qy = q.y, qz = q.z, qw = q.w;
        const double fx = 2.0 * (qx * qz + qw * qy), fz = 1.0 - 2.0 * (qx * qx + qy * qy);
        Stored now{x, z, y, static_cast<float>(dm::atan2(fx, fz) * 180.0 / 3.14159265358979323846), static_cast<float>(std::sqrt(rx * rx + rz * rz)), clock, f.x, f.y, blocked ? 0.0f : std::clamp(row.emitter.load, 0.0f, 1.0f)};
        em.previous = first ? now : em.current;
        em.current = now;
        em.interval = dt;
        // the track starts where the emitter started, then a sample every kWakeSampleSeconds
        const auto slot = core::saturate_cast<std::int64_t>(std::floor(clock / kWakeSampleSeconds));
        if (first || slot != em.slot) em.samples.push_front(now);
        em.slot = slot;
        WakeTrack track;
        track.length = row.emitter.length;
        track.beam = row.emitter.beam;
        track.bluntness = row.emitter.bluntness;
        track.propeller = row.emitter.propeller;
        track.time = clock;
        track.samples.reserve(em.samples.size() + 1);
        track.samples.push_back({now.x, now.z, now.heading, now.speed, 0.0f, now.load});
        for (const Stored& s : em.samples) {
            const double age = clock - s.at;
            if (age > 0) track.samples.push_back({s.x + static_cast<double>(s.flow_x) * age, s.z + static_cast<double>(s.flow_z) * age, s.heading, s.speed, static_cast<float>(age), s.load});
        }
        made.push_back(std::move(track));
    }
    // an emitter whose entity is gone (or disabled) keeps no samples
    std::erase_if(kept, [&](const auto& kv) {
        const auto i = kv.second.track;
        return i >= rows.size() || rows[i].entity.id() != kv.first;
    });
    const std::lock_guard<std::mutex> lock(g_mutex);
    WorldWakes& ww = g_worlds[world.id()];
    ww.emitters = std::move(kept);
    ww.first_emitted = ww.tracks.size();
    for (WakeTrack& t : made) ww.tracks.push_back(std::move(t));
    g_emit_ns.fetch_add(static_cast<std::uint64_t>(platform::monotonic_ns() - t0), std::memory_order_relaxed);
    g_emit_runs.fetch_add(1, std::memory_order_relaxed);
}

template <class T> T mix(T a, T b, T t, T period = 0) {
    if (t <= 0) return a;
    if (t >= 1) return b;
    if (period > 0) return a + std::remainder(b - a, period) * t;
    return a + (b - a) * t;
}

void clip_wake(WakeTrack& track, double behind) {
    auto& samples = track.samples;
    if (!(behind > 0) || samples.empty()) return;
    track.time -= behind;
    const float age = static_cast<float>(behind);
    auto head = samples.begin();
    while (head + 1 != samples.end() && (head + 1)->age <= age) ++head;
    if (head + 1 != samples.end() && head->age < age) {
        const WakeSample& older = *(head + 1);
        const float part = (age - head->age) / (older.age - head->age);
        head->x = mix(head->x, older.x, static_cast<double>(part));
        head->z = mix(head->z, older.z, static_cast<double>(part));
        head->heading = mix(head->heading, older.heading, part, 360.0f);
        head->speed = mix(head->speed, older.speed, part);
        head->propeller = mix(head->propeller, older.propeller, part);
    }
    samples.erase(samples.begin(), head);
    samples.front().age = 0;
    for (std::size_t i = 1; i < samples.size(); ++i) samples[i].age -= age;
}

}  // namespace

WakeTrack steady_wake(double x, double z, float heading, float speed, float turn_rate, float history, double time, float length, float beam, float bluntness, float propeller, float load) {
    WakeTrack t;
    t.length = length;
    t.beam = beam;
    t.bluntness = bluntness;
    t.propeller = propeller;
    t.time = time;
    constexpr double kDeg = 3.14159265358979323846 / 180.0;
    const double h0 = static_cast<double>(heading) * kDeg, w = static_cast<double>(turn_rate) * kDeg, u = static_cast<double>(speed);
    // now, then the moments the clock passed a multiple of kWakeSampleSeconds, as an emitter stores them
    double first = std::fmod(time, kWakeSampleSeconds);
    if (!(first > 1e-9)) first = kWakeSampleSeconds;
    for (std::size_t i = 0;; ++i) {
        const double a = i == 0 ? 0.0 : first + static_cast<double>(i - 1) * kWakeSampleSeconds;
        if (a > static_cast<double>(history) + 1e-9) break;
        const double h = h0 - w * a;
        // the heading's arc integrated back from now: straight when the vessel does not turn
        const double dx = std::fabs(w) > 1e-12 ? (dm::cos(h) - dm::cos(h0)) / w : a * dm::sin(h0);
        const double dz = std::fabs(w) > 1e-12 ? -(dm::sin(h) - dm::sin(h0)) / w : a * dm::cos(h0);
        t.samples.push_back({x - u * dx, z - u * dz, static_cast<float>(h / kDeg), speed, static_cast<float>(a), load});
    }
    return t;
}

void wake_emit_stats(std::uint64_t& ns, std::uint64_t& runs) { ns = g_emit_ns.load(); runs = g_emit_runs.load(); }

void submit_wake(ecs::World& world, WakeTrack track) {
    const std::lock_guard<std::mutex> lock(g_mutex);
    WorldWakes& wakes = g_worlds[world.id()];
    follow_origin(world, wakes);
    wakes.tracks.push_back(std::move(track));
}

void clear_wakes(ecs::World& world) {
    const std::lock_guard<std::mutex> lock(g_mutex);
    const auto it = g_worlds.find(world.id());
    if (it != g_worlds.end()) {
        it->second.tracks.clear();
        it->second.first_emitted = SIZE_MAX;
    }
}

std::vector<WakeTrack> wakes(const ecs::World& world) { return picture_wakes(world, 0); }

std::vector<WakeTrack> picture_wakes(const ecs::World& world, double behind) {
    const std::lock_guard<std::mutex> lock(g_mutex);
    const auto it = g_worlds.find(world.id());
    if (it == g_worlds.end()) return {};
    const WorldWakes& ww = it->second;
    if (!(behind > 0)) return ww.tracks;
    auto tracks = ww.tracks;
    for (WakeTrack& track : tracks) clip_wake(track, behind);
    if (ww.first_emitted >= tracks.size()) return tracks;
    for (const auto& [id, em] : ww.emitters) {
        (void)id;
        auto& samples = tracks[ww.first_emitted + em.track].samples;
        const double back = std::clamp(behind / em.interval, 0.0, 1.0);
        const auto part = static_cast<float>(back);
        WakeSample& head = samples.front();
        head.x = mix(em.current.x, em.previous.x, back);
        head.z = mix(em.current.z, em.previous.z, back);
        head.heading = mix(em.current.heading, em.previous.heading, part, 360.0f);
        head.speed = mix(em.current.speed, em.previous.speed, part);
        head.propeller = mix(em.current.load, em.previous.load, part);
        // The oldest retained point is the oldest stored point, even when the head crossed a sample.
        for (std::size_t i = 1; i < samples.size(); ++i) {
            const Stored& stored = em.samples[em.samples.size() - (samples.size() - i)];
            samples[i].x -= static_cast<double>(stored.flow_x) * behind;
            samples[i].z -= static_cast<double>(stored.flow_z) * behind;
        }
    }
    return tracks;
}

}  // namespace jage::water

JAGE_SYSTEM("water.wake.clear", "water") {
    s.group(jage::schema::SystemGroup::Simulation).order(-1000000).doc("clears the wake tracks registered in the step before: a step's tracks are those registered during it (manual 37, \"Wakes\")");
}
JAGE_SYSTEM("water.wake.emit", "water") {
    s.group(jage::schema::SystemGroup::LateSimulation).order(100).reads<WakeEmitter, jage::scene::Transform, jage::water::Ocean, jage::water::Water, jage::water::LakeOutline, jage::water::WaterExcluder, jage::weather::Weather, jage::weather::WeatherZone>().doc("keeps every WakeEmitter's track from its Transform after the physics step, each sample moved with the flow where it was laid, and registers it (manual 37, \"Wakes\")");
}

namespace jage::water {
namespace {
std::shared_ptr<void> attach_wakes(sim::Simulation& simulation) {
    std::string error;
    sim::System clear = sim::declared("water.wake.clear");
    clear.main = [](ecs::World& w, const sim::Tick&, void*) { clear_wakes(w); };
    if (simulation.add(std::move(clear), &error) == sim::kNoSystem) { core::emit(core::Severity::Error, "water", "water.wake.clear: " + error); return nullptr; }
    sim::System emit = sim::declared("water.wake.emit");
    emit.user = &simulation;
    emit.main = [](ecs::World& w, const sim::Tick& tick, void* user) { emit_wakes(w, tick, static_cast<sim::Simulation*>(user)->clock().base_hz); };
    if (simulation.add(std::move(emit), &error) == sim::kNoSystem) { core::emit(core::Severity::Error, "water", "water.wake.emit: " + error); return nullptr; }
    return std::shared_ptr<void>(new int(0), [](int* p) { delete p; });
}
}  // namespace
}  // namespace jage::water

static const jage::schema::Registration jage_water_wake_registration{[] {
    jage::sim::register_world_systems(&jage::water::attach_wakes);
    jage::ecs::on_world_destroy(&jage::water::release);
}};
