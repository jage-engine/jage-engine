#pragma once
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

#include "jage/core/loop_time.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/origin.hpp"
#include "jage/sim/sim.hpp"
#include "jage/tween/components.hpp"
#include "hermite.hpp"
#include "jage/tween/stage.hpp"
#include "jage/tween/tween.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

struct JageTweenQueue;
struct JageTweenStageQueue;

namespace jage::tween {
// The fields the bench, the probes and the determinism scenario tween (internal: no docs, no C# surface).
struct TweenProbeValue {
    float value = 0;
    schema::Color tint{};
};

// Internal marker on entities that hold a Space::World transform track.
struct TweenWorldSpace {
    std::uint8_t active = 1;
};

// Internal singleton entity that drives tween.world while any Space::World track exists in the world.
struct TweenWorldDriver {
    std::uint8_t active = 1;
};

enum class RequestOp : std::uint8_t { Move = 0, Scale = 1, Rotate = 2, RotateEuler = 3, Field = 4, Control = 5, ControlAll = 6, Watch = 7, Retarget = 8 };
inline constexpr std::uint8_t kRequestRelative = 1, kRequestFrom = 2, kRequestBySpeed = 4, kRequestSnap = 8, kRequestWatched = 16, kRequestRecordEvents = 32,
                              kRequestFromTo = 64, kRequestRestartClock = 128;
inline constexpr std::uint8_t kRetargetValue = 0, kRetargetVec3 = 1, kRetargetQuat = 2;

// A start or control recorded from a chunk job: an entity of its own from the playback that creates it to the hook that applies it.
struct TweenRequest {
    schema::EntityRef entity{};    // the target or the handle's owner; a placeholder of the scope resolves at the playback
    std::uint64_t target = 0;      // a control by filter: the filter's value
    std::uint64_t field_type = 0;
    double to[4] = {};
    double from_value[4] = {};
    double duration = 1, delay = 0, loop_delay = 0, end_delay = 0, time_scale = 1, argument = 0;
    std::uint32_t serial = 0;      // the serial the start takes, or the handle's
    std::uint32_t tag = 0;
    std::uint32_t field_offset = 0;
    std::int32_t loops = 1;
    std::uint16_t ease = 0, group = 0;
    std::uint8_t op = 0;           // RequestOp
    std::uint8_t loop = 0;
    std::uint8_t flags = 0;        // kRequest*
    std::uint8_t field_kind = 0, field_components = 0;
    std::uint8_t control = 0;      // Control or kRetarget*
    std::uint8_t lane = 0;
    std::uint8_t world_epoch = 0;  // a control's handle: its world
    std::uint8_t filter = 0;       // Filter::By
    std::uint8_t axis_mask = kAxisXYZ;
    std::uint8_t space = 0;        // Space
    std::uint16_t world_slot = 0;
};
static_assert(sizeof(TweenRequest) == 176);
}  // namespace jage::tween
JAGE_SCHEMA_TRAITS_NAMED(jage::tween::TweenProbeValue, "TweenProbeValue");
JAGE_SCHEMA_TRAITS_NAMED(jage::tween::TweenWorldSpace, "TweenWorldSpace");
JAGE_SCHEMA_TRAITS_NAMED(jage::tween::TweenWorldDriver, "TweenWorldDriver");
JAGE_SCHEMA_TRAITS_NAMED(jage::tween::TweenRequest, "TweenRequest");

namespace jage::tween::detail {

// What one base step did to a clock.
struct Advance {
    bool write = false;      // the value at the new phase is due
    bool write_end = false;  // write the exact end value of `end_loop` (loop or end delay entry, or world hold)
    bool started = false;    // the delay ended
    bool loop_done = false;  // a loop boundary was crossed
    bool completed = false;  // the last loop (and any end delay) ended
    bool rewound = false;    // a backward play reached the start
    std::int32_t loop = 0;
    std::int64_t end_loop = 0;
};

[[nodiscard]] core::LoopStep scaled_step(core::LoopTime step, std::int64_t rate) noexcept;
[[nodiscard]] std::int64_t to_scale(double rate) noexcept;
[[nodiscard]] double from_scale(std::int64_t rate) noexcept;
[[nodiscard]] std::int64_t combine_scales(std::int64_t own, std::int64_t group) noexcept;
[[nodiscard]] std::uint64_t hold_steps(double seconds, std::uint32_t base_hz) noexcept;
[[nodiscard]] std::uint32_t next_serial(std::uint32_t tick, std::uint32_t previous, std::uint64_t entity, std::uint32_t lane) noexcept;
[[nodiscard]] Handle make_handle(const ecs::World& w, std::uint64_t owner, std::uint32_t serial, Lane lane) noexcept;
// True for a valid handle the world issued; a handle of another world is false with one Error.
[[nodiscard]] bool own_handle(const ecs::World& w, Handle h);
// The world's queued starts, applied in queue order (main thread).
void drain_queue(ecs::World& w);
// Moves any queued starts stored in the process-wide loose queue for `world_id` into `dst`.
void take_loose_queue(std::uint64_t world_id, std::vector<TweenRequest>& dst);
// Moves any remaining queued starts in `src` back to the process-wide loose queue when a Simulation leaves a live world.
void return_loose_queue(std::uint64_t world_id, std::vector<TweenRequest>& src);
// Drops any loose queued starts for a destroyed world.
void drop_loose_queue(std::uint64_t world_id);
// Drops any loose per-world state (queues and watched events) when a world is destroyed.
void on_world_destroyed(ecs::World& w);
// Companion cold-spec component for each hot track component.
template <typename Track> struct SpecOf;
template <> struct SpecOf<TweenPosition> { using type = TweenPositionSpec; };
template <> struct SpecOf<TweenRotation> { using type = TweenRotationSpec; };
template <> struct SpecOf<TweenScale> { using type = TweenScaleSpec; };
template <> struct SpecOf<TweenChannels> { using type = TweenChannelSpecs; };
template <> struct SpecOf<TweenFields> { using type = TweenFieldSpecs; };
// Loops per base step of a loop of `duration` seconds at `hz`, rounded up so a whole number of steps ends the loop on its last step.
[[nodiscard]] core::LoopTime loops_per_step(double duration, std::uint32_t hz) noexcept;
// Derives `per_step` and `kFlagReverse` for `base_hz` at the spec's time scale.
void resolve_step(TweenClock& c, const TweenSpec& s, std::uint32_t base_hz) noexcept;
// After a time-scale change: updates `kFlagReverse` and rederives `per_step` for the resolved base rate.
void rescale(TweenClock& c, const TweenSpec& s) noexcept;
// A base rate the clock was not derived for: resolve, and a track still at its start takes the exact start phase.
void refresh_step(TweenClock& c, const TweenSpec& s, std::uint32_t base_hz) noexcept;
// The start phase: minus the delay in loops (a whole number of steps exactly once the step is resolved).
[[nodiscard]] core::LoopTime start_phase(const TweenClock& c, const TweenSpec& s) noexcept;
// Where a play begins: the start phase, or the end of the last loop for a negative time scale.
[[nodiscard]] inline core::LoopTime play_start(const TweenClock& c, const TweenSpec& s) noexcept {
    return s.time_scale < 0 && c.loops > 0 ? core::LoopTime{c.loops, 0} : start_phase(c, s);
}

// The eased share and the loop at a phase inside the play (phase at least 0, below the loop count).
struct Sample {
    float eased = 0;
    std::int64_t loop = 0;
};

// The kernels' form of `evaluate`: the table path inline, the same bits.
[[nodiscard]] inline float eased(const EaseTable* tables, std::uint16_t ease, double t) noexcept {
    if (!(t > 0)) return 0.0f;
    if (t >= 1) return 1.0f;
    if (ease == 0 || ease >= kEaseCount) return static_cast<float>(t);
    if (ease_is_closed_form(static_cast<Ease>(ease))) return evaluate(static_cast<Ease>(ease), t);
    return ease_hermite(tables[ease], static_cast<float>(t));
}

[[nodiscard]] inline Sample point_inside(const EaseTable* tables, const TweenClock& c) noexcept {
    Sample p;
    p.loop = c.phase.loops;
    const double t = core::fraction_of(c.phase.fraction);
    const double u = c.loop == static_cast<std::uint8_t>(Loop::Yoyo) && (p.loop & 1) != 0 ? 1.0 - t : t;
    p.eased = eased(tables, c.ease, u);
    return p;
}
[[nodiscard]] inline Sample point_at(const EaseTable* tables, const TweenClock& c, core::LoopTime phase) noexcept {
    Sample p;
    p.loop = phase.loops < 0 ? 0 : phase.loops;
    const double t = phase.loops < 0 ? 0.0 : core::fraction_of(phase.fraction);
    const double u = c.loop == static_cast<std::uint8_t>(Loop::Yoyo) && (p.loop & 1) != 0 ? 1.0 - t : t;
    p.eased = eased(tables, c.ease, u);
    return p;
}
[[nodiscard]] inline Sample point_at(const TweenClock& c, core::LoopTime phase) noexcept { return point_at(ease_tables().data(), c, phase); }

// A forward local step that stays inside its loop, inline without touching TweenSpec; false leaves the clock for `advance`.
[[nodiscard]] inline bool inside_loop(TweenClock& c, std::uint32_t base_hz) noexcept {
    if (c.step_hz != base_hz || c.phase.loops < 0 || (c.flags & (kFlagInstant | kFlagReverse)) != 0 ||
        (c.channel_flags & (kChanHoldingLoop | kChanHoldingEnd | kChanWorld)) != 0)
        return false;
    const core::LoopTime next = core::advanced(c.phase, core::LoopStep{c.per_step.loops, c.per_step.fraction});
    if (next.loops != c.phase.loops || (c.loops > 0 && next.loops >= c.loops)) return false;
    c.phase = next;
    return true;
}

// One base step of a clock whose `step_hz` already matches the step's base rate (without loop/end delays).
[[nodiscard]] inline Advance advance(TweenClock& c) noexcept {
    Advance a;
    const core::LoopTime prev = c.phase;
    c.phase = core::advanced(prev, core::LoopStep{c.per_step.loops, c.per_step.fraction});
    const bool instant = (c.flags & kFlagInstant) != 0;
    if ((c.flags & kFlagReverse) == 0) {
        if (instant) { a.completed = c.phase.loops >= 1; return a; }
        a.started = prev.loops < 0 && c.phase.loops >= 0;
        if (c.loops > 0 && c.phase.loops >= c.loops) { a.completed = true; return a; }
        if (c.phase.loops < 0) return a;
        if (prev.loops >= 0 && c.phase.loops > prev.loops) {
            a.loop_done = true;
            a.loop = static_cast<std::int32_t>(c.phase.loops > 0x7fffffff ? 0x7fffffff : c.phase.loops);
        }
        a.write = true;
        return a;
    }
    const core::LoopTime zero{};
    if (core::earlier(c.phase, zero)) {
        a.rewound = true;
        if (core::earlier(prev, zero)) c.phase = prev;
        else { c.phase = zero; a.write = !instant; }
        return a;
    }
    if (c.phase.loops < prev.loops) { a.loop_done = true; a.loop = static_cast<std::int32_t>(c.phase.loops > 0x7fffffff ? 0x7fffffff : c.phase.loops); }
    a.write = !instant;
    return a;
}

// One base step for a clock that has or is holding in a loop_delay or end_delay.
[[nodiscard]] Advance advance_with_delays(TweenClock& c, const TweenSpec& sp, std::uint32_t base_hz) noexcept;

[[nodiscard]] inline float snap_value(float v, bool snap) noexcept { return snap ? std::round(v) : v; }
// The loop the end value stands for and whether the play ends on `to` (Yoyo: an odd count).
[[nodiscard]] std::int64_t end_loops(const TweenClock& c, core::LoopTime phase) noexcept;

[[nodiscard]] inline schema::Vec3 vec_at(const TweenClock& c, schema::Vec3 from, schema::Vec3 to, Sample p) noexcept {
    const float dx = to.x - from.x, dy = to.y - from.y, dz = to.z - from.z;
    schema::Vec3 v{from.x + dx * p.eased, from.y + dy * p.eased, from.z + dz * p.eased};
    if (c.loop == static_cast<std::uint8_t>(Loop::Incremental) && p.loop != 0) [[unlikely]] {
        const auto n = static_cast<float>(p.loop);
        v = {v.x + dx * n, v.y + dy * n, v.z + dz * n};
    }
    if ((c.flags & kFlagSnap) != 0) [[unlikely]] return {std::round(v.x), std::round(v.y), std::round(v.z)};
    return v;
}
[[nodiscard]] inline schema::Vec3 vec_at_raw(const TweenClock& c, schema::Vec3 from, schema::Vec3 to, Sample p) noexcept {
    const float dx = to.x - from.x, dy = to.y - from.y, dz = to.z - from.z;
    schema::Vec3 v{from.x + dx * p.eased, from.y + dy * p.eased, from.z + dz * p.eased};
    if (c.loop == static_cast<std::uint8_t>(Loop::Incremental) && p.loop != 0) {
        const auto n = static_cast<float>(p.loop);
        v = {v.x + dx * n, v.y + dy * n, v.z + dz * n};
    }
    return v;
}
[[nodiscard]] schema::Vec3 vec_end(const TweenClock& c, schema::Vec3 from, schema::Vec3 to, std::int64_t loops) noexcept;
[[nodiscard]] schema::Quat rotation_at(const TweenRotation& r, Sample p) noexcept;
[[nodiscard]] schema::Quat rotation_end(const TweenRotation& r, std::int64_t loops) noexcept;
[[nodiscard]] schema::Vec3 euler_at(const TweenClock& c, schema::Vec3 from, schema::Vec3 to, Sample p) noexcept;
[[nodiscard]] schema::Vec3 euler_end(const TweenClock& c, schema::Vec3 from, schema::Vec3 to, std::int64_t loops) noexcept;
// Euler degrees, Z then X then Y, through detmath.
[[nodiscard]] schema::Quat euler_quat(double x, double y, double z) noexcept;
[[nodiscard]] schema::Vec3 quat_euler(schema::Quat q) noexcept;
// The turn from `from` to `to` by the shortest path: axis and angle in radians.
void shortest_turn(schema::Quat from, schema::Quat to, schema::Vec3& axis, float& angle) noexcept;
[[nodiscard]] schema::Quat quat_mul(schema::Quat a, schema::Quat b) noexcept;
[[nodiscard]] schema::Quat quat_conj(schema::Quat q) noexcept;
[[nodiscard]] schema::Quat quat_normalize(schema::Quat q) noexcept;
[[nodiscard]] schema::Quat quat_axis_angle(schema::Vec3 axis, double radians) noexcept;

// Deterministic double-precision parent world transform composed along ecs::Parent (zero allocation up to depth 64).
struct ParentWorld {
    double m[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    schema::Quat rotation{0, 0, 0, 1};
    schema::Vec3 scale{1, 1, 1};
    bool has_parent = false;
};
[[nodiscard]] ParentWorld parent_world_of(const ecs::World& w, ecs::Entity e) noexcept;
[[nodiscard]] schema::Vec3 world_point(const ParentWorld& p, schema::Vec3 local) noexcept;
[[nodiscard]] schema::Vec3 local_point(const ParentWorld& p, schema::Vec3 world) noexcept;
[[nodiscard]] schema::Quat world_rotation(const ParentWorld& p, schema::Quat local) noexcept;
[[nodiscard]] schema::Quat local_rotation(const ParentWorld& p, schema::Quat world) noexcept;
[[nodiscard]] schema::Vec3 world_scale(const ParentWorld& p, schema::Vec3 local) noexcept;
[[nodiscard]] schema::Vec3 local_scale(const ParentWorld& p, schema::Vec3 world) noexcept;

// Masked local transform writers (fast path when axis_mask == kAxisXYZ).
inline void write_vec_masked(schema::Vec3& dst, schema::Vec3 v, std::uint8_t mask) noexcept {
    if (mask == kAxisXYZ) [[likely]] { dst = v; return; }
    if ((mask & kAxisX) != 0) dst.x = v.x;
    if ((mask & kAxisY) != 0) dst.y = v.y;
    if ((mask & kAxisZ) != 0) dst.z = v.z;
}
// The Euler degrees of `current_rot` nearest `ref_deg` on the masked axes, those axes from `deg`.
[[nodiscard]] schema::Vec3 merge_masked_euler(schema::Quat current_rot, schema::Vec3 ref_deg, schema::Vec3 deg, std::uint8_t mask) noexcept;
void write_rot_local(scene::Transform& tr, const TweenClock& c, schema::Quat from, schema::Quat to, schema::Vec3 axis, float angle, Sample p) noexcept;
void write_rot_local_end(scene::Transform& tr, const TweenClock& c, schema::Quat from, schema::Quat to, schema::Vec3 axis, float angle, std::int64_t loops) noexcept;
void write_pos_world(const ParentWorld& pw, scene::Transform& tr, const TweenClock& c, schema::Vec3 v) noexcept;
void write_scale_world(const ParentWorld& pw, scene::Transform& tr, const TweenClock& c, schema::Vec3 v) noexcept;
void write_rot_world(const ParentWorld& pw, scene::Transform& tr, const TweenClock& c, schema::Quat from, schema::Quat to, schema::Vec3 axis, float angle, Sample p) noexcept;
void write_rot_world_end(const ParentWorld& pw, scene::Transform& tr, const TweenClock& c, schema::Quat from, schema::Quat to, schema::Vec3 axis, float angle, std::int64_t loops) noexcept;

// The float kinds (F32, vectors, Color) at a point: the inline path of `field_write_at`; false for every other kind.
[[nodiscard]] inline bool field_write_floats(void* component, const TweenFieldTrack& t, Sample p) noexcept {
    switch (static_cast<schema::Kind>(t.kind)) {
        case schema::Kind::F32: case schema::Kind::Vec2: case schema::Kind::Vec3: case schema::Kind::Vec4: case schema::Kind::Color: break;
        default: return false;
    }
    auto* base = static_cast<std::uint8_t*>(component) + t.offset;
    const bool snap = (t.clock.flags & kFlagSnap) != 0;
    const bool incremental = t.clock.loop == static_cast<std::uint8_t>(Loop::Incremental) && p.loop != 0;
    for (std::uint8_t i = 0; i < t.components; ++i) {
        const auto f = static_cast<float>(t.from[i]), d = static_cast<float>(t.to[i]) - f;
        float v = f + d * p.eased;
        if (incremental) v = v + d * static_cast<float>(p.loop);
        v = snap_value(v, snap);
        std::memcpy(base + 4u * i, &v, sizeof v);
    }
    return true;
}

// Field values: read the current one, write the one at a point or the end.
void field_read(const void* component, std::uint32_t offset, schema::Kind kind, std::uint8_t components, double out[4]) noexcept;
void field_write_at(void* component, const TweenFieldTrack& t, Sample p) noexcept;
void field_write_end(void* component, const TweenFieldTrack& t, std::int64_t loops) noexcept;
[[nodiscard]] schema::Quat slerp_quat(schema::Quat a, schema::Quat b, float e) noexcept;
[[nodiscard]] inline bool field_kind_tweenable(schema::Kind kind) noexcept {
    switch (kind) {
        case schema::Kind::Bool: case schema::Kind::I8: case schema::Kind::I16: case schema::Kind::I32:
        case schema::Kind::U8: case schema::Kind::U16: case schema::Kind::U32: case schema::Kind::F32: case schema::Kind::F64:
        case schema::Kind::Vec2: case schema::Kind::Vec3: case schema::Kind::Vec4: case schema::Kind::Quat: case schema::Kind::Color: return true;
        default: return false;
    }
}

[[nodiscard]] inline std::uint8_t field_components(schema::Kind kind) noexcept {
    switch (kind) {
        case schema::Kind::Vec2: return 2;
        case schema::Kind::Vec3: return 3;
        case schema::Kind::Vec4: case schema::Kind::Quat: case schema::Kind::Color: return 4;
        default: return 1;
    }
}

// Bytes a track of the kind writes.
[[nodiscard]] inline std::uint32_t field_width(schema::Kind kind) noexcept {
    switch (kind) {
        case schema::Kind::Bool: case schema::Kind::I8: case schema::Kind::U8: return 1;
        case schema::Kind::I16: case schema::Kind::U16: return 2;
        case schema::Kind::F64: return 8;
        default: return 4u * field_components(kind);
    }
}

struct NativeQueue;

// The per-Simulation state of the systems: the queries, the base rate, the Fields write set and the counters.
struct State {
    State(ecs::World& w, std::uint32_t base_rate);
    ~State();
    State(const State&) = delete;
    State& operator=(const State&) = delete;
    ecs::World& world;
    std::uint64_t world_id = 0;
    std::uint32_t base_hz = 30;
    ecs::Query transform_query, fields_query, world_driver_query, world_tracks_query, delays_query, events_query, settings_query, request_query, all_tracks_query;
    Stage* stage = nullptr;
    JageTweenQueue* managed_queue = nullptr;
    JageTweenStageQueue* stage_queue = nullptr;
    NativeQueue* native_queue = nullptr;
    bool has_pending_events = false;
    std::vector<ecs::TypeId> writable;  // sorted
    std::vector<TweenRequest> requests;      // the hook's gathered requests, kept for their capacity
    std::vector<TweenRequest> queue, draining;  // the start queue and the batch being applied
    bool draining_queue = false;                // guards drain_queue against re-entry
    std::vector<ecs::Entity> request_rows;
    std::vector<EventEntry> main_events;     // main-thread watched events (kills, replaces, immediate completes)
    struct WorldItem {
        std::uint32_t depth = 0;
        std::uint64_t entity_id = 0;
        std::uint32_t chunk = 0;
        std::uint32_t row = 0;
    };
    std::vector<WorldItem> world_order;      // kept for capacity: depth-ordered world-space entities
    const EaseTable* tables;
    // one slot per worker so the kernels' counting shares no cache line
#if defined(_MSC_VER) && !defined(__clang__)
#pragma warning(push)
#pragma warning(disable : 4324)  // the per-worker slots are padded to a cache line on purpose
#endif
    struct alignas(64) CounterSlot {
        std::atomic<std::int64_t> rows[2][4] = {}, completions[2] = {}, removals[2] = {};
    };
    struct alignas(64) EventSlot {
        std::vector<EventEntry> events;
    };
#if defined(_MSC_VER) && !defined(__clang__)
#pragma warning(pop)
#endif
    static constexpr std::uint32_t kCounterSlots = 65;
    static constexpr std::uint32_t kEventSlots = jobs::kMaxWorkers + 1;
    std::array<CounterSlot, kCounterSlots> counters{};
    std::unique_ptr<EventSlot[]> event_slots;  // 0..kMaxWorkers-1 per pool worker, kMaxWorkers for foreign threads
    std::mutex foreign_events_mutex;
    std::atomic<std::uint32_t> slots_used{1};  // counters below it have been counted into
    std::atomic<std::uint32_t> event_slots_used{0};
    std::atomic<bool> foreign_events_dirty{false};
    std::atomic<std::uint64_t> emit_claimed{0}, emit_done{0};
    const sim::Simulation* sim = nullptr;
    std::atomic<std::uint32_t> counted_tick[2] = {};
    std::atomic<std::int64_t> starts{0};  // main thread, since the last emission
    [[nodiscard]] bool suppressing_list_events() const noexcept { return sim != nullptr && sim->predicting(); }
    [[nodiscard]] CounterSlot& slot() noexcept;
    void push_worker_event(const EventEntry& rec);
};
// The state of the Simulation attached to the world, null without one.
[[nodiscard]] State* state_of(const ecs::World& w) noexcept;
// The world's settings, null when it has none.
[[nodiscard]] TweenSettings* settings_of(ecs::World& w) noexcept;
[[nodiscard]] const TweenSettings* settings_of(const ecs::World& w) noexcept;
[[nodiscard]] std::int64_t group_scale_of(const TweenSettings* s, std::uint16_t group) noexcept;
[[nodiscard]] std::int64_t world_scale_of(const TweenSettings* s) noexcept;
// Every type a Fields track may write: registered components with a tweenable field, the tween's own types left out.
[[nodiscard]] std::vector<ecs::TypeId> writable_types();
// Appends an event record of `tick` to the entity's TweenEvents (cleared first when it holds an older tick).
void append_event(TweenEvents& ev, std::uint32_t tick, std::uint32_t serial, Lane lane, std::uint8_t slot, TweenEventKind kind, std::int32_t loop) noexcept;
// Appends a watched event from the main thread to the world's ordered event list.
void push_world_event(ecs::World& w, std::uint32_t step, ecs::Entity e, std::uint32_t serial, Lane lane, std::uint8_t slot, TweenEventKind kind, std::int32_t loop);
// A Transform written between steps: a root starts where its WorldPosition is and takes that place along (manual 18, "Placing an entity by code").
class Carry {
public:
    Carry(ecs::World& w, ecs::Entity e, bool on = true) : world_(w), entity_(e), on_(on) { if (on_) scene::lead_transform(world_, entity_); }
    ~Carry() { if (on_) (void)scene::follow_transform(world_, entity_); }
    Carry(const Carry&) = delete;
    Carry& operator=(const Carry&) = delete;
private:
    ecs::World& world_;
    ecs::Entity entity_;
    bool on_;
};
// Syncs step counters and resimulation suppression for the current tick.
void sync_step_state(State& st, const ecs::World& w);

// Starts with a serial chosen by the caller (0: derived from the track's last serial, as a main-thread start).
[[nodiscard]] Handle start_vec(ecs::World& w, ecs::Entity e, schema::Vec3 to, const Spec& spec, Lane lane, std::uint32_t serial);
[[nodiscard]] Handle start_rotate(ecs::World& w, ecs::Entity e, schema::Quat to, const Spec& spec, std::uint32_t serial);
[[nodiscard]] Handle start_euler(ecs::World& w, ecs::Entity e, schema::Vec3 degrees, const Spec& spec, std::uint32_t serial);
[[nodiscard]] Handle start_field(ecs::World& w, ecs::Entity e, const FieldBinding& binding, Value to, const Spec& spec, std::uint32_t serial);
[[nodiscard]] Handle start_delay(ecs::World& w, const Spec& spec, std::uint32_t serial);
// Managed ABI bridge hooks (implemented in abi_tween.cpp).
void bind_queue_to_state(State& st);
void unbind_queue_from_state(State& st);
void release_managed_queue(ecs::World& w);
void notify_managed_control(ecs::World& w, std::uint64_t owner, std::uint32_t serial, Lane lane, std::uint8_t slot, std::uint8_t event_kind);
void record_managed_end(ecs::World& w, std::uint64_t owner, std::uint32_t serial, Lane lane, std::uint8_t end_state);
[[nodiscard]] std::uint32_t drain_managed_queue(ecs::World& w);
void dispatch_managed_events(ecs::World& w, State& st);
// The spec a request carries.
[[nodiscard]] Spec request_spec(const TweenRequest& r) noexcept;
// Applies one request as the main-thread call it stands for.
void apply_request(ecs::World& w, const TweenRequest& r);
// The playback hook: every request entity of the world in row order, destroyed, then applied.
void apply_requests(ecs::World& w);

// The chunk functions of the five chunk systems (system.cpp); `user` is the State.
void transform_kernel(ecs::World& w, ecs::ChunkView& v, void* user);
void fields_kernel(ecs::World& w, ecs::ChunkView& v, void* user);
void world_kernel(ecs::World& w, ecs::ChunkView& v, void* user);
void delays_kernel(ecs::World& w, ecs::ChunkView& v, void* user);
void events_kernel(ecs::World& w, ecs::ChunkView& v, void* user);
// The four systems as one ecs phase over a state's queries, for the bench: the declarations' writes and reads plus the Fields write set.
[[nodiscard]] std::vector<ecs::SystemDesc> phase_systems(State& st);
// The tween systems added to a Simulation (what every Simulation gets at construction); the state owns their queries.
[[nodiscard]] std::shared_ptr<State> attach_systems(sim::Simulation& simulation, std::string* error);
// Per-batch cache for drain_managed_queue so starts skip repeated state_of mutex locks and settings lookups.
struct BatchStartContext {
    std::uint64_t world_id = 0;
    State* state = nullptr;
    const TweenSettings* settings = nullptr;
    std::uint32_t starts = 0;
    bool settings_valid = false;
};
BatchStartContext* set_batch_start_context(BatchStartContext* ctx) noexcept;
[[nodiscard]] std::int64_t scaled_frame_ns(const State& st, std::int64_t real_ns) noexcept;
[[nodiscard]] std::uint32_t drain_managed_stage_queue(ecs::World& w);
[[nodiscard]] std::uint32_t step_managed_stage_point(ecs::World& w, Point point, std::int64_t scaled_ns, std::int64_t unscaled_ns);
[[nodiscard]] std::uint32_t step_managed_stage_frame(ecs::World& w, std::uint64_t cycle, std::int64_t real_ns);
void destroy_stage(ecs::World& w);

}  // namespace jage::tween::detail

JAGE_FP_STRICT_END
