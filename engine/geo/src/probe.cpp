#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <memory>
#include <vector>

#include "jage/core/detmath.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/probes.hpp"
#include "jage/geo/geo.hpp"
#include "jage/scene/components.hpp"
#include "ships_scenario.hpp"
#include "jage/scene/origin.hpp"

#if defined(__clang__)
#pragma STDC FP_CONTRACT OFF
#pragma clang fp contract(off)
#elif defined(_MSC_VER)
#pragma fp_contract(off)
#else
#pragma STDC FP_CONTRACT OFF
#endif

namespace jage::geo {
namespace g = core::geo;
namespace {

using detail::Ships;
using detail::add_ship_systems;
using detail::kStartLat;
using detail::kStartLon;
using detail::make_ship;

struct ListenerCount {
    std::uint64_t calls = 0;
    static void on_shift(const OriginShift&, void* user) { ++static_cast<ListenerCount*>(user)->calls; }
};

double distance3(const core::Vec3d& a, const core::Vec3d& b) noexcept { return g::length(g::sub(a, b)); }
core::Vec3d widen(const schema::Vec3& v) noexcept { return {static_cast<double>(v.x), static_cast<double>(v.y), static_cast<double>(v.z)}; }

// mode 0: the measured run (origin on ship A, then on the camera); 1: no floating origin; 2: requested shifts every 97 steps
struct ProbeRun {
    std::vector<std::uint64_t> hashes;
    OriginProbeResult r;
};
ProbeRun run_probe(int mode, std::uint64_t steps, double separation, bool flat) {
    ProbeRun out;
    ecs::World w;
    sim::Simulation sim(w, 100);
    Ships d(w);
    ecs::Entity a{}, b{};
    if (flat) {
        scene::set_world_space(w, WorldSpace::Flat);
        a = w.create<WorldPosition, scene::Transform>();
        *w.get<WorldPosition>(a) = WorldPosition{{0.0, 0.0, 0.0}, {}};
        b = w.create<WorldPosition, scene::Transform>();
        *w.get<WorldPosition>(b) = WorldPosition{{separation, 0.0, 0.0}, {}};
    } else {
        a = make_ship(w, kStartLat, kStartLon, 90, 0.1);  // 0.1 m/s: 1 mm per 10 ms step
        const g::GeodesicDirect east = g::geodesic_direct(kStartLat, kStartLon, 90, separation);
        b = make_ship(w, east.lat2, east.lon2, east.azi2, 0.1);
    }
    const ecs::Entity cam = detail::make_chase(w, b);
    std::string error;
    ecs::Entity flat_ids[3] = {a, b, cam};
    if (flat) {
        sim::System step_flat;
        step_flat.name = "geo-flat-probe-ships";
        step_flat.subsystem = "geo";
        step_flat.group = schema::SystemGroup::Simulation;
        step_flat.main = [](ecs::World& world, const sim::Tick& tk, void* user) {
            const auto* ids = static_cast<const ecs::Entity*>(user);
            const double dx = 0.1 * tk.dt;
            world.get<WorldPosition>(ids[0])->ecef.x += dx;
            world.get<WorldPosition>(ids[1])->ecef.x += dx;
            const WorldPosition& bp = *world.get_read<WorldPosition>(ids[1]);
            WorldPosition& cp = *world.get<WorldPosition>(ids[2]);
            cp.ecef = {bp.ecef.x - 100.0, bp.ecef.y + 30.0, bp.ecef.z};
            cp.rotation = bp.rotation;
        };
        step_flat.user = flat_ids;
        if (sim.add(step_flat, &error) == sim::kNoSystem) { core::emit(core::Severity::Error, "geo", "floating-origin probe: " + error); return out; }
    } else {
        if (!add_ship_systems(sim, d, error)) { core::emit(core::Severity::Error, "geo", "floating-origin probe: " + error); return out; }
    }
    std::unique_ptr<FloatingOrigin> origin;
    ListenerCount listener;
    if (mode != 1) {
        origin = flat ? FloatingOrigin::flat(sim, w.get_read<WorldPosition>(a)->ecef, 1000)
                      : std::make_unique<FloatingOrigin>(sim, w.get_read<WorldPosition>(a)->ecef, 1000);
        origin->set_focus(a);
        origin->add_listener(&ListenerCount::on_shift, &listener);
        origin->sync_transforms();
    }
    const std::uint64_t half = steps / 2;
    core::Vec3d prev_exact{}, prev_float{};
    bool have_prev = false;
    for (std::uint64_t k = 1; k <= steps; ++k) {
        if (mode == 0 && k == half + 1) origin->set_focus(cam);  // the host moves the focus between steps
        if (mode == 2 && k % 97 == 0) origin->request(w.get_read<WorldPosition>(k % 194 == 0 ? a : b)->ecef);
        (void)sim.run(1);
        // the simulation state: every WorldPosition bit
        double bits[3 * 7];
        const ecs::Entity ents[3] = {a, b, cam};
        for (int i = 0; i < 3; ++i) {
            const WorldPosition& p = *w.get_read<WorldPosition>(ents[i]);
            const double v[7] = {p.ecef.x, p.ecef.y, p.ecef.z, p.rotation.x, p.rotation.y, p.rotation.z, p.rotation.w};
            std::memcpy(bits + i * 7, v, sizeof v);
        }
        out.hashes.push_back(core::xxh64(bits, sizeof bits));
        if (mode != 0) continue;
        const WorldOrigin st = origin->state();
        const g::LocalFrame frame = flat ? g::LocalFrame{st.ecef, {}} : origin->frame();
        const core::Vec3d exact_b = flat ? g::sub(w.get_read<WorldPosition>(b)->ecef, st.ecef) : g::to_local(frame, w.get_read<WorldPosition>(b)->ecef);
        const core::Vec3d float_b = widen(w.get_read<scene::Transform>(b)->position);
        const double err = distance3(exact_b, float_b);
        if (k <= half) {
            out.r.far_error_fixed = std::max(out.r.far_error_fixed, err);
            continue;
        }
        out.r.far_error_floating = std::max(out.r.far_error_floating, err);
        const core::Vec3d exact_cam = flat ? g::sub(w.get_read<WorldPosition>(cam)->ecef, st.ecef) : g::to_local(frame, w.get_read<WorldPosition>(cam)->ecef);
        const core::Vec3d float_cam = widen(w.get_read<scene::Transform>(cam)->position);
        // what the view sees: the ship relative to the camera, subtracted in float as the renderer's matrices do
        const schema::Vec3 rel{static_cast<float>(float_b.x) - static_cast<float>(float_cam.x), static_cast<float>(float_b.y) - static_cast<float>(float_cam.y),
                               static_cast<float>(float_b.z) - static_cast<float>(float_cam.z)};
        out.r.camera_relative = std::max(out.r.camera_relative, distance3(widen(rel), g::sub(exact_b, exact_cam)));
        const bool shifted_now = st.shifted_at == sim.step();
        if (have_prev && !shifted_now) out.r.step_error = std::max(out.r.step_error, distance3(g::sub(float_b, prev_float), g::sub(exact_b, prev_exact)));
        prev_exact = exact_b;
        prev_float = float_b;
        have_prev = true;
        const schema::Quat fq = w.get_read<scene::Transform>(b)->rotation;
        const core::Quatd eq = flat ? w.get_read<WorldPosition>(b)->rotation : local_rotation(frame, *w.get_read<WorldPosition>(b));
        // angle of conj(float) * exact: 2 atan2(|vector part|, |w|), independent of the float norm
        const core::Quatd conj{-static_cast<double>(fq.x), -static_cast<double>(fq.y), -static_cast<double>(fq.z), static_cast<double>(fq.w)};
        const core::Quatd diff = g::mul(conj, eq);
        const double angle = 2 * core::detmath::atan2(std::sqrt(diff.x * diff.x + diff.y * diff.y + diff.z * diff.z), std::fabs(diff.w));
        out.r.rotation_error = std::max(out.r.rotation_error, angle);
    }
    out.r.steps = steps;
    out.r.separation = separation;
    if (origin != nullptr) {
        out.r.shifts = origin->state().shifts;
        out.r.shift_step = origin->state().shifted_at;
    }
    out.r.listener_calls = listener.calls;
    return out;
}

bool probe_floating_origin() {
    const OriginProbeResult r = measure_floating_origin(600, 200000);
    if (!r.passed())
        core::emit(core::Severity::Error, "geo",
                   "floating-origin probe: far ship " + std::to_string(r.far_error_fixed) + " m fixed, " + std::to_string(r.far_error_floating) +
                       " m after " + std::to_string(r.shifts) + " shifts, camera-relative " + std::to_string(r.camera_relative) + " m, step " +
                       std::to_string(r.step_error) + " m, simulation identical " + (r.simulation_identical ? "yes" : "no"));
    return r.passed();
}

}  // namespace

bool OriginProbeResult::passed() const noexcept {
    return shifts >= 1 && listener_calls == shifts && far_error_floating < 1e-3 && camera_relative < 1e-3 && step_error < 1e-3 && rotation_error < 1e-6 &&
           simulation_identical && far_error_fixed > 1e-3;
}

OriginProbeResult measure_floating_origin(std::uint64_t steps, double separation, bool flat) {
    ProbeRun measured = run_probe(0, steps, separation, flat);
    const ProbeRun fixed = run_probe(1, steps, separation, flat);
    const ProbeRun requested = run_probe(2, steps, separation, flat);
    measured.r.simulation_identical = !measured.hashes.empty() && measured.hashes == fixed.hashes && measured.hashes == requested.hashes;
    return measured.r;
}

}  // namespace jage::geo

JAGE_TEST_SCENE_PROBE("floating-origin", "geo", &jage::geo::probe_floating_origin);
