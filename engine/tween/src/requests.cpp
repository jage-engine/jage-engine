// Starts, controls and retargets from chunk jobs: request entities recorded through the job's command buffer, applied after the playback.
#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <mutex>
#include <utility>

#include "internal.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"

namespace jage::tween {
namespace detail {
namespace {

// Requests recorded in this process and not yet applied: a playback without them looks no further.
std::atomic<std::uint64_t> g_recorded{0};

// The start queues of worlds without tween systems (with a Simulation the queue is in its State).
struct LooseQueue {
    std::uint64_t world = 0;
    std::vector<TweenRequest> records;
};
std::mutex& loose_mutex() {
    static auto* m = new std::mutex();  // never destroyed, as the queues: a World may end after this file's statics
    return *m;
}
std::vector<LooseQueue>& loose_queues() {
    static auto* q = new std::vector<LooseQueue>();
    return *q;
}
std::atomic<std::uint64_t> g_loose{0};

void fail(std::string_view what) { core::emit(core::Severity::Error, "tween", what); }

// The checks a job can make without the world; the rest wait for the apply.
bool spec_ok(const Spec& s, bool transform_lane) {
    if (!std::isfinite(s.duration) || !std::isfinite(s.delay) || !std::isfinite(s.loop_delay) || !std::isfinite(s.end_delay) || !std::isfinite(s.time_scale)) {
        fail("a duration, delay or time scale is not finite");
        return false;
    }
    if (s.duration < 0 || s.delay < 0 || s.loop_delay < 0 || s.end_delay < 0) { fail("a duration, speed or delay is negative"); return false; }
    if (s.loops == 0 || s.loops < -1) { fail("loops must be at least 1 or -1 (endless)"); return false; }
    if (static_cast<std::uint16_t>(s.ease) >= kEaseCount) { fail("the ease is not one of the 31"); return false; }
    if (static_cast<std::uint8_t>(s.loop) > static_cast<std::uint8_t>(Loop::Incremental)) { fail("the loop mode is not Restart, Yoyo or Incremental"); return false; }
    if (s.from && s.from_to) { fail("from and from_to cannot both be set"); return false; }
    if (transform_lane) {
        if (s.axis_mask == 0 || (s.axis_mask & ~kAxisXYZ) != 0) { fail("the axis mask must select at least one of x, y, z"); return false; }
        if (static_cast<std::uint8_t>(s.space) > static_cast<std::uint8_t>(Space::World)) { fail("the space must be Local or World"); return false; }
    }
    if (s.from_to) {
        for (const double v : s.from_value.v) if (!std::isfinite(v)) { fail("the explicit start value is not finite"); return false; }
    }
    return true;
}

TweenRequest from_spec(RequestOp op, ecs::Entity e, const Spec& s) {
    TweenRequest r;
    r.op = static_cast<std::uint8_t>(op);
    r.entity.id = e.id();
    r.duration = s.duration;
    r.delay = s.delay;
    r.loop_delay = s.loop_delay;
    r.end_delay = s.end_delay;
    r.time_scale = s.time_scale;
    r.loops = s.loops;
    r.ease = static_cast<std::uint16_t>(s.ease);
    r.loop = static_cast<std::uint8_t>(s.loop);
    r.tag = s.tag;
    r.group = s.group;
    r.axis_mask = s.axis_mask;
    r.space = static_cast<std::uint8_t>(s.space);
    for (int i = 0; i < 4; ++i) r.from_value[i] = s.from_value.v[i];
    r.flags = static_cast<std::uint8_t>((s.relative ? kRequestRelative : 0) | (s.from ? kRequestFrom : 0) | (s.by_speed ? kRequestBySpeed : 0) |
                                        (s.snap ? kRequestSnap : 0) | (s.watched ? kRequestWatched : 0) | (s.record_events ? kRequestRecordEvents : 0) |
                                        (s.from_to ? kRequestFromTo : 0));
    return r;
}

std::uint64_t bits(double d) noexcept { return std::bit_cast<std::uint64_t>(d); }

// The serial of a recorded start: the tick and every number of the request, so worker order cannot change it.
std::uint32_t request_serial(std::uint32_t tick, const TweenRequest& r, std::string_view domain) noexcept {
    std::uint64_t h = core::fnv1a64(domain);
    const std::uint64_t parts[] = {tick, r.entity.id, r.field_type, r.field_offset, r.op, bits(r.to[0]), bits(r.to[1]), bits(r.to[2]), bits(r.to[3]),
                                   bits(r.from_value[0]), bits(r.from_value[1]), bits(r.from_value[2]), bits(r.from_value[3]),
                                   bits(r.duration), bits(r.delay), bits(r.loop_delay), bits(r.end_delay), bits(r.time_scale),
                                   static_cast<std::uint32_t>(r.loops), r.ease, r.loop, r.flags, r.tag, r.group, r.axis_mask, r.space};
    for (const std::uint64_t p : parts) h = core::hash_combine(h, p);
    const auto s = static_cast<std::uint32_t>(h ^ (h >> 32));
    return s != 0 ? s : 1u;
}

void put(ecs::CommandBuffer& cmd, const TweenRequest& r) {
    const ecs::TypeId types[] = {ecs::type_id<TweenRequest>()};
    const ecs::Entity p = cmd.create(types);
    cmd.set(p, r);
    g_recorded.fetch_add(1, std::memory_order_relaxed);
}

Handle record_start(ecs::CommandBuffer& cmd, const ecs::World& w, TweenRequest& r, Lane lane) {
    r.serial = request_serial(w.tick(), r, "tween-request");
    put(cmd, r);
    return make_handle(w, r.entity.id, r.serial, lane);
}

Lane lane_of(RequestOp op) noexcept {
    switch (op) {
        case RequestOp::Scale: return Lane::Scale;
        case RequestOp::Rotate: case RequestOp::RotateEuler: return Lane::Rotation;
        case RequestOp::Field: return Lane::Field;
        default: return Lane::Position;
    }
}

void push_queue(ecs::World& w, const TweenRequest& r) {
    if (State* st = state_of(w)) { st->queue.push_back(r); return; }
    const std::lock_guard lock(loose_mutex());
    std::vector<LooseQueue>& all = loose_queues();
    auto it = std::find_if(all.begin(), all.end(), [&](const LooseQueue& q) { return q.world == w.id(); });
    if (it == all.end()) { all.push_back(LooseQueue{w.id(), {}}); it = all.end() - 1; }
    it->records.push_back(r);
    g_loose.fetch_add(1, std::memory_order_relaxed);
}

bool finite(const double* v, int n) {
    for (int i = 0; i < n; ++i) if (!std::isfinite(v[i])) return false;
    return true;
}

Handle record_vec(ecs::CommandBuffer& cmd, const ecs::World& w, ecs::Entity e, schema::Vec3 to, const Spec& spec, RequestOp op, Lane lane) {
    if (!spec_ok(spec, true)) return {};
    TweenRequest r = from_spec(op, e, spec);
    r.to[0] = static_cast<double>(to.x);
    r.to[1] = static_cast<double>(to.y);
    r.to[2] = static_cast<double>(to.z);
    if (!finite(r.to, 3)) { fail("the target is not finite"); return {}; }
    return record_start(cmd, w, r, lane);
}

}  // namespace

Spec request_spec(const TweenRequest& r) noexcept {
    Spec s;
    s.duration = r.duration;
    s.delay = r.delay;
    s.loop_delay = r.loop_delay;
    s.end_delay = r.end_delay;
    s.time_scale = r.time_scale;
    s.loops = r.loops;
    s.ease = static_cast<Ease>(r.ease);
    s.loop = static_cast<Loop>(r.loop);
    s.tag = r.tag;
    s.group = r.group;
    s.axis_mask = r.axis_mask;
    s.space = static_cast<Space>(r.space);
    for (int i = 0; i < 4; ++i) s.from_value.v[i] = r.from_value[i];
    s.relative = (r.flags & kRequestRelative) != 0;
    s.from = (r.flags & kRequestFrom) != 0;
    s.from_to = (r.flags & kRequestFromTo) != 0;
    s.by_speed = (r.flags & kRequestBySpeed) != 0;
    s.snap = (r.flags & kRequestSnap) != 0;
    s.watched = (r.flags & kRequestWatched) != 0;
    s.record_events = (r.flags & kRequestRecordEvents) != 0;
    return s;
}

void take_loose_queue(std::uint64_t world_id, std::vector<TweenRequest>& dst) {
    if (g_loose.load(std::memory_order_relaxed) == 0) return;
    const std::lock_guard lock(loose_mutex());
    std::vector<LooseQueue>& all = loose_queues();
    const auto it = std::find_if(all.begin(), all.end(), [&](const LooseQueue& q) { return q.world == world_id; });
    if (it == all.end()) return;
    const std::size_t n = it->records.size();
    dst.insert(dst.end(), it->records.begin(), it->records.end());
    all.erase(it);
    g_loose.fetch_sub(n, std::memory_order_relaxed);
}

void return_loose_queue(std::uint64_t world_id, std::vector<TweenRequest>& src) {
    if (src.empty()) return;
    const std::lock_guard lock(loose_mutex());
    std::vector<LooseQueue>& all = loose_queues();
    auto it = std::find_if(all.begin(), all.end(), [&](const LooseQueue& q) { return q.world == world_id; });
    if (it == all.end()) { all.push_back(LooseQueue{world_id, {}}); it = all.end() - 1; }
    const std::size_t n = src.size();
    it->records.insert(it->records.end(), src.begin(), src.end());
    src.clear();
    g_loose.fetch_add(n, std::memory_order_relaxed);
}

void drop_loose_queue(std::uint64_t world_id) {
    if (g_loose.load(std::memory_order_relaxed) == 0) return;
    const std::lock_guard lock(loose_mutex());
    std::vector<LooseQueue>& all = loose_queues();
    const auto it = std::find_if(all.begin(), all.end(), [&](const LooseQueue& q) { return q.world == world_id; });
    if (it == all.end()) return;
    const std::size_t n = it->records.size();
    all.erase(it);
    g_loose.fetch_sub(n, std::memory_order_relaxed);
}

void drain_queue(ecs::World& w) {
    if (State* st = state_of(w)) {
        if (st->draining_queue) return;
        if (g_loose.load(std::memory_order_relaxed) != 0) {
            std::vector<TweenRequest> loose;
            take_loose_queue(w.id(), loose);
            if (!loose.empty()) st->queue.insert(st->queue.begin(), loose.begin(), loose.end());
        }
        if (st->queue.empty()) return;
        st->draining_queue = true;
        while (!st->queue.empty()) {
            // swapped out first so a start applied from the batch may queue again into the emptied queue
            std::swap(st->queue, st->draining);
            for (const TweenRequest& r : st->draining) apply_request(w, r);
            st->draining.clear();
        }
        st->draining_queue = false;
        return;
    }
    if (g_loose.load(std::memory_order_relaxed) == 0) return;
    thread_local bool t_draining_loose = false;
    if (t_draining_loose) return;
    std::vector<TweenRequest> batch;
    take_loose_queue(w.id(), batch);
    if (batch.empty()) return;
    t_draining_loose = true;
    for (const TweenRequest& r : batch) apply_request(w, r);
    t_draining_loose = false;
}

void apply_request(ecs::World& w, const TweenRequest& r) {
    const ecs::Entity e = ecs::Entity::from_id(r.entity.id);
    // a target another record of the playback destroyed is dropped quietly, as the command buffer drops its records
    if (static_cast<RequestOp>(r.op) != RequestOp::ControlAll && !w.alive(e)) return;
    const Spec s = request_spec(r);
    const auto f = [](double v) { return static_cast<float>(v); };
    switch (static_cast<RequestOp>(r.op)) {
        case RequestOp::Move: (void)start_vec(w, e, {f(r.to[0]), f(r.to[1]), f(r.to[2])}, s, Lane::Position, r.serial); return;
        case RequestOp::Scale: (void)start_vec(w, e, {f(r.to[0]), f(r.to[1]), f(r.to[2])}, s, Lane::Scale, r.serial); return;
        case RequestOp::Rotate: (void)start_rotate(w, e, {f(r.to[0]), f(r.to[1]), f(r.to[2]), f(r.to[3])}, s, r.serial); return;
        case RequestOp::RotateEuler: (void)start_euler(w, e, {f(r.to[0]), f(r.to[1]), f(r.to[2])}, s, r.serial); return;
        case RequestOp::Field: {
            FieldBinding b;
            b.type = r.field_type;
            b.offset = r.field_offset;
            b.kind = static_cast<schema::Kind>(r.field_kind);
            b.components = r.field_components;
            (void)start_field(w, e, b, Value{{r.to[0], r.to[1], r.to[2], r.to[3]}}, s, r.serial);
            return;
        }
        case RequestOp::Control:
            (void)control(w, Handle{r.entity.id, r.serial, static_cast<Lane>(r.lane), r.world_epoch, r.world_slot}, static_cast<Control>(r.control), r.argument);
            return;
        case RequestOp::ControlAll: {
            Filter filter;
            filter.by = static_cast<Filter::By>(r.filter);
            filter.value = r.target;
            (void)control_all(w, filter, static_cast<Control>(r.control), r.argument);
            return;
        }
        case RequestOp::Watch:
            (void)watch(w, Handle{r.entity.id, r.serial, static_cast<Lane>(r.lane), r.world_epoch, r.world_slot});
            return;
        case RequestOp::Retarget: {
            const Handle h{r.entity.id, r.serial, static_cast<Lane>(r.lane), r.world_epoch, r.world_slot};
            const bool restart = (r.flags & kRequestRestartClock) != 0;
            if (r.control == kRetargetVec3) (void)retarget(w, h, schema::Vec3{f(r.to[0]), f(r.to[1]), f(r.to[2])}, restart);
            else if (r.control == kRetargetQuat) (void)retarget(w, h, schema::Quat{f(r.to[0]), f(r.to[1]), f(r.to[2]), f(r.to[3])}, restart);
            else (void)retarget(w, h, Value{{r.to[0], r.to[1], r.to[2], r.to[3]}}, restart);
            return;
        }
    }
    fail("a tween request of an unknown kind was dropped");
}

void apply_requests(ecs::World& w) {
    drain_queue(w);
    State* st = state_of(w);
    if (st == nullptr && g_recorded.load(std::memory_order_relaxed) == 0) return;
    std::vector<TweenRequest> local;
    std::vector<ecs::Entity> local_rows;
    std::vector<TweenRequest>& reqs = st != nullptr ? st->requests : local;
    std::vector<ecs::Entity>& rows = st != nullptr ? st->request_rows : local_rows;
    auto gather = [&](ecs::Query& q) {
        for (ecs::ChunkView& v : q.chunks()) {
            const auto col = v.get_read<TweenRequest>();
            const auto ents = v.entities();
            for (std::uint32_t i = 0; i < v.count; ++i) {
                reqs.push_back(col[i]);
                rows.push_back(ents[i]);
            }
        }
    };
    reqs.clear();
    rows.clear();
    if (st != nullptr) {
        if (st->request_query.chunks().empty()) return;
        gather(st->request_query);
    } else {
        ecs::QueryDesc d;
        d.all = {ecs::type_id<TweenRequest>()};
        d.include_disabled = true;
        ecs::Query q(w, d);
        gather(q);
    }
    if (rows.empty()) return;
    for (const ecs::Entity e : rows) w.destroy(e);
    const std::uint64_t n = rows.size();
    std::uint64_t was = g_recorded.load(std::memory_order_relaxed);
    while (!g_recorded.compare_exchange_weak(was, was > n ? was - n : 0, std::memory_order_relaxed)) {}
    for (const TweenRequest& r : reqs) apply_request(w, r);
}

}  // namespace detail

using namespace detail;

Handle move(ecs::CommandBuffer& cmd, const ecs::World& world, ecs::Entity e, schema::Vec3 to, const Spec& spec) {
    return record_vec(cmd, world, e, to, spec, RequestOp::Move, Lane::Position);
}
Handle scale(ecs::CommandBuffer& cmd, const ecs::World& world, ecs::Entity e, schema::Vec3 to, const Spec& spec) {
    return record_vec(cmd, world, e, to, spec, RequestOp::Scale, Lane::Scale);
}
Handle rotate_euler(ecs::CommandBuffer& cmd, const ecs::World& world, ecs::Entity e, schema::Vec3 degrees, const Spec& spec) {
    return record_vec(cmd, world, e, degrees, spec, RequestOp::RotateEuler, Lane::Rotation);
}
Handle rotate(ecs::CommandBuffer& cmd, const ecs::World& world, ecs::Entity e, schema::Quat to, const Spec& spec) {
    if (!spec_ok(spec, true)) return {};
    TweenRequest r = from_spec(RequestOp::Rotate, e, spec);
    r.to[0] = static_cast<double>(to.x);
    r.to[1] = static_cast<double>(to.y);
    r.to[2] = static_cast<double>(to.z);
    r.to[3] = static_cast<double>(to.w);
    if (!finite(r.to, 4)) { fail("the target rotation is not finite"); return {}; }
    return record_start(cmd, world, r, Lane::Rotation);
}
Handle field(ecs::CommandBuffer& cmd, const ecs::World& world, ecs::Entity e, const FieldBinding& binding, Value to, const Spec& spec) {
    if (!spec_ok(spec, false)) return {};
    if (!field_kind_tweenable(binding.kind)) { fail("a field of that kind cannot be tweened"); return {}; }
    TweenRequest r = from_spec(RequestOp::Field, e, spec);
    for (int i = 0; i < 4; ++i) r.to[i] = to.v[i];
    if (!finite(r.to, 4)) { fail("the target is not finite"); return {}; }
    r.field_type = binding.type;
    r.field_offset = binding.offset;
    r.field_kind = static_cast<std::uint8_t>(binding.kind);
    r.field_components = binding.components;
    return record_start(cmd, world, r, Lane::Field);
}

Handle enqueue(ecs::World& world, const StartRecord& start) {
    if (start.op > StartOp::Field) { fail("a queued start of an unknown kind"); return {}; }
    const auto op = static_cast<RequestOp>(start.op);
    if (!spec_ok(start.spec, op != RequestOp::Field)) return {};
    if (!world.alive(start.entity)) { fail("a queued start names an entity that is not alive"); return {}; }
    TweenRequest r = from_spec(op, start.entity, start.spec);
    for (int i = 0; i < 4; ++i) r.to[i] = start.to.v[i];
    if (!finite(r.to, 4)) { fail("the target is not finite"); return {}; }
    if (op == RequestOp::Field) {
        if (!field_kind_tweenable(start.binding.kind)) { fail("a field of that kind cannot be tweened"); return {}; }
        r.field_type = start.binding.type;
        r.field_offset = start.binding.offset;
        r.field_kind = static_cast<std::uint8_t>(start.binding.kind);
        r.field_components = start.binding.components;
    }
    r.serial = request_serial(world.tick(), r, "tween-queue");
    push_queue(world, r);
    world.request_playback();
    return make_handle(world, r.entity.id, r.serial, lane_of(op));
}

void drain(ecs::World& world) { drain_queue(world); }

void control(ecs::CommandBuffer& cmd, Handle h, Control c, double argument) {
    if (!h.valid()) return;
    TweenRequest r;
    r.op = static_cast<std::uint8_t>(RequestOp::Control);
    r.entity.id = h.owner;
    r.serial = h.serial;
    r.lane = static_cast<std::uint8_t>(h.lane);
    r.world_epoch = h.world_epoch;
    r.world_slot = h.world_slot;
    r.control = static_cast<std::uint8_t>(c);
    r.argument = argument;
    put(cmd, r);
}

void control_all(ecs::CommandBuffer& cmd, Filter filter, Control c, double argument) {
    TweenRequest r;
    r.op = static_cast<std::uint8_t>(RequestOp::ControlAll);
    r.target = filter.value;
    r.filter = static_cast<std::uint8_t>(filter.by);
    r.control = static_cast<std::uint8_t>(c);
    r.argument = argument;
    put(cmd, r);
}

void watch(ecs::CommandBuffer& cmd, Handle h) {
    if (!h.valid()) return;
    TweenRequest r;
    r.op = static_cast<std::uint8_t>(RequestOp::Watch);
    r.entity.id = h.owner;
    r.serial = h.serial;
    r.lane = static_cast<std::uint8_t>(h.lane);
    r.world_epoch = h.world_epoch;
    r.world_slot = h.world_slot;
    put(cmd, r);
}

void retarget(ecs::CommandBuffer& cmd, Handle h, schema::Vec3 new_to, bool restart_clock) {
    if (!h.valid()) return;
    TweenRequest r;
    r.op = static_cast<std::uint8_t>(RequestOp::Retarget);
    r.entity.id = h.owner;
    r.serial = h.serial;
    r.lane = static_cast<std::uint8_t>(h.lane);
    r.world_epoch = h.world_epoch;
    r.world_slot = h.world_slot;
    r.control = kRetargetVec3;
    r.flags = restart_clock ? kRequestRestartClock : 0;
    r.to[0] = static_cast<double>(new_to.x);
    r.to[1] = static_cast<double>(new_to.y);
    r.to[2] = static_cast<double>(new_to.z);
    put(cmd, r);
}

void retarget(ecs::CommandBuffer& cmd, Handle h, schema::Quat new_to, bool restart_clock) {
    if (!h.valid()) return;
    TweenRequest r;
    r.op = static_cast<std::uint8_t>(RequestOp::Retarget);
    r.entity.id = h.owner;
    r.serial = h.serial;
    r.lane = static_cast<std::uint8_t>(h.lane);
    r.world_epoch = h.world_epoch;
    r.world_slot = h.world_slot;
    r.control = kRetargetQuat;
    r.flags = restart_clock ? kRequestRestartClock : 0;
    r.to[0] = static_cast<double>(new_to.x);
    r.to[1] = static_cast<double>(new_to.y);
    r.to[2] = static_cast<double>(new_to.z);
    r.to[3] = static_cast<double>(new_to.w);
    put(cmd, r);
}

void retarget(ecs::CommandBuffer& cmd, Handle h, Value new_to, bool restart_clock) {
    if (!h.valid()) return;
    TweenRequest r;
    r.op = static_cast<std::uint8_t>(RequestOp::Retarget);
    r.entity.id = h.owner;
    r.serial = h.serial;
    r.lane = static_cast<std::uint8_t>(h.lane);
    r.world_epoch = h.world_epoch;
    r.world_slot = h.world_slot;
    r.control = kRetargetValue;
    r.flags = restart_clock ? kRequestRestartClock : 0;
    for (int i = 0; i < 4; ++i) r.to[i] = new_to.v[i];
    put(cmd, r);
}

}  // namespace jage::tween
