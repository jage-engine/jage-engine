// The tween functions of the script ABI (manual chapters 22 and 43): shared start queue, control, queries and batched event dispatch.
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "internal.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/scripting/abi.h"
#include "jage/scripting/managed_call.hpp"
#include "jage/scripting/scripting.hpp"

namespace jage::tween {
namespace detail {

constexpr std::uint32_t kInitialQueueCapacity = 2048;
constexpr std::uint32_t kMinQueueCapacity = 16;
constexpr std::uint32_t kInitialStageNameCapacity = 65536;
constexpr std::uint8_t kOpDelay = 7;
constexpr std::uint8_t kOpCancelled = 255;
constexpr std::uint8_t kEventCompleted = 2;
constexpr std::uint8_t kEventKilled = 3;
constexpr std::uint8_t kEventDestroyed = 5;
constexpr std::uint32_t kRecentEndCapacity = 256;

struct RecentEnd {
    std::uint64_t owner = 0;
    std::uint32_t serial = 0;
    std::uint8_t lane = 0;
    std::uint8_t state = 0;
};

struct NativeQueue {
    std::uint64_t world_id = 0;
    bool bound_to_state = false;
    bool dispatching = false;
    JageTweenQueue header{};
    std::vector<JageTweenRecord> storage;
    std::vector<JageTweenRecord> scratch;
    std::vector<EventEntry> taken_events;
    std::vector<JageTweenEvent> events;
    std::vector<JageTweenEvent> dispatch_buf;
    std::vector<JageTweenEvent> pending_synthetic_events;
    std::vector<std::uint64_t> destroyed_entities;
    std::array<RecentEnd, kRecentEndCapacity> recent_ends{};
    std::uint32_t recent_end_head = 0;

    explicit NativeQueue(const ecs::World& w) : world_id(w.id()), storage(kInitialQueueCapacity), scratch(kInitialQueueCapacity) {
        const WorldSlot ws = world_slot_of(w);
        header.records = storage.data();
        header.count = 0;
        header.capacity = kInitialQueueCapacity;
        header.next_serial = 0x80000000u;
        header.generation = 1;
        header.first_serial = 0;
        header.watched = 0;
        header.update_watched = 0;
        header.active_delays = 0;
        header.world_slot = ws.slot;
        header.world_epoch = ws.epoch;
        header.pad = 0;
        header.reserved = 0;
    }
};

struct NativeStageQueue {
    std::uint64_t world_id = 0;
    bool dispatching = false;
    JageTweenStageQueue header{};
    std::vector<JageTweenStageRecord> storage;
    std::vector<JageTweenStageRecord> scratch;
    std::vector<std::uint8_t> names;
    std::vector<std::uint8_t> names_scratch;
    std::vector<StageEvent> taken_events;
    std::vector<ManagedValue> taken_managed;
    std::vector<JageTweenEvent> events;
    std::vector<JageTweenManagedValue> managed_values;

    explicit NativeStageQueue(const ecs::World& w)
        : world_id(w.id()), storage(kInitialQueueCapacity), names(kInitialStageNameCapacity) {
        const WorldSlot ws = world_slot_of(w);
        header.records = storage.data();
        header.names = names.data();
        header.count = 0;
        header.capacity = kInitialQueueCapacity;
        header.name_bytes = 0;
        header.name_capacity = kInitialStageNameCapacity;
        header.next_serial = 0xC0000000u;
        header.generation = 1;
        header.first_serial = 0;
        header.watched = 0;
        header.active_count = 0;
        header.world_slot = ws.slot;
        header.world_epoch = ws.epoch;
        header.pad = 0;
        header.frame_writes = 0;
    }
};

}  // namespace detail

namespace {

using detail::NativeQueue;
using detail::NativeStageQueue;
using detail::RecentEnd;

std::mutex& queue_mutex() {
    static auto* m = new std::mutex();
    return *m;
}

std::vector<std::unique_ptr<NativeQueue>>& queues() {
    static auto* q = new std::vector<std::unique_ptr<NativeQueue>>();
    return *q;
}

std::atomic<std::uint32_t> g_loose_queues{0};

std::vector<std::unique_ptr<NativeStageQueue>>& stage_queues() {
    static auto* q = new std::vector<std::unique_ptr<NativeStageQueue>>();
    return *q;
}
std::atomic<JageTweenDispatchFn> g_dispatch{nullptr};
std::atomic<JageTweenDispatchFn> g_stage_events_dispatch{nullptr};
std::atomic<JageTweenManagedFn> g_stage_managed_dispatch{nullptr};

NativeStageQueue* find_stage_queue_locked(std::uint64_t id) noexcept {
    for (const auto& q : stage_queues()) if (q->world_id == id) return q.get();
    return nullptr;
}

NativeStageQueue* find_stage_queue(std::uint64_t id) {
    std::lock_guard<std::mutex> lock(queue_mutex());
    return find_stage_queue_locked(id);
}

NativeStageQueue* ensure_stage_queue(ecs::World& w) {
    const std::uint64_t id = w.id();
    NativeStageQueue* out = nullptr;
    {
        std::lock_guard<std::mutex> lock(queue_mutex());
        out = find_stage_queue_locked(id);
        if (out == nullptr) {
            stage_queues().push_back(std::make_unique<NativeStageQueue>(w));
            out = stage_queues().back().get();
        }
    }
    Stage& stage = Stage::of(w);
    out->header.active_count = stage.active_count();
    out->header.frame_writes = stage.frame_writes();
    if (detail::State* st = detail::state_of(w)) {
        st->stage = &stage;
        st->stage_queue = &out->header;
    }
    return out;
}

NativeQueue* find_queue_locked(std::uint64_t id) noexcept {
    for (const auto& q : queues()) if (q->world_id == id) return q.get();
    return nullptr;
}

NativeQueue* find_queue(std::uint64_t id) {
    std::lock_guard<std::mutex> lock(queue_mutex());
    return find_queue_locked(id);
}

// Fast lookup: uses the State pointer with zero locks when a Simulation is attached, and skips the lock when no loose queues exist.
NativeQueue* queue_of(const ecs::World& w) {
    if (const detail::State* st = detail::state_of(w)) return st->native_queue;
    if (g_loose_queues.load(std::memory_order_relaxed) == 0) return nullptr;
    return find_queue(w.id());
}

NativeQueue* ensure_queue(ecs::World& w) {
    if (detail::State* st = detail::state_of(w); st != nullptr && st->native_queue != nullptr) return st->native_queue;
    const std::uint64_t id = w.id();
    detail::State* st = detail::state_of(w);
    NativeQueue* out = nullptr;
    {
        std::lock_guard<std::mutex> lock(queue_mutex());
        out = find_queue_locked(id);
        if (out == nullptr) {
            queues().push_back(std::make_unique<NativeQueue>(w));
            out = queues().back().get();
            if (st != nullptr) {
                out->bound_to_state = true;
            } else {
                out->bound_to_state = false;
                g_loose_queues.fetch_add(1, std::memory_order_relaxed);
            }
        } else if (st != nullptr && !out->bound_to_state) {
            out->bound_to_state = true;
            g_loose_queues.fetch_sub(1, std::memory_order_relaxed);
        }
    }
    if (st != nullptr) {
        st->native_queue = out;
        st->managed_queue = &out->header;
        st->has_pending_events = !out->pending_synthetic_events.empty() || !out->destroyed_entities.empty();
    }
    return out;
}

void record_end(NativeQueue& nq, std::uint64_t owner, std::uint32_t serial, std::uint8_t lane, std::uint8_t state) noexcept {
    const std::uint32_t idx = nq.recent_end_head % detail::kRecentEndCapacity;
    nq.recent_ends[idx] = RecentEnd{owner, serial, lane, state};
    ++nq.recent_end_head;
}

std::int32_t lookup_recent_end(const NativeQueue& nq, std::uint64_t owner, std::uint32_t serial, std::uint8_t lane) noexcept {
    const std::uint32_t n = std::min<std::uint32_t>(nq.recent_end_head, detail::kRecentEndCapacity);
    for (std::uint32_t i = 0; i < n; ++i) {
        const std::uint32_t idx = (nq.recent_end_head - 1u - i) % detail::kRecentEndCapacity;
        const RecentEnd& e = nq.recent_ends[idx];
        if (e.serial == serial && e.owner == owner && e.lane == lane) return static_cast<std::int32_t>(e.state);
    }
    return 0;
}

void mark_pending(ecs::World& w) noexcept {
    if (detail::State* st = detail::state_of(w)) st->has_pending_events = true;
}

void push_synthetic(ecs::World& w, NativeQueue& nq, const JageTweenEvent& ev) {
    nq.pending_synthetic_events.push_back(ev);
    mark_pending(w);
}

void on_entity_destroyed(ecs::World& w, ecs::Entity e) {
    if (detail::State* st = detail::state_of(w)) {
        NativeQueue* nq = st->native_queue;
        if (nq == nullptr || nq->header.watched == 0) return;
        nq->destroyed_entities.push_back(e.id());
        st->has_pending_events = true;
        return;
    }
    if (g_loose_queues.load(std::memory_order_relaxed) == 0) return;
    if (NativeQueue* nq = find_queue(w.id()); nq != nullptr && nq->header.watched != 0)
        nq->destroyed_entities.push_back(e.id());
}

Spec spec_from_record(const JageTweenRecord& r) noexcept {
    Spec s;
    s.duration = r.duration;
    s.delay = r.delay;
    s.time_scale = r.rate;
    s.loops = r.loops;
    s.ease = static_cast<Ease>(r.ease);
    s.loop = static_cast<Loop>(r.loop);
    s.tag = r.tag;
    s.group = r.group;
    s.relative = (r.flags & kRequestRelative) != 0;
    s.from = (r.flags & kRequestFrom) != 0;
    s.by_speed = (r.flags & kRequestBySpeed) != 0;
    s.snap = (r.flags & kRequestSnap) != 0;
    s.watched = (r.flags & kRequestWatched) != 0;
    s.record_events = (r.flags & kRequestRecordEvents) != 0;
    return s;
}

std::uint8_t lane_of_op(std::uint8_t op) noexcept {
    switch (op) {
        case static_cast<std::uint8_t>(RequestOp::Move): return static_cast<std::uint8_t>(Lane::Position);
        case static_cast<std::uint8_t>(RequestOp::Scale): return static_cast<std::uint8_t>(Lane::Scale);
        case static_cast<std::uint8_t>(RequestOp::Rotate):
        case static_cast<std::uint8_t>(RequestOp::RotateEuler): return static_cast<std::uint8_t>(Lane::Rotation);
        case static_cast<std::uint8_t>(RequestOp::Field): return static_cast<std::uint8_t>(Lane::Field);
        case detail::kOpDelay: return static_cast<std::uint8_t>(Lane::Delay);
        default: return static_cast<std::uint8_t>(Lane::Position);
    }
}

Handle apply_record(ecs::World& w, const JageTweenRecord& r) {
    const Spec s = spec_from_record(r);
    if (r.op == detail::kOpDelay) return detail::start_delay(w, s, r.serial);
    const ecs::Entity e = ecs::Entity::from_id(r.entity);
    const auto f = [](double v) { return static_cast<float>(v); };
    switch (static_cast<RequestOp>(r.op)) {
        case RequestOp::Move: return detail::start_vec(w, e, {f(r.to0), f(r.to1), f(r.to2)}, s, Lane::Position, r.serial);
        case RequestOp::Scale: return detail::start_vec(w, e, {f(r.to0), f(r.to1), f(r.to2)}, s, Lane::Scale, r.serial);
        case RequestOp::Rotate: return detail::start_rotate(w, e, {f(r.to0), f(r.to1), f(r.to2), f(r.to3)}, s, r.serial);
        case RequestOp::RotateEuler: return detail::start_euler(w, e, {f(r.to0), f(r.to1), f(r.to2)}, s, r.serial);
        case RequestOp::Field: {
            FieldBinding b;
            b.type = r.field_type;
            b.offset = r.field_offset;
            b.kind = static_cast<schema::Kind>(r.field_kind);
            b.components = r.field_components;
            return detail::start_field(w, e, b, Value{{r.to0, r.to1, r.to2, r.to3}}, s, r.serial);
        }
        default: core::emit(core::Severity::Error, "tween", "a queued managed tween record had an unknown op and was dropped"); return {};
    }
}

Handle to_handle(const JageTweenHandle& h) noexcept {
    return Handle{h.owner, h.serial, static_cast<Lane>(h.lane), h.world_epoch, h.world_slot};
}

bool valid_control(std::uint32_t ctrl) {
    if (ctrl < 8u) return true;
    core::emit(core::Severity::Error, "tween", "tween control value out of range");
    return false;
}

bool valid_filter(std::uint32_t filter) {
    if (filter < 4u) return true;
    core::emit(core::Severity::Error, "tween", "tween filter value out of range");
    return false;
}

bool valid_stage_filter(std::uint32_t filter) {
    if (filter < 8u) return true;
    core::emit(core::Severity::Error, "tween", "stage tween filter value out of range");
    return false;
}

struct DispatchGuard {
    bool& flag;
    explicit DispatchGuard(bool& f) noexcept : flag(f) { flag = true; }
    ~DispatchGuard() { flag = false; }
};

void write_state_out(const TweenClock& c, const TweenSpec& sp, std::int64_t* loops, std::uint64_t* fraction, std::int32_t* total_loops, std::uint32_t* flags, double* elapsed) noexcept {
    if (loops != nullptr) *loops = c.phase.loops;
    if (fraction != nullptr) *fraction = (c.channel_flags & (kChanHoldingLoop | kChanHoldingEnd)) != 0 ? std::uint64_t{0} : c.phase.fraction;
    if (total_loops != nullptr) *total_loops = c.loops;
    if (flags != nullptr) *flags = c.flags;
    if (elapsed != nullptr) {
        const core::LoopTime s = (c.flags & kFlagInstant) != 0 ? core::LoopTime{} : detail::start_phase(c, sp);
        const std::uint64_t cur_frac = (c.channel_flags & (kChanHoldingLoop | kChanHoldingEnd)) != 0 ? std::uint64_t{0} : c.phase.fraction;
        const double played = static_cast<double>(c.phase.loops - s.loops) + core::fraction_of(cur_frac) - core::fraction_of(s.fraction);
        *elapsed = played > 0.0 ? played * static_cast<double>(sp.duration) : 0.0;
    }
}

std::int32_t track_state_code(const TweenClock& c, bool enabled) noexcept {
    if (enabled) return 1;
    if ((c.flags & kFlagPaused) != 0) return 2;
    const bool completed = (c.flags & kFlagInstant) != 0 ? (c.phase.loops >= 1) : (c.loops > 0 && c.phase.loops >= c.loops);
    return completed ? 3 : 4;
}

std::int32_t inspect_ecs_track(const ecs::World& w, const JageTweenHandle& h, std::int64_t* loops, std::uint64_t* fraction, std::int32_t* total_loops, std::uint32_t* flags, double* elapsed) noexcept {
    const auto lane = static_cast<Lane>(h.lane);
    if (lane == Lane::Delay) {
        const detail::State* st = detail::state_of(w);
        auto scan = [&](std::span<ecs::ChunkView> chunks) -> std::int32_t {
            for (ecs::ChunkView& v : chunks) {
                const auto dl = v.get_read<TweenDelays>();
                for (std::uint32_t r = 0; r < v.count; ++r) {
                    for (const TweenDelayTrack& k : dl[r].tracks) {
                        if (k.spec.serial != h.serial) continue;
                        write_state_out(k.clock, k.spec, loops, fraction, total_loops, flags, elapsed);
                        if ((k.clock.flags & kFlagActive) != 0) return (k.clock.flags & kFlagPaused) != 0 ? 2 : 1;
                        return track_state_code(k.clock, false);
                    }
                }
            }
            return 0;
        };
        if (st != nullptr) return scan(const_cast<detail::State*>(st)->delays_query.chunks());
        ecs::QueryDesc d;
        d.all = {ecs::type_id<TweenDelays>()};
        d.include_disabled = true;
        ecs::Query q(const_cast<ecs::World&>(w), d);
        return scan(q.chunks());
    }
    const ecs::Entity e = ecs::Entity::from_id(h.owner);
    if (!w.alive(e)) return 0;
    auto check_primary = [&](const auto* k, const auto* kc, ecs::TypeId tid) -> std::int32_t {
        if (k == nullptr || kc == nullptr || kc->spec.serial != h.serial) return 0;
        write_state_out(k->clock, kc->spec, loops, fraction, total_loops, flags, elapsed);
        return track_state_code(k->clock, w.component_enabled(e, tid));
    };
    auto check_channels = [&]() -> std::int32_t {
        const auto* ch = w.get_read<TweenChannels>(e);
        const auto* cs = w.get_read<TweenChannelSpecs>(e);
        if (ch == nullptr || cs == nullptr) return 0;
        const std::size_t n = std::min(ch->tracks.size(), cs->specs.size());
        for (std::size_t i = 0; i < n; ++i) {
            if (ch->tracks[i].lane != h.lane || cs->specs[i].serial != h.serial) continue;
            write_state_out(ch->tracks[i].clock, cs->specs[i], loops, fraction, total_loops, flags, elapsed);
            if ((ch->tracks[i].clock.flags & kFlagActive) != 0) return (ch->tracks[i].clock.flags & kFlagPaused) != 0 ? 2 : 1;
            return track_state_code(ch->tracks[i].clock, false);
        }
        return 0;
    };
    switch (lane) {
        case Lane::Position:
            if (const std::int32_t s = check_primary(w.get_read<TweenPosition>(e), w.get_read<TweenPositionSpec>(e), ecs::type_id<TweenPosition>()); s != 0) return s;
            return check_channels();
        case Lane::Rotation:
            if (const std::int32_t s = check_primary(w.get_read<TweenRotation>(e), w.get_read<TweenRotationSpec>(e), ecs::type_id<TweenRotation>()); s != 0) return s;
            return check_channels();
        case Lane::Scale:
            if (const std::int32_t s = check_primary(w.get_read<TweenScale>(e), w.get_read<TweenScaleSpec>(e), ecs::type_id<TweenScale>()); s != 0) return s;
            return check_channels();
        case Lane::Field:
            if (const auto* f = w.get_read<TweenFields>(e)) {
                const auto* fs = w.get_read<TweenFieldSpecs>(e);
                if (fs == nullptr) return 0;
                const std::size_t n = std::min(f->tracks.size(), fs->specs.size());
                for (std::size_t i = 0; i < n; ++i) {
                    if (fs->specs[i].serial != h.serial) continue;
                    write_state_out(f->tracks[i].clock, fs->specs[i], loops, fraction, total_loops, flags, elapsed);
                    if ((f->tracks[i].clock.flags & kFlagActive) != 0) return (f->tracks[i].clock.flags & kFlagPaused) != 0 ? 2 : 1;
                    return track_state_code(f->tracks[i].clock, false);
                }
            }
            return 0;
        case Lane::Delay:
        case Lane::Stage:
            return 0;
    }
    return 0;
}

std::int32_t inspect_tween_events(const ecs::World& w, const JageTweenHandle& h) noexcept {
    if (static_cast<Lane>(h.lane) == Lane::Delay) return 0;
    const ecs::Entity e = ecs::Entity::from_id(h.owner);
    if (!w.alive(e)) return 0;
    const TweenEvents* ev = w.get_read<TweenEvents>(e);
    if (ev == nullptr) return 0;
    for (std::size_t i = ev->events.size(); i > 0; --i) {
        const TweenEventRecord& rec = ev->events[i - 1];
        if (rec.serial != h.serial || rec.lane != h.lane) continue;
        if (rec.kind == static_cast<std::uint8_t>(TweenEventKind::Completed)) return 3;
        if (rec.kind == static_cast<std::uint8_t>(TweenEventKind::Killed)) return 4;
    }
    return 0;
}

JageTweenQueue* abi_tween_queue(JageWorld* sw) {
    if (sw == nullptr) return nullptr;
    return &ensure_queue(scripting::world_of(sw))->header;
}

std::uint32_t abi_tween_drain(JageWorld* sw) {
    if (sw == nullptr) return 0;
    return detail::drain_managed_queue(scripting::world_of(sw));
}

void flush_stage_managed(ecs::World& w, Stage& stage, NativeStageQueue* nq);
void flush_stage_events(ecs::World& w, Stage& stage, NativeStageQueue* nq);

std::int32_t abi_tween_control(JageWorld* sw, const JageTweenHandle* h, std::uint32_t ctrl, double arg) {
    if (sw == nullptr || h == nullptr) return 0;
    if (!valid_control(ctrl)) return 0;
    ecs::World& w = scripting::world_of(sw);
    (void)detail::drain_managed_queue(w);
    const Handle hh = to_handle(*h);
    if (control(w, hh, static_cast<Control>(ctrl), arg)) return 1;
    if (hh.lane == Lane::Field) {
        (void)detail::drain_managed_stage_queue(w);
        if (Stage* st = Stage::find(w)) {
            const bool ok = st->control(hh, static_cast<Control>(ctrl), arg);
            if (NativeStageQueue* nq = find_stage_queue(w.id())) {
                nq->header.active_count = st->active_count();
                nq->header.frame_writes = st->frame_writes();
                flush_stage_managed(w, *st, nq);
                flush_stage_events(w, *st, nq);
            }
            if (ok) return 1;
        }
    }
    return 0;
}

std::uint32_t abi_tween_control_all(JageWorld* sw, std::uint32_t filter_by, std::uint64_t val, std::uint32_t ctrl, double arg) {
    if (sw == nullptr) return 0;
    if (!valid_filter(filter_by) || !valid_control(ctrl)) return 0;
    ecs::World& w = scripting::world_of(sw);
    (void)detail::drain_managed_queue(w);
    return control_all(w, Filter{static_cast<Filter::By>(filter_by), val}, static_cast<Control>(ctrl), arg);
}

std::int32_t abi_tween_state(JageWorld* sw, const JageTweenHandle* h, std::int64_t* loops, std::uint64_t* fraction, std::int32_t* total_loops, std::uint32_t* flags, double* elapsed) {
    if (sw == nullptr || h == nullptr || h->serial == 0) return 0;
    ecs::World& w = scripting::world_of(sw);
    const Handle hh = to_handle(*h);
    if (!detail::own_handle(w, hh)) return 0;
    (void)detail::drain_managed_queue(w);
    const std::int32_t ecs_state = inspect_ecs_track(w, *h, loops, fraction, total_loops, flags, elapsed);
    if (ecs_state == 1 || ecs_state == 2) return ecs_state;
    if (hh.lane == Lane::Field) {
        (void)detail::drain_managed_stage_queue(w);
        if (Stage* st = Stage::find(w); st != nullptr && st->alive(hh)) {
            core::LoopTime lt{};
            if (st->phase(hh, lt)) {
                if (loops != nullptr) *loops = lt.loops;
                if (fraction != nullptr) *fraction = lt.fraction;
            }
            return 1;
        }
    }
    if (NativeQueue* nq = queue_of(w)) {
        if (const std::int32_t recent = lookup_recent_end(*nq, h->owner, h->serial, h->lane); recent != 0) return recent;
        if (hh.lane == Lane::Field) {
            if (const std::int32_t recent = lookup_recent_end(*nq, h->owner, h->serial, kStageLane); recent != 0) return recent;
        }
    }
    if (const std::int32_t ev_state = inspect_tween_events(w, *h); ev_state != 0) return ev_state;
    return ecs_state;
}

std::uint32_t abi_tween_events(JageWorld* sw, JageTweenEvent* out, std::uint32_t capacity) {
    if (sw == nullptr) return 0;
    ecs::World& w = scripting::world_of(sw);
    const std::uint32_t tick = w.tick();
    ecs::QueryDesc d;
    d.all = {ecs::type_id<TweenEvents>()};
    d.include_disabled = true;
    ecs::Query q(w, d);
    std::uint32_t total = 0;
    for (ecs::ChunkView& v : q.chunks()) {
        const auto ev = v.get_read<TweenEvents>();
        const auto ents = v.entities();
        for (std::uint32_t r = 0; r < v.count; ++r) {
            if (!v.enabled(r)) continue;
            for (const TweenEventRecord& rec : ev[r].events) {
                if (rec.tick != tick) continue;
                if (out != nullptr && total < capacity)
                    out[total] = JageTweenEvent{ents[r].id(), rec.serial, rec.loop, rec.lane, rec.slot, rec.kind, 0};
                ++total;
            }
        }
    }
    return total;
}

float abi_tween_ease_sample(std::uint32_t ease, double t) {
    if (ease >= kEaseCount) return 0.0f;
    return evaluate(static_cast<Ease>(ease), t);
}

std::int32_t abi_tween_set_group_rate(JageWorld* sw, std::uint32_t group, double rate) {
    if (sw == nullptr || group > 0xffffu) return 0;
    ecs::World& w = scripting::world_of(sw);
    (void)detail::drain_managed_queue(w);
    (void)detail::drain_managed_stage_queue(w);
    return set_group_time_scale(w, static_cast<std::uint16_t>(group), rate) ? 1 : 0;
}

double abi_tween_group_rate(JageWorld* sw, std::uint32_t group) {
    if (sw == nullptr || group > 0xffffu) return 1.0;
    return group_time_scale(scripting::world_of(sw), static_cast<std::uint16_t>(group));
}

std::int32_t abi_tween_set_keep_steps(JageWorld* sw, std::uint32_t steps) {
    if (sw == nullptr) return 0;
    return set_keep_steps(scripting::world_of(sw), steps) ? 1 : 0;
}

std::uint32_t abi_tween_keep_steps(JageWorld* sw) {
    if (sw == nullptr) return kDefaultKeepSteps;
    return keep_steps(scripting::world_of(sw));
}

template <typename Track>
bool lane_live(const ecs::World& w, ecs::Entity e) noexcept {
    const Track* k = w.get_read<Track>(e);
    if (k == nullptr) return false;
    return w.component_enabled(e, ecs::type_id<Track>()) || (k->clock.flags & kFlagPaused) != 0;
}

std::int32_t abi_tween_is_tweening(JageWorld* sw, std::uint64_t entity_id) {
    if (sw == nullptr) return 0;
    ecs::World& w = scripting::world_of(sw);
    (void)detail::drain_managed_queue(w);
    const ecs::Entity e = ecs::Entity::from_id(entity_id);
    if (!w.alive(e)) return 0;
    if (lane_live<TweenPosition>(w, e) || lane_live<TweenRotation>(w, e) || lane_live<TweenScale>(w, e)) return 1;
    if (const TweenChannels* ch = w.get_read<TweenChannels>(e)) {
        for (const TweenChannelTrack& k : ch->tracks)
            if ((k.clock.flags & (kFlagActive | kFlagPaused)) != 0) return 1;
    }
    if (const TweenFields* f = w.get_read<TweenFields>(e)) {
        for (const TweenFieldTrack& k : f->tracks)
            if ((k.clock.flags & (kFlagActive | kFlagPaused)) != 0) return 1;
    }
    return 0;
}

void abi_tween_set_dispatch(JageTweenDispatchFn dispatch) { g_dispatch.store(dispatch, std::memory_order_release); }

std::int32_t abi_tween_start_commands(JageCommands* sc, JageWorld* sw, const JageTweenRecord* r, JageTweenHandle* out_handle) {
    ecs::CommandBuffer* cmd_ptr = scripting::live_commands(sc, "tween_start_commands");
    if (cmd_ptr == nullptr || sw == nullptr || r == nullptr) return 0;
    ecs::CommandBuffer& cmd = *cmd_ptr;
    const ecs::World& w = scripting::world_of(sw);
    const ecs::Entity e = ecs::Entity::from_id(r->entity);
    const Spec s = spec_from_record(*r);
    const auto f = [](double v) { return static_cast<float>(v); };
    Handle h{};
    switch (static_cast<RequestOp>(r->op)) {
        case RequestOp::Move: h = move(cmd, w, e, {f(r->to0), f(r->to1), f(r->to2)}, s); break;
        case RequestOp::Scale: h = scale(cmd, w, e, {f(r->to0), f(r->to1), f(r->to2)}, s); break;
        case RequestOp::Rotate: h = rotate(cmd, w, e, {f(r->to0), f(r->to1), f(r->to2), f(r->to3)}, s); break;
        case RequestOp::RotateEuler: h = rotate_euler(cmd, w, e, {f(r->to0), f(r->to1), f(r->to2)}, s); break;
        case RequestOp::Field: {
            FieldBinding b;
            b.type = r->field_type;
            b.offset = r->field_offset;
            b.kind = static_cast<schema::Kind>(r->field_kind);
            b.components = r->field_components;
            h = field(cmd, w, e, b, Value{{r->to0, r->to1, r->to2, r->to3}}, s);
            break;
        }
        default: core::emit(core::Severity::Error, "tween", "unknown tween op for command-buffer start"); return 0;
    }
    if (!h.valid()) return 0;
    if (out_handle != nullptr)
        *out_handle = JageTweenHandle{h.owner, h.serial, static_cast<std::uint8_t>(h.lane), h.world_epoch, h.world_slot};
    return 1;
}

std::int32_t abi_tween_control_commands(JageCommands* sc, const JageTweenHandle* h, std::uint32_t ctrl, double arg) {
    ecs::CommandBuffer* cmd_ptr = scripting::live_commands(sc, "tween_control_commands");
    if (cmd_ptr == nullptr || h == nullptr) return 0;
    if (!valid_control(ctrl)) return 0;
    control(*cmd_ptr, to_handle(*h), static_cast<Control>(ctrl), arg);
    return 1;
}

std::int32_t abi_tween_control_all_commands(JageCommands* sc, std::uint32_t filter_by, std::uint64_t val, std::uint32_t ctrl, double arg) {
    ecs::CommandBuffer* cmd_ptr = scripting::live_commands(sc, "tween_control_all_commands");
    if (cmd_ptr == nullptr) return 0;
    if (!valid_filter(filter_by) || !valid_control(ctrl)) return 0;
    control_all(*cmd_ptr, Filter{static_cast<Filter::By>(filter_by), val}, static_cast<Control>(ctrl), arg);
    return 1;
}

std::uint32_t abi_tween_set_queue_capacity(JageWorld* sw, std::uint32_t capacity) {
    if (sw == nullptr) return 0;
    ecs::World& w = scripting::world_of(sw);
    NativeQueue* nq = ensure_queue(w);
    (void)detail::drain_managed_queue(w);
    const std::uint32_t cap = std::max<std::uint32_t>(capacity, detail::kMinQueueCapacity);
    nq->storage.resize(cap);
    nq->scratch.resize(cap);
    nq->header.records = nq->storage.data();
    nq->header.capacity = cap;
    ++nq->header.generation;
    return cap;
}

std::int32_t abi_tween_set_world_rate(JageWorld* sw, double rate) {
    if (sw == nullptr) return 0;
    ecs::World& w = scripting::world_of(sw);
    (void)detail::drain_managed_queue(w);
    return set_world_time_scale(w, rate) ? 1 : 0;
}

double abi_tween_world_rate(JageWorld* sw) {
    if (sw == nullptr) return 1.0;
    return world_time_scale(scripting::world_of(sw));
}

std::int32_t abi_tween_watch(JageWorld* sw, const JageTweenHandle* h) {
    if (sw == nullptr || h == nullptr) return 0;
    ecs::World& w = scripting::world_of(sw);
    (void)detail::drain_managed_queue(w);
    return watch(w, to_handle(*h)) ? 1 : 0;
}

StageSpec stage_spec_from_record(const JageTweenStageRecord& r) noexcept {
    StageSpec ss;
    ss.spec.duration = r.duration;
    ss.spec.delay = r.delay;
    ss.spec.time_scale = r.rate;
    ss.spec.loops = r.loops;
    ss.spec.ease = static_cast<Ease>(r.ease);
    ss.spec.loop = static_cast<Loop>(r.loop);
    ss.spec.tag = r.tag;
    ss.spec.group = r.group;
    ss.spec.relative = (r.flags & kRequestRelative) != 0;
    ss.spec.from = (r.flags & kRequestFrom) != 0;
    ss.spec.by_speed = (r.flags & kRequestBySpeed) != 0;
    ss.spec.snap = (r.flags & kRequestSnap) != 0;
    ss.point = r.point != 0 ? Point::Late : Point::Frame;
    ss.unscaled = (r.flags & 16u) != 0;
    return ss;
}

void apply_stage_record(Stage& stage, const JageTweenStageRecord& r, const std::vector<std::uint8_t>& names) {
    const StageSpec ss = stage_spec_from_record(r);
    const Value from{{r.from0, r.from1, r.from2, r.from3}};
    const Value to{{r.to0, r.to1, r.to2, r.to3}};
    std::string_view prop;
    if (r.prop_len > 0 && static_cast<std::size_t>(r.prop_offset) + r.prop_len <= names.size())
        prop = std::string_view(reinterpret_cast<const char*>(names.data() + r.prop_offset), r.prop_len);
    const bool has_from = r.has_from != 0;
    Handle h{};
    std::uint64_t ev_owner = r.target;
    switch (static_cast<Writer>(r.writer)) {
        case Writer::None:
        case Writer::ManagedSetter:
            h = stage.start_value(static_cast<Writer>(r.writer), r.target, static_cast<schema::Kind>(r.field_kind), from, to, ss, r.serial);
            break;
        case Writer::EntityField: {
            FieldBinding b;
            b.type = r.field_type;
            b.offset = r.field_offset;
            b.kind = static_cast<schema::Kind>(r.field_kind);
            b.components = r.field_components;
            h = stage.start_field(ecs::Entity::from_id(r.target), b, to, ss, r.serial);
            break;
        }
        case Writer::PropertyBlock:
            h = stage.start_property_block(r.target, static_cast<PropertyKind>(r.prop_kind), prop, from, to, has_from, ss, r.serial);
            break;
        case Writer::RuntimeMaterial:
            h = stage.start_material(r.target, static_cast<PropertyKind>(r.prop_kind), prop, from, to, has_from, ss, r.serial);
            break;
        case Writer::AudioBus:
            h = stage.start_audio_bus(static_cast<std::uint32_t>(r.target), static_cast<float>(r.from0), static_cast<float>(r.to0), has_from, ss, r.serial);
            break;
        case Writer::AudioParameter:
            if (!prop.empty()) ev_owner = core::fnv1a64(prop);
            h = stage.start_audio_parameter(prop, static_cast<float>(r.from0), static_cast<float>(r.to0), has_from, ss, r.serial);
            break;
    }
    if (!h.valid()) stage.push_event(StageEvent{ev_owner, r.serial, 0, TweenEventKind::Killed});
}

void flush_stage_managed(ecs::World& w, Stage& stage, NativeStageQueue* nq) {
    if (nq == nullptr) return;
    if (stage.managed_values().empty()) return;
    if (nq->dispatching) {
        core::emit(core::Severity::Error, "tween", "re-entrant stage managed value dispatch refused");
        return;
    }
    const DispatchGuard guard(nq->dispatching);
    stage.take_managed_values(nq->taken_managed);
    const JageTweenManagedFn mfn = g_stage_managed_dispatch.load(std::memory_order_acquire);
    if (mfn == nullptr || nq->taken_managed.empty()) return;
    nq->managed_values.clear();
    nq->managed_values.reserve(nq->taken_managed.size());
    for (const ManagedValue& mv : nq->taken_managed)
        nq->managed_values.push_back(JageTweenManagedValue{mv.owner, mv.serial, mv.kind, mv.components, 0, mv.v[0], mv.v[1], mv.v[2], mv.v[3]});
    scripting::managed_call(mfn, scripting::handle(w), nq->managed_values.data(), static_cast<std::uint32_t>(nq->managed_values.size()));
    nq->managed_values.clear();
}

void flush_stage_events(ecs::World& w, Stage& stage, NativeStageQueue* nq) {
    if (nq == nullptr) return;
    if (stage.events().empty()) return;
    if (nq->dispatching) {
        core::emit(core::Severity::Error, "tween", "re-entrant stage tween event dispatch refused");
        return;
    }
    const DispatchGuard guard(nq->dispatching);
    stage.take_events(nq->taken_events);
    if (nq->taken_events.empty()) return;
    for (const StageEvent& e : nq->taken_events) {
        if (e.kind == TweenEventKind::Completed) detail::record_managed_end(w, e.owner, e.serial, Lane::Stage, 3);
        else if (e.kind == TweenEventKind::Killed) detail::record_managed_end(w, e.owner, e.serial, Lane::Stage, 4);
    }
    if (detail::State* st = detail::state_of(w)) {
        detail::sync_step_state(*st, w);
        if (st->suppressing_list_events()) return;
    }
    const JageTweenDispatchFn fn = g_stage_events_dispatch.load(std::memory_order_acquire);
    if (fn == nullptr || nq->header.watched == 0) return;
    nq->events.clear();
    nq->events.reserve(nq->taken_events.size());
    for (const StageEvent& e : nq->taken_events)
        nq->events.push_back(JageTweenEvent{e.owner, e.serial, e.loop, kStageLane, 0, static_cast<std::uint8_t>(e.kind), 0});
    scripting::managed_call(fn, scripting::handle(w), nq->events.data(), static_cast<std::uint32_t>(nq->events.size()));
    nq->events.clear();
}

JageTweenStageQueue* abi_tween_stage_queue(JageWorld* sw) {
    if (sw == nullptr) return nullptr;
    return &ensure_stage_queue(scripting::world_of(sw))->header;
}

std::uint32_t abi_tween_stage_drain(JageWorld* sw) {
    if (sw == nullptr) return 0;
    ecs::World& w = scripting::world_of(sw);
    const std::uint32_t n = detail::drain_managed_stage_queue(w);
    if (Stage* st = Stage::find(w)) {
        if (NativeStageQueue* nq = find_stage_queue(w.id())) {
            flush_stage_managed(w, *st, nq);
            flush_stage_events(w, *st, nq);
        }
    }
    return n;
}

std::int32_t abi_tween_stage_control(JageWorld* sw, const JageTweenHandle* h, std::uint32_t ctrl, double arg) {
    if (sw == nullptr || h == nullptr) return 0;
    if (!valid_control(ctrl)) return 0;
    ecs::World& w = scripting::world_of(sw);
    (void)detail::drain_managed_stage_queue(w);
    Stage* st = Stage::find(w);
    if (st == nullptr) return 0;
    const bool ok = st->control(to_handle(*h), static_cast<Control>(ctrl), arg);
    if (NativeStageQueue* nq = find_stage_queue(w.id())) {
        nq->header.active_count = st->active_count();
        nq->header.frame_writes = st->frame_writes();
        flush_stage_managed(w, *st, nq);
        flush_stage_events(w, *st, nq);
    }
    return ok ? 1 : 0;
}

std::uint32_t abi_tween_stage_control_all(JageWorld* sw, std::uint32_t filter_by, std::uint64_t val, std::uint32_t ctrl, double arg) {
    if (sw == nullptr) return 0;
    if (!valid_stage_filter(filter_by) || !valid_control(ctrl)) return 0;
    ecs::World& w = scripting::world_of(sw);
    (void)detail::drain_managed_stage_queue(w);
    Stage* st = Stage::find(w);
    if (st == nullptr) return 0;
    std::uint32_t touched = 0;
    if (filter_by < 4u) {
        touched = st->control_all(Filter{static_cast<Filter::By>(filter_by), val}, static_cast<Control>(ctrl), arg);
    } else if (ctrl == static_cast<std::uint32_t>(Control::Kill)) {
        switch (filter_by) {
            case 4u: touched = st->kill_target(Writer::RuntimeMaterial, val); break;
            case 5u: touched = st->kill_target(Writer::AudioBus, val); break;
            case 6u: touched = st->kill_target(Writer::AudioParameter, val); break;
            case 7u: touched = st->kill_target(val); break;
            default: break;
        }
    }
    if (NativeStageQueue* nq = find_stage_queue(w.id())) {
        nq->header.active_count = st->active_count();
        nq->header.frame_writes = st->frame_writes();
        flush_stage_managed(w, *st, nq);
        flush_stage_events(w, *st, nq);
    }
    return touched;
}

std::int32_t abi_tween_stage_state(JageWorld* sw, const JageTweenHandle* h, std::int64_t* loops, std::uint64_t* fraction) {
    if (sw == nullptr || h == nullptr) return 0;
    ecs::World& w = scripting::world_of(sw);
    (void)detail::drain_managed_stage_queue(w);
    Stage* st = Stage::find(w);
    if (st == nullptr) return 0;
    const Handle hh = to_handle(*h);
    if (!st->alive(hh)) return 0;
    core::LoopTime lt{};
    if (st->phase(hh, lt)) {
        if (loops != nullptr) *loops = lt.loops;
        if (fraction != nullptr) *fraction = lt.fraction;
    }
    return 1;
}

std::uint32_t abi_tween_stage_point(JageWorld* sw, std::uint32_t point, std::int64_t scaled_ns, std::int64_t unscaled_ns) {
    if (sw == nullptr) return 0;
    return detail::step_managed_stage_point(scripting::world_of(sw), point != 0 ? Point::Late : Point::Frame, scaled_ns, unscaled_ns);
}

std::uint32_t abi_tween_stage_frame(JageWorld* sw, std::uint64_t cycle, std::int64_t real_ns) {
    if (sw == nullptr) return 0;
    return detail::step_managed_stage_frame(scripting::world_of(sw), cycle, real_ns);
}

std::uint64_t abi_tween_stage_frame_writes(JageWorld* sw) {
    if (sw == nullptr) return 0;
    Stage* st = Stage::find(scripting::world_of(sw));
    return st != nullptr ? st->frame_writes() : 0;
}

void abi_tween_stage_set_dispatch(JageTweenDispatchFn events_dispatch, JageTweenManagedFn managed_dispatch) {
    g_stage_events_dispatch.store(events_dispatch, std::memory_order_release);
    g_stage_managed_dispatch.store(managed_dispatch, std::memory_order_release);
}

void fill_tween_abi(JageApi& t) {
    t.tween_queue = &abi_tween_queue;
    t.tween_drain = &abi_tween_drain;
    t.tween_control = &abi_tween_control;
    t.tween_control_all = &abi_tween_control_all;
    t.tween_state = &abi_tween_state;
    t.tween_events = &abi_tween_events;
    t.tween_ease_sample = &abi_tween_ease_sample;
    t.tween_set_group_rate = &abi_tween_set_group_rate;
    t.tween_group_rate = &abi_tween_group_rate;
    t.tween_set_keep_steps = &abi_tween_set_keep_steps;
    t.tween_keep_steps = &abi_tween_keep_steps;
    t.tween_is_tweening = &abi_tween_is_tweening;
    t.tween_set_dispatch = &abi_tween_set_dispatch;
    t.tween_start_commands = &abi_tween_start_commands;
    t.tween_control_commands = &abi_tween_control_commands;
    t.tween_control_all_commands = &abi_tween_control_all_commands;
    t.tween_set_queue_capacity = &abi_tween_set_queue_capacity;
    t.tween_set_world_rate = &abi_tween_set_world_rate;
    t.tween_world_rate = &abi_tween_world_rate;
    t.tween_watch = &abi_tween_watch;
    t.tween_stage_queue = &abi_tween_stage_queue;
    t.tween_stage_drain = &abi_tween_stage_drain;
    t.tween_stage_control = &abi_tween_stage_control;
    t.tween_stage_control_all = &abi_tween_stage_control_all;
    t.tween_stage_state = &abi_tween_stage_state;
    t.tween_stage_point = &abi_tween_stage_point;
    t.tween_stage_frame_writes = &abi_tween_stage_frame_writes;
    t.tween_stage_set_dispatch = &abi_tween_stage_set_dispatch;
    t.tween_stage_frame = &abi_tween_stage_frame;
}

struct Registration {
    Registration() {
        scripting::provide(&fill_tween_abi);
        ecs::on_entity_destroy(&on_entity_destroyed);
    }
};
const Registration g_registration;

}  // namespace

namespace detail {

void bind_queue_to_state(State& st) {
    if (g_loose_queues.load(std::memory_order_relaxed) != 0) {
        std::lock_guard<std::mutex> lock(queue_mutex());
        if (NativeQueue* nq = find_queue_locked(st.world_id)) {
            if (!nq->bound_to_state) {
                nq->bound_to_state = true;
                g_loose_queues.fetch_sub(1, std::memory_order_relaxed);
            }
            st.native_queue = nq;
            st.managed_queue = &nq->header;
            st.has_pending_events = !nq->pending_synthetic_events.empty() || !nq->destroyed_entities.empty();
        }
    }
    if (NativeStageQueue* sq = find_stage_queue(st.world_id)) st.stage_queue = &sq->header;
}

void unbind_queue_from_state(State& st) {
    st.stage = nullptr;
    st.stage_queue = nullptr;
    if (st.native_queue == nullptr) return;
    std::lock_guard<std::mutex> lock(queue_mutex());
    if (st.native_queue->bound_to_state) {
        st.native_queue->bound_to_state = false;
        g_loose_queues.fetch_add(1, std::memory_order_relaxed);
    }
    st.native_queue = nullptr;
    st.managed_queue = nullptr;
    st.has_pending_events = false;
}

void release_managed_queue(ecs::World& w) {
    State* st = state_of(w);
    if (st != nullptr) {
        st->native_queue = nullptr;
        st->managed_queue = nullptr;
        st->stage_queue = nullptr;
        st->has_pending_events = false;
    }
    std::lock_guard<std::mutex> lock(queue_mutex());
    auto& list = queues();
    for (std::size_t i = 0; i < list.size(); ++i) {
        if (list[i]->world_id != w.id()) continue;
        if (!list[i]->bound_to_state) g_loose_queues.fetch_sub(1, std::memory_order_relaxed);
        list[i] = std::move(list.back());
        list.pop_back();
        break;
    }
    auto& slist = stage_queues();
    for (std::size_t i = 0; i < slist.size(); ++i) {
        if (slist[i]->world_id != w.id()) continue;
        slist[i] = std::move(slist.back());
        slist.pop_back();
        break;
    }
}

void notify_managed_control(ecs::World& w, std::uint64_t owner, std::uint32_t serial, Lane lane, std::uint8_t slot, std::uint8_t event_kind) {
    NativeQueue* nq = queue_of(w);
    if (nq == nullptr || nq->header.watched == 0) return;
    push_synthetic(w, *nq, JageTweenEvent{owner, serial, 0, static_cast<std::uint8_t>(lane), slot, event_kind, 0});
}

void record_managed_end(ecs::World& w, std::uint64_t owner, std::uint32_t serial, Lane lane, std::uint8_t end_state) {
    if (NativeQueue* nq = queue_of(w)) record_end(*nq, owner, serial, static_cast<std::uint8_t>(lane), end_state);
}

std::uint32_t drain_managed_stage_queue(ecs::World& w) {
    NativeStageQueue* nq = find_stage_queue(w.id());
    if (nq == nullptr || nq->header.count == 0) return 0;
    const std::uint32_t n = std::min(nq->header.count, nq->header.capacity);
    const std::uint32_t nb = std::min(nq->header.name_bytes, nq->header.name_capacity);
    nq->scratch.assign(nq->storage.begin(), nq->storage.begin() + static_cast<std::ptrdiff_t>(n));
    nq->names_scratch.assign(nq->names.begin(), nq->names.begin() + static_cast<std::ptrdiff_t>(nb));
    nq->header.count = 0;
    nq->header.first_serial = 0;
    nq->header.name_bytes = 0;
    ++nq->header.generation;
    Stage& stage = Stage::of(w);
    for (std::uint32_t i = 0; i < n; ++i) apply_stage_record(stage, nq->scratch[i], nq->names_scratch);
    nq->header.active_count = stage.active_count();
    nq->header.frame_writes = stage.frame_writes();
    return n;
}

std::uint32_t step_managed_stage_point(ecs::World& w, Point point, std::int64_t scaled_ns, std::int64_t unscaled_ns) {
    NativeStageQueue* nq = find_stage_queue(w.id());
    if (nq != nullptr && nq->dispatching) {
        core::emit(core::Severity::Error, "tween", "re-entrant stage tween step refused");
        return 0;
    }
    (void)drain_managed_stage_queue(w);
    Stage* stage = Stage::find(w);
    if (stage == nullptr) return 0;
    const std::uint32_t stepped = stage->step(point, scaled_ns, unscaled_ns, true);
    nq = find_stage_queue(w.id());
    if (nq != nullptr) {
        nq->header.active_count = stage->active_count();
        nq->header.frame_writes = stage->frame_writes();
        flush_stage_managed(w, *stage, nq);
        flush_stage_events(w, *stage, nq);
    }
    return stepped;
}

std::uint32_t step_managed_stage_frame(ecs::World& w, std::uint64_t cycle, std::int64_t real_ns) {
    NativeStageQueue* nq = find_stage_queue(w.id());
    if (nq != nullptr && nq->dispatching) {
        core::emit(core::Severity::Error, "tween", "re-entrant stage tween step refused");
        return 0;
    }
    (void)drain_managed_stage_queue(w);
    Stage* stage = Stage::find(w);
    if (stage == nullptr) return 0;
    if (stage->last_frame_cycle() == cycle) return 0;
    stage->set_last_frame_cycle(cycle);
    const std::int64_t unscaled_ns = real_ns < 0 ? 0 : real_ns;
    std::int64_t scaled_ns = unscaled_ns;
    if (const State* st = state_of(w)) scaled_ns = scaled_frame_ns(*st, unscaled_ns);
    const std::uint32_t stepped = stage->step(Point::Frame, scaled_ns, unscaled_ns, true);
    nq = find_stage_queue(w.id());
    if (nq != nullptr) {
        nq->header.active_count = stage->active_count();
        nq->header.frame_writes = stage->frame_writes();
        flush_stage_managed(w, *stage, nq);
        flush_stage_events(w, *stage, nq);
    }
    return stepped;
}

std::uint32_t drain_managed_queue(ecs::World& w) {
    State* st = state_of(w);
    NativeQueue* nq = st != nullptr ? st->native_queue : find_queue(w.id());
    if (nq == nullptr || nq->header.count == 0) return 0;
    const std::uint32_t n = std::min(nq->header.count, nq->header.capacity);
    if (nq->scratch.size() < nq->storage.size()) nq->scratch.resize(nq->storage.size());
    std::swap(nq->storage, nq->scratch);
    nq->header.records = nq->storage.data();
    nq->header.count = 0;
    nq->header.first_serial = 0;
    ++nq->header.generation;
    BatchStartContext batch;
    batch.world_id = w.id();
    batch.state = st;
    batch.settings = settings_of(w);
    batch.settings_valid = true;
    BatchStartContext* prev = set_batch_start_context(&batch);
    struct RestoreBatch {
        BatchStartContext* p;
        BatchStartContext& b;
        ~RestoreBatch() {
            set_batch_start_context(p);
            if (b.state != nullptr && b.starts != 0) b.state->starts.fetch_add(b.starts, std::memory_order_relaxed);
        }
    } guard{prev, batch};
    for (std::uint32_t i = 0; i < n; ++i) {
        const JageTweenRecord& r = nq->scratch[i];
        if (r.op == detail::kOpCancelled) continue;
        const std::uint8_t lane = lane_of_op(r.op);
        const Handle h = apply_record(w, r);
        if (r.op == kOpDelay) batch.settings = settings_of(w);
        if (!h.valid()) {
            record_end(*nq, r.entity, r.serial, lane, 4);
            push_synthetic(w, *nq, JageTweenEvent{r.entity, r.serial, 0, lane, 0, kEventKilled, 0});
        } else if (r.op != kOpDelay && !(r.duration > 0.0) && !alive(w, h)) {
            record_end(*nq, r.entity, r.serial, lane, 3);
        }
    }
    return n;
}

void dispatch_managed_events(ecs::World& w, State& st) {
    NativeQueue* nq = st.native_queue;
    if (nq == nullptr) { st.has_pending_events = false; return; }
    sync_step_state(st, w);
    if (st.suppressing_list_events()) return;
    if (nq->dispatching) {
        core::emit(core::Severity::Error, "tween", "re-entrant tween event dispatch refused");
        return;
    }
    const DispatchGuard guard(nq->dispatching);
    take_events(w, nq->taken_events);
    const std::size_t total = nq->taken_events.size() + nq->pending_synthetic_events.size() + nq->destroyed_entities.size();
    nq->dispatch_buf.clear();
    nq->dispatch_buf.reserve(total);
    for (const EventEntry& rec : nq->taken_events) {
        const auto kind = static_cast<std::uint8_t>(rec.kind);
        const auto lane = static_cast<std::uint8_t>(rec.lane);
        const std::uint64_t owner = rec.lane == Lane::Delay ? std::uint64_t{0} : rec.entity.id();
        if (kind == kEventCompleted) record_end(*nq, owner, rec.handle.serial, lane, 3);
        else if (kind == kEventKilled) record_end(*nq, owner, rec.handle.serial, lane, 4);
        nq->dispatch_buf.push_back(JageTweenEvent{owner, rec.handle.serial, rec.loop, lane, rec.slot, kind, 0});
    }
    for (const JageTweenEvent& ev : nq->pending_synthetic_events) nq->dispatch_buf.push_back(ev);
    nq->pending_synthetic_events.clear();
    for (const std::uint64_t dead : nq->destroyed_entities)
        nq->dispatch_buf.push_back(JageTweenEvent{dead, 0, 0, 0, 0, kEventDestroyed, 0});
    nq->destroyed_entities.clear();
    st.has_pending_events = false;
    const JageTweenDispatchFn fn = g_dispatch.load(std::memory_order_acquire);
    if (fn == nullptr || nq->header.watched == 0) { nq->dispatch_buf.clear(); return; }
    if (nq->dispatch_buf.empty() && nq->header.update_watched == 0) return;
    scripting::managed_call(fn, reinterpret_cast<JageWorld*>(&w), nq->dispatch_buf.data(), static_cast<std::uint32_t>(nq->dispatch_buf.size()));
    nq->dispatch_buf.clear();
}

}  // namespace detail
}  // namespace jage::tween
