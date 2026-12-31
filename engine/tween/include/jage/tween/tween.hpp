#pragma once
#include <cstdint>
#include <string_view>
#include <vector>

#include "jage/ecs/ecs.hpp"
#include "jage/schema/schema.hpp"
#include "jage/tween/components.hpp"
#include "jage/tween/ease.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// The tween package's C++ API (manual chapter 43): starts, control, settings and events of the simulation tier.
// Main thread, between steps or inside a main-thread system; errors are an invalid handle or false plus one diagnostic.
namespace jage::tween {

// Up to four numbers: a float, double, integer or bool field uses x; vectors, colours and quaternions use x to w in order.
struct Value {
    double v[4] = {};
};
[[nodiscard]] inline Value value(double x, double y = 0, double z = 0, double w = 0) noexcept { return Value{{x, y, z, w}}; }

// How a tween runs. Every number must be finite; durations, delays and speeds at least 0.
struct Spec {
    double duration = 1;                // seconds per loop; with `by_speed` the speed in units (degrees for rotations) per second
    double delay = 0;                   // seconds before the first loop
    double loop_delay = 0;              // seconds held at a loop's end before the next loop begins
    double end_delay = 0;               // seconds held at the final end value before Completed fires
    Ease ease = Ease::OutQuad;
    Loop loop = Loop::Restart;
    std::int32_t loops = 1;             // at least 1, or -1 for endless
    std::uint8_t axis_mask = kAxisXYZ;  // subset of kAxisX | kAxisY | kAxisZ for transform lanes
    Space space = Space::Local;         // Local or World for transform lanes
    bool relative = false;              // the target is an offset from the value at the start
    bool from = false;                  // the target is where the tween starts; it ends at the value at the start
    bool from_to = false;               // start from `from_value` instead of reading the current value
    bool by_speed = false;              // `duration` is a speed: the duration is the span divided by it
    bool snap = false;                  // written values rounded to whole numbers
    bool watched = false;               // record events into the world's ordered event list (read via take_events)
    bool record_events = false;         // opt in to TweenEvents on the entity (for EventReader and replication)
    double time_scale = 1;              // the tween's own time scale; its group's time scale multiplies it
    std::uint32_t tag = 0;
    std::uint16_t group = 0;
    Value from_value{};                 // explicit start value when `from_to` is true
};

// Names one track: the entity, the serial of its start, the lane, and the world that issued it. 16 bytes.
struct Handle {
    std::uint64_t owner = 0;       // ecs::Entity::id()
    std::uint32_t serial = 0;      // unique among the entity's tracks of the lane
    Lane lane = Lane::Position;
    std::uint8_t world_epoch = 0;  // with world_slot: the issuing world (world_slot_of)
    std::uint16_t world_slot = 0;
    [[nodiscard]] constexpr bool valid() const noexcept { return serial != 0; }
    friend bool operator==(const Handle&, const Handle&) = default;
};
static_assert(sizeof(Handle) == 16);

// The world's slot and epoch as a handle carries them: distinct unless their world ids differ by a multiple of
// 16,776,960 (65,535 slots times 256 epochs).
struct WorldSlot {
    std::uint16_t slot = 0;
    std::uint8_t epoch = 0;
};
[[nodiscard]] WorldSlot world_slot_of(const ecs::World& world) noexcept;

// A component field a Fields track writes, from `bind_field`.
struct FieldBinding {
    ecs::TypeId type = 0;
    std::uint32_t offset = 0;
    schema::Kind kind = schema::Kind::F32;
    std::uint8_t components = 1;
};

enum class Control : std::uint8_t { Pause, Resume, Rewind, Restart, Complete, Kill, Seek, TimeScale };
[[nodiscard]] std::string_view control_name(Control c) noexcept;

struct Filter {
    enum class By : std::uint8_t { Entity, Tag, Group, All };
    By by = By::All;
    std::uint64_t value = 0;  // the entity id, tag or group
};

// Starts. Overlapping axes on the same lane (or same field) end the prior track as Killed; disjoint transform axes compose.
[[nodiscard]] Handle move(ecs::World& world, ecs::Entity e, schema::Vec3 to, const Spec& spec);
[[nodiscard]] Handle scale(ecs::World& world, ecs::Entity e, schema::Vec3 to, const Spec& spec);
// The shortest path at constant angular speed; relative: `to` turns the start rotation in its local frame.
[[nodiscard]] Handle rotate(ecs::World& world, ecs::Entity e, schema::Quat to, const Spec& spec);
// Euler degrees in the engine's order (Z, then X, then Y), any number of turns.
[[nodiscard]] Handle rotate_euler(ecs::World& world, ecs::Entity e, schema::Vec3 degrees, const Spec& spec);
[[nodiscard]] Handle field(ecs::World& world, ecs::Entity e, const FieldBinding& binding, Value to, const Spec& spec);
// Standalone delayed call stored in world state (TweenDelays on the settings entity; hashed, snapshotted and rolled back).
[[nodiscard]] Handle delay(ecs::World& world, double seconds, const Spec& spec);

// Single-axis and explicit-start (FromTo) shorthands.
[[nodiscard]] inline Handle move_x(ecs::World& world, ecs::Entity e, float x, Spec spec) { spec.axis_mask = kAxisX; return move(world, e, {x, 0, 0}, spec); }
[[nodiscard]] inline Handle move_y(ecs::World& world, ecs::Entity e, float y, Spec spec) { spec.axis_mask = kAxisY; return move(world, e, {0, y, 0}, spec); }
[[nodiscard]] inline Handle move_z(ecs::World& world, ecs::Entity e, float z, Spec spec) { spec.axis_mask = kAxisZ; return move(world, e, {0, 0, z}, spec); }
[[nodiscard]] inline Handle scale_x(ecs::World& world, ecs::Entity e, float x, Spec spec) { spec.axis_mask = kAxisX; return scale(world, e, {x, 0, 0}, spec); }
[[nodiscard]] inline Handle scale_y(ecs::World& world, ecs::Entity e, float y, Spec spec) { spec.axis_mask = kAxisY; return scale(world, e, {0, y, 0}, spec); }
[[nodiscard]] inline Handle scale_z(ecs::World& world, ecs::Entity e, float z, Spec spec) { spec.axis_mask = kAxisZ; return scale(world, e, {0, 0, z}, spec); }
[[nodiscard]] inline Handle move_from_to(ecs::World& world, ecs::Entity e, schema::Vec3 from, schema::Vec3 to, Spec spec) {
    spec.from_to = true;
    spec.from_value = value(static_cast<double>(from.x), static_cast<double>(from.y), static_cast<double>(from.z));
    return move(world, e, to, spec);
}
[[nodiscard]] inline Handle scale_from_to(ecs::World& world, ecs::Entity e, schema::Vec3 from, schema::Vec3 to, Spec spec) {
    spec.from_to = true;
    spec.from_value = value(static_cast<double>(from.x), static_cast<double>(from.y), static_cast<double>(from.z));
    return scale(world, e, to, spec);
}
[[nodiscard]] inline Handle rotate_from_to(ecs::World& world, ecs::Entity e, schema::Quat from, schema::Quat to, Spec spec) {
    spec.from_to = true;
    spec.from_value = value(static_cast<double>(from.x), static_cast<double>(from.y), static_cast<double>(from.z), static_cast<double>(from.w));
    return rotate(world, e, to, spec);
}
[[nodiscard]] inline Handle rotate_euler_from_to(ecs::World& world, ecs::Entity e, schema::Vec3 from_degrees, schema::Vec3 to_degrees, Spec spec) {
    spec.from_to = true;
    spec.from_value = value(static_cast<double>(from_degrees.x), static_cast<double>(from_degrees.y), static_cast<double>(from_degrees.z));
    return rotate_euler(world, e, to_degrees, spec);
}
[[nodiscard]] inline Handle field_from_to(ecs::World& world, ecs::Entity e, const FieldBinding& binding, Value from, Value to, Spec spec) {
    spec.from_to = true;
    spec.from_value = from;
    return field(world, e, binding, to, spec);
}

// "Component.field" or "Component.field.x" (nested structs by dot; x y z w or r g b a pick one float). False with the reason.
[[nodiscard]] bool bind_field(std::string_view path, FieldBinding& out, std::string& error);
template <typename T, typename M> [[nodiscard]] FieldBinding bind(M T::*member) {
    const T instance{};
    FieldBinding b;
    b.type = ecs::type_id<T>();
    b.offset = static_cast<std::uint32_t>(reinterpret_cast<const char*>(&(instance.*member)) - reinterpret_cast<const char*>(&instance));
    b.kind = schema::kind_of<M>();
    b.components = b.kind == schema::Kind::Vec2 ? 2 : b.kind == schema::Kind::Vec3 ? 3 : (b.kind == schema::Kind::Vec4 || b.kind == schema::Kind::Quat || b.kind == schema::Kind::Color) ? 4 : 1;
    return b;
}

// From a chunk job: recorded into its command buffer, applied after the playback in key order (manual 43).
[[nodiscard]] Handle move(ecs::CommandBuffer& cmd, const ecs::World& world, ecs::Entity e, schema::Vec3 to, const Spec& spec);
[[nodiscard]] Handle scale(ecs::CommandBuffer& cmd, const ecs::World& world, ecs::Entity e, schema::Vec3 to, const Spec& spec);
[[nodiscard]] Handle rotate(ecs::CommandBuffer& cmd, const ecs::World& world, ecs::Entity e, schema::Quat to, const Spec& spec);
[[nodiscard]] Handle rotate_euler(ecs::CommandBuffer& cmd, const ecs::World& world, ecs::Entity e, schema::Vec3 degrees, const Spec& spec);
[[nodiscard]] Handle field(ecs::CommandBuffer& cmd, const ecs::World& world, ecs::Entity e, const FieldBinding& binding, Value to, const Spec& spec);
[[nodiscard]] inline Handle move_x(ecs::CommandBuffer& cmd, const ecs::World& world, ecs::Entity e, float x, Spec spec) { spec.axis_mask = kAxisX; return move(cmd, world, e, {x, 0, 0}, spec); }
[[nodiscard]] inline Handle move_y(ecs::CommandBuffer& cmd, const ecs::World& world, ecs::Entity e, float y, Spec spec) { spec.axis_mask = kAxisY; return move(cmd, world, e, {0, y, 0}, spec); }
[[nodiscard]] inline Handle move_z(ecs::CommandBuffer& cmd, const ecs::World& world, ecs::Entity e, float z, Spec spec) { spec.axis_mask = kAxisZ; return move(cmd, world, e, {0, 0, z}, spec); }
void control(ecs::CommandBuffer& cmd, Handle h, Control c, double argument = 0);
void control_all(ecs::CommandBuffer& cmd, Filter filter, Control c, double argument = 0);
void watch(ecs::CommandBuffer& cmd, Handle h);
void retarget(ecs::CommandBuffer& cmd, Handle h, schema::Vec3 new_to, bool restart_clock = false);
void retarget(ecs::CommandBuffer& cmd, Handle h, schema::Quat new_to, bool restart_clock = false);
void retarget(ecs::CommandBuffer& cmd, Handle h, Value new_to, bool restart_clock = false);

// A start as one record: the form of the start queue (manual 43, "The start queue").
enum class StartOp : std::uint8_t { Move = 0, Scale = 1, Rotate = 2, RotateEuler = 3, Field = 4 };
struct StartRecord {
    ecs::Entity entity;
    StartOp op = StartOp::Move;
    Value to;                // Move, Scale, RotateEuler: x y z; Rotate: the quaternion x y z w; Field: as `field`
    FieldBinding binding;    // Field only
    Spec spec;
};
// Queues a start: its handle is valid at once, the start applies at the world's next drain, in queue order. The drains: the
// world's playback (so before the next step's kernels), and every control, query and settings call of this header.
[[nodiscard]] Handle enqueue(ecs::World& world, const StartRecord& start);
// Applies the queued starts now.
void drain(ecs::World& world);

// Control by handle: false when the handle names no running or paused track (killed, ended or replaced); a handle of
// another world is refused with one Error.
bool control(ecs::World& world, Handle h, Control c, double argument = 0);
// Retargets a running or paused track to a new end value, continuous in value within 1e-6 at the call; restarts the clock if asked.
bool retarget(ecs::World& world, Handle h, schema::Vec3 new_to, bool restart_clock = false);
bool retarget(ecs::World& world, Handle h, schema::Quat new_to, bool restart_clock = false);
bool retarget(ecs::World& world, Handle h, Value new_to, bool restart_clock = false);
// Attaches a watch to a running or paused track so its subsequent events enter the world's ordered event list.
bool watch(ecs::World& world, Handle h);
// Opts a running or paused track into TweenEvents on its entity (adds TweenEvents if absent).
bool record_events(ecs::World& world, Handle h);
// Every running or paused track the filter holds, in query chunk order; returns their count.
std::uint32_t control_all(ecs::World& world, Filter filter, Control c, double argument = 0);
[[nodiscard]] bool alive(const ecs::World& world, Handle h) noexcept;
// Phase of the track in loops (whole loops plus the fraction, below zero in the delay); false for a dead handle.
[[nodiscard]] bool phase(const ecs::World& world, Handle h, core::LoopTime& out) noexcept;

// The world-wide time scale (0 freezes all tracks and delays); stored in TweenSettings (hashed and snapshotted).
bool set_world_time_scale(ecs::World& world, double time_scale);
[[nodiscard]] double world_time_scale(const ecs::World& world) noexcept;
// The time scale of a group (0 freezes it); applies at once to its running tracks and to later starts.
bool set_group_time_scale(ecs::World& world, std::uint16_t group, double time_scale);
[[nodiscard]] double group_time_scale(const ecs::World& world, std::uint16_t group) noexcept;
// Base steps an ended track stays on its entity before it is removed (default 64): a restart inside it costs no move.
bool set_keep_steps(ecs::World& world, std::uint32_t steps);
[[nodiscard]] std::uint32_t keep_steps(const ecs::World& world) noexcept;

// One entry of the per-world ordered event list, sorted by (step, entity, lane, slot, kind).
struct EventEntry {
    std::uint32_t step = 0;
    ecs::Entity entity;
    Handle handle;
    Lane lane = Lane::Position;
    std::uint8_t slot = 0;
    TweenEventKind kind = TweenEventKind::Completed;
    std::int32_t loop = 0;
};
// Reads the world's ordered event list into `out` (retaining `out`'s capacity) and clears the list.
void take_events(ecs::World& world, std::vector<EventEntry>& out);

// The records of this step, in query order (main thread, after the Predicted group), for tracks that opted in to TweenEvents.
struct Event {
    ecs::Entity entity;
    Handle handle;
    TweenEventKind kind = TweenEventKind::Completed;
    std::uint8_t slot = 0;  // the field or channel slot
    std::int32_t loop = 0;
};
// Held by the caller so reading allocates nothing after warm-up.
class EventReader {
public:
    explicit EventReader(ecs::World& world);
    // calls fn(const Event&) per record; fn may start and control tweens
    template <typename Fn> void each(Fn&& fn);
private:
    ecs::World& world_;
    ecs::Query query_;
    std::vector<Event> gathered_;
};

// The component types a Fields track may write in this world: fixed when the systems attach to a Simulation.
[[nodiscard]] bool field_type_writable(const ecs::World& world, ecs::TypeId type) noexcept;

}  // namespace jage::tween

template <typename Fn> void jage::tween::EventReader::each(Fn&& fn) {
    const std::uint32_t tick = world_.tick();
    const WorldSlot slot = world_slot_of(world_);
    gathered_.clear();
    for (ecs::ChunkView& v : query_.chunks()) {
        const auto ev = v.get_read<TweenEvents>();
        const auto ents = v.entities();
        for (std::uint32_t r = 0; r < v.count; ++r) {
            if (!v.enabled(r)) continue;
            for (const TweenEventRecord& rec : ev[r].events) {
                if (rec.tick != tick) continue;
                Event out;
                out.entity = ents[r];
                out.handle = Handle{ents[r].id(), rec.serial, static_cast<Lane>(rec.lane), slot.epoch, slot.slot};
                out.kind = static_cast<TweenEventKind>(rec.kind);
                out.slot = rec.slot;
                out.loop = rec.loop;
                gathered_.push_back(out);
            }
        }
    }
    for (const Event& e : gathered_) fn(e);
}

JAGE_FP_STRICT_END
