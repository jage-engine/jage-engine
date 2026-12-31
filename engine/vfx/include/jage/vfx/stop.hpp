#pragma once
#include <cstdint>
#include <memory>
#include <string>

#include "jage/ecs/ecs.hpp"
#include "jage/vfx/components.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::sim { class Simulation; }

// The strict stop rule (manual 31, "Stop actions"): spawn, the presentation adds, the stop count and its actions, trail autodestruct.
namespace jage::vfx {

class System;

inline constexpr std::int64_t kStopStep = 65536;  // one base step of the count

// Whether a system has a stop count: a non-looping emitter that is no sub-emitter, with Disable or Destroy.
[[nodiscard]] bool stop_counted(const ParticleEmitter& m, bool sub) noexcept;
// Ticks from a start to the stop action: ceil(x * base_hz * 65536), x = the longest start delay + duration + curve_bound(start
// lifetime) summed in double; 0 for NaN or a negative x.
[[nodiscard]] std::int64_t stop_end(const ParticleEmitter& m, std::uint32_t base_hz) noexcept;
// Ticks from a start to the end of emission: the same without the lifetime.
[[nodiscard]] std::int64_t emission_end(const ParticleEmitter& m, std::uint32_t base_hz) noexcept;
// llround(65536 * x), 0 for NaN, zero or a negative x, saturated above.
[[nodiscard]] std::int64_t stop_ticks(double x) noexcept;

// Play, stop, pause and simulate: the hashed ParticleEmitter.playing and ParticleStop, then the presentation half. Attached
// and outside a step the request waits for the start of the next step; inside a step or un-attached it applies at once.
void request_play(System& sys, ecs::Entity e, bool with_children);
void request_stop(System& sys, ecs::Entity e, bool with_children, bool clear);
void request_pause(System& sys, ecs::Entity e, bool with_children);
void request_simulate(System& sys, ecs::Entity e, float seconds, bool with_children, bool restart);
// The queued requests of the system's world, applied now (the start of a step; un-attached: at once).
void apply_requests(System& sys);

// Gameplay reads of the count (C#: Particles.IsFinished, StopTicksRemaining): fired, or a counted system that never started.
[[nodiscard]] bool stop_finished(const ecs::World& w, ecs::Entity e) noexcept;
// end - ticks of a running or paused count, 0 once fired, -1 without a count.
[[nodiscard]] std::int64_t stop_ticks_remaining(const ecs::World& w, ecs::Entity e) noexcept;

// vfx-late on a Simulation: the strict side once per base step.
[[nodiscard]] bool attach_stop(sim::Simulation& sim, System& sys, std::string* error);
// The strict side of an un-attached System::update: before the frame (requests, spawn, adds, starts), after it (count, firing,
// trails), `dt` the frame's scaled seconds.
void stop_before_frame(System& sys);
void stop_after_frame(System& sys, float dt);
void despawn_effects(System& sys);  // the emitters placed particle assets became go; the next update makes them again

}  // namespace jage::vfx

JAGE_FP_STRICT_END
