// The simulation tier's systems: the transform, field, world-space and events kernels, chunk systems of the Predicted group.
#include <algorithm>
#include <array>
#include <bit>
#include <mutex>

#include "internal.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/scene/components.hpp"
#include "jage/scripting/abi.h"

#if defined(__clang__)
#pragma STDC FP_CONTRACT OFF
#pragma clang fp contract(off)
#elif defined(_MSC_VER)
#pragma fp_contract(off)
#else
#pragma STDC FP_CONTRACT OFF
#endif

JAGE_SYSTEM("tween.drain", "tween") {
    s.group(jage::schema::SystemGroup::Predicted).order(-895)
        .doc("drains queued managed tween starts into ECS tracks before the lane kernels run; skipped when no managed queue has pending records");
}
JAGE_SYSTEM("tween.transform", "tween") {
    s.group(jage::schema::SystemGroup::Predicted).order(-890)
        .writes<jage::tween::TweenPosition, jage::tween::TweenRotation, jage::tween::TweenScale, jage::tween::TweenChannels,
                jage::tween::TweenPositionSpec, jage::tween::TweenRotationSpec, jage::tween::TweenScaleSpec, jage::tween::TweenChannelSpecs,
                jage::scene::Transform, jage::scene::WorldPosition, jage::tween::TweenEvents>()
        .reads<jage::ecs::Parent, jage::scene::SceneOrigin, jage::scene::WorldSpaceConfig>()
        .doc("steps local-space position, rotation, scale and disjoint-axis channel tracks on the fixed step and writes the same row's Transform, and a root's WorldPosition with it; reads only the hot clock while a forward play stays inside its loop, leaving cold spec columns untouched; records events only for watched tracks (ordered world list) or tracks opted into TweenEvents, and sweeps ended tracks and specs every eighth step");
}
JAGE_SYSTEM("tween.fields", "tween") {
    s.group(jage::schema::SystemGroup::Predicted).order(-889)
        .writes<jage::tween::TweenFields, jage::tween::TweenFieldSpecs, jage::scene::WorldPosition, jage::tween::TweenEvents>()
        .reads<jage::ecs::Parent, jage::scene::SceneOrigin, jage::scene::WorldSpaceConfig>()
        .doc("steps the tracks on reflected component fields and writes the same row's components, leaving TweenFieldSpecs untouched while forward clocks stay inside their loop, recording events only for watched or TweenEvents-opted tracks, and removing both on sweep; its write set adds every component type with a tweenable field when it attaches");
}
JAGE_SYSTEM("tween.world", "tween") {
    s.group(jage::schema::SystemGroup::Predicted).order(-888)
        .reads<jage::ecs::Parent, jage::scene::SceneOrigin, jage::scene::WorldSpaceConfig, jage::tween::TweenWorldSpace, jage::tween::TweenWorldDriver>()
        .writes<jage::tween::TweenPosition, jage::tween::TweenRotation, jage::tween::TweenScale, jage::tween::TweenChannels,
                jage::tween::TweenPositionSpec, jage::tween::TweenRotationSpec, jage::tween::TweenScaleSpec, jage::tween::TweenChannelSpecs,
                jage::scene::Transform, jage::scene::WorldPosition, jage::tween::TweenEvents>()
        .doc("steps world-space transform tracks top-down along Parent after tween.transform so each child resolves against its parent's current-step transform; holds no chunk when no world-space track exists");
}
JAGE_SYSTEM("tween.delays", "tween") {
    s.group(jage::schema::SystemGroup::Predicted).order(-887).writes<jage::tween::TweenDelays>()
        .doc("steps standalone delayed calls stored on the settings entity; holds no chunk when no delay exists");
}
JAGE_SYSTEM("tween.events", "tween") {
    s.group(jage::schema::SystemGroup::Predicted).order(-880).reads<jage::tween::TweenEvents>()
        .doc("removes TweenEvents from entities without tracks once their records are stale; its query holds rows only after their last track went");
}
JAGE_SYSTEM("tween.dispatch", "tween") {
    s.group(jage::schema::SystemGroup::Predicted).order(-879)
        .doc("delivers this step's watched tween events to the managed runtime in one batch when managed callbacks or awaits are active; skipped during resimulation");
}
JAGE_SYSTEM("tween.present.frame", "tween") {
    s.group(jage::schema::SystemGroup::Presentation).order(0)
        .doc("drains queued stage tweens and advances Frame-point presentation rows once per frame; skipped when no stage rows exist");
}
JAGE_SYSTEM("tween.present.late", "tween") {
    s.group(jage::schema::SystemGroup::Presentation).order(100)
        .doc("drains queued stage tweens and advances Late-point presentation rows once per frame after LateUpdate; skipped when no stage rows exist");
}

namespace jage::tween::detail {
namespace {

struct Entry {
    std::uint64_t world = 0;
    State* state = nullptr;
};
// never destroyed: a World that outlives the statics of this file still calls on_world_destroyed
std::mutex& registry_mutex() {
    static auto* m = new std::mutex();
    return *m;
}
std::vector<Entry>& registry() {
    static auto* r = new std::vector<Entry>();
    return *r;
}
std::atomic<std::uint64_t> g_generation{1};

struct Cache {
    std::uint64_t generation = 0, world = 0;
    State* state = nullptr;
};
constinit thread_local Cache t_cache;

// Per-world event fallback for worlds without an attached Simulation.
struct LooseEvents {
    std::uint64_t world = 0;
    std::vector<EventEntry> events;
};
std::mutex& loose_events_mutex() {
    static auto* m = new std::mutex();
    return *m;
}
std::vector<LooseEvents>& loose_events() {
    static auto* v = new std::vector<LooseEvents>();
    return *v;
}
std::atomic<std::uint64_t> g_loose_events{0};

ecs::QueryDesc desc_all_tracks() {
    ecs::QueryDesc d;
    d.any = {ecs::type_id<TweenPosition>(), ecs::type_id<TweenRotation>(), ecs::type_id<TweenScale>(), ecs::type_id<TweenChannels>(), ecs::type_id<TweenFields>(), ecs::type_id<TweenDelays>()};
    d.include_disabled = true;
    return d;
}

ecs::QueryDesc desc_all(std::initializer_list<ecs::TypeId> all, bool include_disabled) {
    ecs::QueryDesc d;
    d.all = all;
    d.include_disabled = include_disabled;
    return d;
}
ecs::QueryDesc desc_transform() {
    ecs::QueryDesc d;
    d.any = {ecs::type_id<TweenPosition>(), ecs::type_id<TweenRotation>(), ecs::type_id<TweenScale>(), ecs::type_id<TweenChannels>(),
             ecs::type_id<TweenPositionSpec>(), ecs::type_id<TweenRotationSpec>(), ecs::type_id<TweenScaleSpec>(), ecs::type_id<TweenChannelSpecs>()};
    d.include_disabled = true;
    return d;
}
ecs::QueryDesc desc_fields() {
    ecs::QueryDesc d;
    d.any = {ecs::type_id<TweenFields>(), ecs::type_id<TweenFieldSpecs>()};
    d.include_disabled = true;
    return d;
}
ecs::QueryDesc desc_events() {
    ecs::QueryDesc d;
    d.all = {ecs::type_id<TweenEvents>()};
    d.absent = {ecs::type_id<TweenPosition>(), ecs::type_id<TweenRotation>(), ecs::type_id<TweenScale>(), ecs::type_id<TweenChannels>(), ecs::type_id<TweenFields>()};
    d.include_disabled = true;
    return d;
}

constexpr std::uint32_t kLaneCount = 4;
void emit_parity(State& st, std::uint32_t p) {
    static constexpr std::string_view kNames[kLaneCount] = {"tween-position-rows", "tween-rotation-rows", "tween-scale-rows", "tween-field-rows"};
    std::int64_t rows[kLaneCount] = {}, done = 0, removed = 0;
    const std::uint32_t used = st.slots_used.load(std::memory_order_relaxed);
    for (std::uint32_t i = 0; i < used; ++i) {
        State::CounterSlot& s = st.counters[i];
        for (std::uint32_t l = 0; l < kLaneCount; ++l) rows[l] += s.rows[p][l].exchange(0, std::memory_order_relaxed);
        done += s.completions[p].exchange(0, std::memory_order_relaxed);
        removed += s.removals[p].exchange(0, std::memory_order_relaxed);
    }
    for (std::uint32_t l = 0; l < kLaneCount; ++l) core::counter(kNames[l], "tween", rows[l]);
    core::counter("tween-completions", "tween", done);
    core::counter("tween-removals", "tween", removed);
}

// The first kernel call of a step emits the step before; counts never merge across steps.
void emit_counters(State& st, const ecs::World& w) {
    const std::uint32_t tick = w.tick();
    const std::uint64_t key = ((w.restores() + 1u) << 32) | tick;
    if (st.emit_done.load(std::memory_order_acquire) == key) return;
    if (st.emit_claimed.exchange(key, std::memory_order_acq_rel) == key) {
        while (st.emit_done.load(std::memory_order_acquire) != key) {}
        return;
    }
    const std::uint32_t old = (tick - 1u) & 1u, cur = tick & 1u;
    if (st.counted_tick[old].load(std::memory_order_relaxed) == tick - 1u) emit_parity(st, old);
    if (st.counted_tick[cur].load(std::memory_order_relaxed) != tick) emit_parity(st, cur);
    st.counted_tick[cur].store(tick, std::memory_order_relaxed);
    core::counter("tween-starts", "tween", st.starts.exchange(0, std::memory_order_relaxed));
    st.emit_done.store(key, std::memory_order_release);
}

// The rows of a chunk whose enable bit for `type` is on and whose entity is enabled, one word at a time; false when none.
struct LaneBits {
    const std::uint64_t* bits = nullptr;
    const std::uint64_t* entities = nullptr;
    std::uint32_t words = 0, count = 0;
    [[nodiscard]] std::uint64_t word(std::uint32_t w) const noexcept {
        std::uint64_t m = bits[w] & entities[w];
        const std::uint32_t tail = count - w * 64;
        if (tail < 64) m &= (std::uint64_t{1} << tail) - 1;
        return m;
    }
    [[nodiscard]] std::uint64_t off_word(std::uint32_t w) const noexcept {
        std::uint64_t m = ~bits[w];
        const std::uint32_t tail = count - w * 64;
        if (tail < 64) m &= (std::uint64_t{1} << tail) - 1;
        return m;
    }
};
bool lane_bits(const ecs::ChunkView& v, ecs::TypeId type, LaneBits& out) noexcept {
    const ecs::Archetype& a = *v.archetype;
    const int ci = a.column_index(type);
    if (ci < 0) return false;
    const std::int32_t slot = a.columns()[static_cast<std::size_t>(ci)].enable_slot;
    if (slot < 0) return false;
    out.bits = a.component_bits(v.chunk_index, static_cast<std::uint32_t>(slot));
    out.entities = a.entity_bits(v.chunk_index);
    out.count = v.count;
    out.words = (v.count + 63) / 64;
    return true;
}
bool any_on(const LaneBits& b) noexcept {
    std::uint64_t any = 0;
    for (std::uint32_t w = 0; w < b.words; ++w) any |= b.word(w);
    return any != 0;
}

void count_removed(State& st, std::uint32_t tick, std::int64_t removed) {
    if (removed != 0) st.slot().removals[tick & 1u].fetch_add(removed, std::memory_order_relaxed);
}

void record(TweenEvents* ev, std::uint32_t row, std::uint32_t tick, std::uint32_t serial, Lane lane, std::uint8_t slot, TweenEventKind kind, std::int32_t loop) noexcept {
    if (ev != nullptr) append_event(ev[row], tick, serial, lane, slot, kind, loop);
}

void emit_row(const ecs::World& w, ecs::ChunkView& v, State& st, TweenEvents*& ev, std::uint32_t row, std::uint32_t tick, std::uint32_t serial,
              Lane lane, std::uint8_t slot, TweenEventKind kind, std::int32_t loop, bool want_list, bool want_comp) {
    if (want_list && !st.suppressing_list_events()) {
        const ecs::Entity e = v.entities()[row];
        EventEntry rec;
        rec.step = tick;
        rec.entity = e;
        rec.handle = make_handle(w, e.id(), serial, lane);
        rec.lane = lane;
        rec.slot = slot;
        rec.kind = kind;
        rec.loop = loop;
        st.push_worker_event(rec);
    }
    if (want_comp) {
        if (ev == nullptr) ev = static_cast<TweenEvents*>(v.column(ecs::type_id<TweenEvents>()));
        record(ev, row, tick, serial, lane, slot, kind, loop);
    }
}

void write_lane_full(scene::Transform& t, TweenPosition& k, Sample p) noexcept { t.position = vec_at(k.clock, k.from, k.to, p); }
void write_lane_full(scene::Transform& t, TweenScale& k, Sample p) noexcept { t.scale = vec_at(k.clock, k.from, k.to, p); }
void write_lane_full(scene::Transform& t, TweenRotation& k, Sample p) noexcept { t.rotation = rotation_at(k, p); }
void write_lane(scene::Transform& t, TweenPosition& k, Sample p) noexcept { write_vec_masked(t.position, vec_at(k.clock, k.from, k.to, p), k.clock.axis_mask); }
void write_lane(scene::Transform& t, TweenScale& k, Sample p) noexcept { write_vec_masked(t.scale, vec_at(k.clock, k.from, k.to, p), k.clock.axis_mask); }
void write_lane(scene::Transform& t, TweenRotation& k, Sample p) noexcept {
    if (k.clock.axis_mask == kAxisXYZ || (k.clock.flags & kFlagEuler) == 0) [[likely]] { t.rotation = rotation_at(k, p); return; }
    write_rot_local(t, k.clock, k.from, k.to, k.axis, k.angle, p);
}
void write_end(scene::Transform& t, TweenPosition& k, std::int64_t n) noexcept { write_vec_masked(t.position, vec_end(k.clock, k.from, k.to, n), k.clock.axis_mask); }
void write_end(scene::Transform& t, TweenScale& k, std::int64_t n) noexcept { write_vec_masked(t.scale, vec_end(k.clock, k.from, k.to, n), k.clock.axis_mask); }
void write_end(scene::Transform& t, TweenRotation& k, std::int64_t n) noexcept {
    if (k.clock.axis_mask == kAxisXYZ || (k.clock.flags & kFlagEuler) == 0) [[likely]] { t.rotation = rotation_end(k, n); return; }
    write_rot_local_end(t, k.clock, k.from, k.to, k.axis, k.angle, n);
}

void write_channel_local(scene::Transform& t, const TweenChannelTrack& k, Sample p) noexcept {
    const auto lane = static_cast<Lane>(k.lane);
    if (lane == Lane::Position) write_vec_masked(t.position, vec_at(k.clock, {k.from.x, k.from.y, k.from.z}, {k.to.x, k.to.y, k.to.z}, p), k.clock.axis_mask);
    else if (lane == Lane::Scale) write_vec_masked(t.scale, vec_at(k.clock, {k.from.x, k.from.y, k.from.z}, {k.to.x, k.to.y, k.to.z}, p), k.clock.axis_mask);
    else write_rot_local(t, k.clock, k.from, k.to, k.axis, k.angle, p);
}
void write_channel_local_end(scene::Transform& t, const TweenChannelTrack& k, std::int64_t n) noexcept {
    const auto lane = static_cast<Lane>(k.lane);
    if (lane == Lane::Position) write_vec_masked(t.position, vec_end(k.clock, {k.from.x, k.from.y, k.from.z}, {k.to.x, k.to.y, k.to.z}, n), k.clock.axis_mask);
    else if (lane == Lane::Scale) write_vec_masked(t.scale, vec_end(k.clock, {k.from.x, k.from.y, k.from.z}, {k.to.x, k.to.y, k.to.z}, n), k.clock.axis_mask);
    else write_rot_local_end(t, k.clock, k.from, k.to, k.axis, k.angle, n);
}

void write_lane_world(const ParentWorld& pw, scene::Transform& t, const TweenPosition& k, Sample p) noexcept { write_pos_world(pw, t, k.clock, vec_at(k.clock, k.from, k.to, p)); }
void write_lane_world(const ParentWorld& pw, scene::Transform& t, const TweenScale& k, Sample p) noexcept { write_scale_world(pw, t, k.clock, vec_at(k.clock, k.from, k.to, p)); }
void write_lane_world(const ParentWorld& pw, scene::Transform& t, const TweenRotation& k, Sample p) noexcept { write_rot_world(pw, t, k.clock, k.from, k.to, k.axis, k.angle, p); }
void write_end_world(const ParentWorld& pw, scene::Transform& t, const TweenPosition& k, std::int64_t n) noexcept { write_pos_world(pw, t, k.clock, vec_end(k.clock, k.from, k.to, n)); }
void write_end_world(const ParentWorld& pw, scene::Transform& t, const TweenScale& k, std::int64_t n) noexcept { write_scale_world(pw, t, k.clock, vec_end(k.clock, k.from, k.to, n)); }
void write_end_world(const ParentWorld& pw, scene::Transform& t, const TweenRotation& k, std::int64_t n) noexcept { write_rot_world_end(pw, t, k.clock, k.from, k.to, k.axis, k.angle, n); }

void write_channel_world(const ParentWorld& pw, scene::Transform& t, const TweenChannelTrack& k, Sample p) noexcept {
    const auto lane = static_cast<Lane>(k.lane);
    if (lane == Lane::Position) write_pos_world(pw, t, k.clock, vec_at(k.clock, {k.from.x, k.from.y, k.from.z}, {k.to.x, k.to.y, k.to.z}, p));
    else if (lane == Lane::Scale) write_scale_world(pw, t, k.clock, vec_at(k.clock, {k.from.x, k.from.y, k.from.z}, {k.to.x, k.to.y, k.to.z}, p));
    else write_rot_world(pw, t, k.clock, k.from, k.to, k.axis, k.angle, p);
}
void write_channel_world_end(const ParentWorld& pw, scene::Transform& t, const TweenChannelTrack& k, std::int64_t n) noexcept {
    const auto lane = static_cast<Lane>(k.lane);
    if (lane == Lane::Position) write_pos_world(pw, t, k.clock, vec_end(k.clock, {k.from.x, k.from.y, k.from.z}, {k.to.x, k.to.y, k.to.z}, n));
    else if (lane == Lane::Scale) write_scale_world(pw, t, k.clock, vec_end(k.clock, {k.from.x, k.from.y, k.from.z}, {k.to.x, k.to.y, k.to.z}, n));
    else write_rot_world_end(pw, t, k.clock, k.from, k.to, k.axis, k.angle, n);
}

inline constexpr std::uint8_t kChanDelays = kChanHasLoopDelay | kChanHasEndDelay | kChanHoldingLoop | kChanHoldingEnd;

// Every eighth step: the rows whose track is off, not paused and past its keep window lose both track and cold spec.
template <typename Track>
std::int64_t sweep_lane(ecs::World& w, ecs::ChunkView& v, const LaneBits& b, const Track* k, std::uint32_t tick) {
    using Cold = typename SpecOf<Track>::type;
    const std::span<const ecs::Entity> ents = v.entities();
    const Cold* cold = nullptr;
    bool cold_checked = false;
    std::int64_t removed = 0;
    for (std::uint32_t wd = 0; wd < b.words; ++wd) {
        std::uint64_t m = b.off_word(wd);
        if (m == 0) continue;
        if (!cold_checked) {
            cold_checked = true;
            cold = static_cast<const Cold*>(v.column_read(ecs::type_id<Cold>()));
        }
        while (m != 0) {
            const std::uint32_t r = wd * 64 + static_cast<std::uint32_t>(std::countr_zero(m));
            m &= m - 1;
            const bool past = cold == nullptr || tick - cold[r].spec.off_since >= cold[r].spec.keep;
            if ((k[r].clock.flags & kFlagPaused) != 0 || !past) continue;
            w.commands().remove(ents[r], ecs::type_id<Track>());
            if (cold != nullptr) w.commands().remove(ents[r], ecs::type_id<Cold>());
            ++removed;
        }
    }
    return removed;
}

template <typename MultiTrack, typename MultiCold>
std::int64_t sweep_multi(ecs::World& w, ecs::ChunkView& v, const LaneBits& b, const MultiTrack* k, std::uint32_t tick) {
    const std::span<const ecs::Entity> ents = v.entities();
    const MultiCold* cold = nullptr;
    bool cold_checked = false;
    std::int64_t removed = 0;
    for (std::uint32_t wd = 0; wd < b.words; ++wd) {
        std::uint64_t m = b.off_word(wd);
        if (m == 0) continue;
        if (!cold_checked) {
            cold_checked = true;
            cold = static_cast<const MultiCold*>(v.column_read(ecs::type_id<MultiCold>()));
        }
        while (m != 0) {
            const std::uint32_t r = wd * 64 + static_cast<std::uint32_t>(std::countr_zero(m));
            m &= m - 1;
            bool removable = true;
            for (std::size_t i = 0; i < k[r].tracks.size(); ++i) {
                const auto& t = k[r].tracks[i];
                const bool past = cold == nullptr || i >= cold[r].specs.size() || tick - cold[r].specs[i].off_since >= cold[r].specs[i].keep;
                removable = removable && (t.clock.flags & (kFlagPaused | kFlagActive)) == 0 && past;
            }
            if (!removable) continue;
            w.commands().remove(ents[r], ecs::type_id<MultiTrack>());
            if (cold != nullptr) w.commands().remove(ents[r], ecs::type_id<MultiCold>());
            ++removed;
        }
    }
    return removed;
}

#if defined(__clang__) || defined(__GNUC__)
#define JAGE_TWEEN_NOINLINE __attribute__((noinline))
#elif defined(_MSC_VER)
#define JAGE_TWEEN_NOINLINE __declspec(noinline)
#else
#define JAGE_TWEEN_NOINLINE
#endif

// Slow path for a local transform track row that left `inside_loop`: unwatched tracks without loop/end delays skip cold reads on loop boundaries.
template <typename Track>
JAGE_TWEEN_NOINLINE bool step_lane_slow(const ecs::World& w, ecs::ChunkView& v, State& st, Lane lane, std::uint32_t r, std::uint32_t tick, Track& k, scene::Transform& tr,
                                        const typename SpecOf<Track>::type*& cold_r, typename SpecOf<Track>::type*& cold_w, TweenEvents*& ev) {
    using Cold = typename SpecOf<Track>::type;
    if ((k.clock.channel_flags & kChanWorld) != 0) return false;
    const std::uint8_t flags = k.clock.flags;
    const bool want_list = (flags & kFlagWatched) != 0;
    const bool want_comp = (flags & kFlagRecordEvents) != 0;
    const bool want_ev = want_list || want_comp;
    if (k.clock.step_hz != st.base_hz) {
        if (cold_r == nullptr) cold_r = static_cast<const Cold*>(v.column_read(ecs::type_id<Cold>()));
        if (cold_r == nullptr) {
            (void)v.set_component_enabled(r, ecs::type_id<Track>(), false);
            if (want_ev) emit_row(w, v, st, ev, r, tick, 0, lane, 0, TweenEventKind::Killed, 0, want_list, want_comp);
            return false;
        }
        refresh_step(k.clock, cold_r[r].spec, st.base_hz);
    }
    if (k.clock.axis_mask != kAxisXYZ && inside_loop(k.clock, st.base_hz)) {
        write_lane(tr, k, point_inside(st.tables, k.clock));
        return false;
    }
    Advance ad;
    if ((k.clock.channel_flags & kChanDelays) != 0) {
        if (cold_r == nullptr) cold_r = static_cast<const Cold*>(v.column_read(ecs::type_id<Cold>()));
        ad = cold_r != nullptr ? advance_with_delays(k.clock, cold_r[r].spec, st.base_hz) : advance(k.clock);
    } else {
        ad = advance(k.clock);
    }
    auto serial = [&]() -> std::uint32_t {
        if (cold_w != nullptr) return cold_w[r].spec.serial;
        if (cold_r == nullptr) cold_r = static_cast<const Cold*>(v.column_read(ecs::type_id<Cold>()));
        return cold_r != nullptr ? cold_r[r].spec.serial : 0;
    };
    auto write_off = [&]() {
        if (cold_w == nullptr) cold_w = static_cast<Cold*>(v.column(ecs::type_id<Cold>()));
        if (cold_w != nullptr) cold_w[r].spec.off_since = tick;
    };
    if (want_ev) {
        if (ad.started) emit_row(w, v, st, ev, r, tick, serial(), lane, 0, TweenEventKind::Started, 0, want_list, want_comp);
        if (ad.loop_done) emit_row(w, v, st, ev, r, tick, serial(), lane, 0, TweenEventKind::LoopDone, ad.loop, want_list, want_comp);
    }
    if (ad.completed) {
        write_end(tr, k, ad.end_loop > 0 ? ad.end_loop : end_loops(k.clock, k.clock.phase));
        write_off();
        (void)v.set_component_enabled(r, ecs::type_id<Track>(), false);
        if (want_ev) emit_row(w, v, st, ev, r, tick, serial(), lane, 0, TweenEventKind::Completed, 0, want_list, want_comp);
        return true;
    }
    if (ad.write_end) write_end(tr, k, ad.end_loop > 0 ? ad.end_loop : end_loops(k.clock, k.clock.phase));
    else if (ad.write) write_lane(tr, k, point_at(st.tables, k.clock, k.clock.phase));
    if (ad.rewound) {
        k.clock.flags = static_cast<std::uint8_t>(k.clock.flags | kFlagPaused);
        write_off();
        (void)v.set_component_enabled(r, ecs::type_id<Track>(), false);
        if (want_ev) emit_row(w, v, st, ev, r, tick, serial(), lane, 0, TweenEventKind::Rewound, 0, want_list, want_comp);
    }
    return false;
}

template <typename Track>
JAGE_TWEEN_NOINLINE void kill_unmovable(ecs::World& w, ecs::ChunkView& v, State& st, Lane lane, const LaneBits& b, Track* tracks, std::uint32_t tick, TweenEvents*& ev) {
    using Cold = typename SpecOf<Track>::type;
    auto* cs = static_cast<Cold*>(v.column(ecs::type_id<Cold>()));
    for (std::uint32_t wd = 0; wd < b.words; ++wd) {
        std::uint64_t m = b.word(wd);
        while (m != 0) {
            const std::uint32_t r = wd * 64 + static_cast<std::uint32_t>(std::countr_zero(m));
            m &= m - 1;
            const std::uint8_t flags = tracks[r].clock.flags;
            const std::uint32_t serial = cs != nullptr ? cs[r].spec.serial : 0;
            if (cs != nullptr) cs[r].spec.off_since = tick;
            (void)v.set_component_enabled(r, ecs::type_id<Track>(), false);
            if ((flags & (kFlagWatched | kFlagRecordEvents)) != 0)
                emit_row(w, v, st, ev, r, tick, serial, lane, 0, TweenEventKind::Killed, 0, (flags & kFlagWatched) != 0, (flags & kFlagRecordEvents) != 0);
        }
    }
    if (tick % kSweepEvery == 0) count_removed(st, tick, sweep_lane<Track>(w, v, b, tracks, tick));
}

template <typename Cold>
JAGE_TWEEN_NOINLINE std::int64_t remove_orphan_spec(ecs::World& w, ecs::ChunkView& v) {
    for (const ecs::Entity e : v.entities()) w.commands().remove(e, ecs::type_id<Cold>());
    return static_cast<std::int64_t>(v.count);
}

template <typename Track>
void run_lane(ecs::World& w, ecs::ChunkView& v, State& st, Lane lane, bool& tr_checked, scene::Transform*& tr, TweenEvents*& ev,
              std::int64_t& lane_rows, std::int64_t& lane_done, std::int64_t& lane_removed) {
    using Cold = typename SpecOf<Track>::type;
    LaneBits b;
    if (!lane_bits(v, ecs::type_id<Track>(), b)) {
        if (v.archetype->column_index(ecs::type_id<Cold>()) >= 0) [[unlikely]] lane_removed += remove_orphan_spec<Cold>(w, v);
        return;
    }
    const std::uint32_t tick = w.tick();
    if (!any_on(b)) {
        if (tick % kSweepEvery == 0) lane_removed += sweep_lane<Track>(w, v, b, v.get_read<Track>().data(), tick);
        return;
    }
    Track* tracks = v.get<Track>().data();
    if (!tr_checked) {
        tr_checked = true;
        tr = static_cast<scene::Transform*>(v.column(ecs::type_id<scene::Transform>()));
    }
    if (tr == nullptr) {
        kill_unmovable<Track>(w, v, st, lane, b, tracks, tick, ev);
        return;
    }
    const Cold* cold_r = nullptr;
    Cold* cold_w = nullptr;
    const std::uint32_t base_hz = st.base_hz;
    const EaseTable* tables = st.tables;
    std::int64_t rows = 0, done = 0;
    for (std::uint32_t wd = 0; wd < b.words; ++wd) {
        std::uint64_t m = b.word(wd);
        while (m != 0) {
            const std::uint32_t r = wd * 64 + static_cast<std::uint32_t>(std::countr_zero(m));
            m &= m - 1;
            Track& k = tracks[r];
            if (k.clock.axis_mask == kAxisXYZ && inside_loop(k.clock, base_hz)) [[likely]] {
                ++rows;
                write_lane_full(tr[r], k, point_inside(tables, k.clock));
                continue;
            }
            if ((k.clock.channel_flags & kChanWorld) != 0) continue;
            ++rows;
            if (step_lane_slow<Track>(w, v, st, lane, r, tick, k, tr[r], cold_r, cold_w, ev)) ++done;
        }
    }
    lane_rows += rows;
    lane_done += done;
    if (tick % kSweepEvery == 0) lane_removed += sweep_lane<Track>(w, v, b, tracks, tick);
}

JAGE_TWEEN_NOINLINE bool step_channel_slow(const ecs::World& w, ecs::ChunkView& v, State& st, std::uint32_t r, std::size_t i, std::uint8_t slot, std::uint32_t tick,
                                           TweenChannelTrack& k, scene::Transform& tr, const TweenChannelSpecs*& cold_r, TweenChannelSpecs*& cold_w, TweenEvents*& ev,
                                           std::int64_t& done) {
    const auto lane = static_cast<Lane>(k.lane);
    const std::uint8_t flags = k.clock.flags;
    const bool want_list = (flags & kFlagWatched) != 0;
    const bool want_comp = (flags & kFlagRecordEvents) != 0;
    const bool want_ev = want_list || want_comp;
    if (k.clock.step_hz != st.base_hz) {
        if (cold_r == nullptr) cold_r = static_cast<const TweenChannelSpecs*>(v.column_read(ecs::type_id<TweenChannelSpecs>()));
        if (cold_r == nullptr || i >= cold_r[r].specs.size()) {
            k.clock.flags = static_cast<std::uint8_t>(k.clock.flags & ~kFlagActive);
            if (want_ev) emit_row(w, v, st, ev, r, tick, 0, lane, slot, TweenEventKind::Killed, 0, want_list, want_comp);
            return false;
        }
        refresh_step(k.clock, cold_r[r].specs[i], st.base_hz);
    }
    Advance ad;
    if ((k.clock.channel_flags & kChanDelays) != 0) {
        if (cold_r == nullptr) cold_r = static_cast<const TweenChannelSpecs*>(v.column_read(ecs::type_id<TweenChannelSpecs>()));
        ad = cold_r != nullptr && i < cold_r[r].specs.size() ? advance_with_delays(k.clock, cold_r[r].specs[i], st.base_hz) : advance(k.clock);
    } else {
        ad = advance(k.clock);
    }
    auto serial = [&]() -> std::uint32_t {
        if (cold_w != nullptr && i < cold_w[r].specs.size()) return cold_w[r].specs[i].serial;
        if (cold_r == nullptr) cold_r = static_cast<const TweenChannelSpecs*>(v.column_read(ecs::type_id<TweenChannelSpecs>()));
        return cold_r != nullptr && i < cold_r[r].specs.size() ? cold_r[r].specs[i].serial : 0;
    };
    auto write_off = [&]() {
        if (cold_w == nullptr) cold_w = static_cast<TweenChannelSpecs*>(v.column(ecs::type_id<TweenChannelSpecs>()));
        if (cold_w != nullptr && i < cold_w[r].specs.size()) cold_w[r].specs[i].off_since = tick;
    };
    if (want_ev) {
        if (ad.started) emit_row(w, v, st, ev, r, tick, serial(), lane, slot, TweenEventKind::Started, 0, want_list, want_comp);
        if (ad.loop_done) emit_row(w, v, st, ev, r, tick, serial(), lane, slot, TweenEventKind::LoopDone, ad.loop, want_list, want_comp);
    }
    if (ad.completed) {
        write_channel_local_end(tr, k, ad.end_loop > 0 ? ad.end_loop : end_loops(k.clock, k.clock.phase));
        k.clock.flags = static_cast<std::uint8_t>(k.clock.flags & ~kFlagActive);
        write_off();
        if (want_ev) emit_row(w, v, st, ev, r, tick, serial(), lane, slot, TweenEventKind::Completed, 0, want_list, want_comp);
        ++done;
        return false;
    }
    if (ad.write_end) write_channel_local_end(tr, k, ad.end_loop > 0 ? ad.end_loop : end_loops(k.clock, k.clock.phase));
    else if (ad.write) write_channel_local(tr, k, point_at(st.tables, k.clock, k.clock.phase));
    if (ad.rewound) {
        k.clock.flags = static_cast<std::uint8_t>(k.clock.flags | kFlagPaused);
        write_off();
        if (want_ev) emit_row(w, v, st, ev, r, tick, serial(), lane, slot, TweenEventKind::Rewound, 0, want_list, want_comp);
        return false;
    }
    return true;
}

JAGE_TWEEN_NOINLINE void run_channels(ecs::World& w, ecs::ChunkView& v, State& st, bool& tr_checked, scene::Transform*& tr, TweenEvents*& ev,
                                      std::int64_t rows[3], std::int64_t& lane_done, std::int64_t& lane_removed) {
    LaneBits b;
    if (!lane_bits(v, ecs::type_id<TweenChannels>(), b)) return;
    const std::uint32_t tick = w.tick();
    if (!any_on(b)) {
        if (tick % kSweepEvery == 0) lane_removed += sweep_multi<TweenChannels, TweenChannelSpecs>(w, v, b, v.get_read<TweenChannels>().data(), tick);
        return;
    }
    TweenChannels* ch = v.get<TweenChannels>().data();
    if (!tr_checked) {
        tr_checked = true;
        tr = static_cast<scene::Transform*>(v.column(ecs::type_id<scene::Transform>()));
    }
    if (tr == nullptr) {
        auto* cs = static_cast<TweenChannelSpecs*>(v.column(ecs::type_id<TweenChannelSpecs>()));
        for (std::uint32_t wd = 0; wd < b.words; ++wd) {
            std::uint64_t m = b.word(wd);
            while (m != 0) {
                const std::uint32_t r = wd * 64 + static_cast<std::uint32_t>(std::countr_zero(m));
                m &= m - 1;
                for (std::size_t i = 0; i < ch[r].tracks.size(); ++i) {
                    TweenChannelTrack& k = ch[r].tracks[i];
                    if ((k.clock.flags & kFlagActive) == 0) continue;
                    const std::uint8_t flags = k.clock.flags;
                    k.clock.flags = static_cast<std::uint8_t>(flags & ~(kFlagActive | kFlagPaused));
                    std::uint32_t serial = 0;
                    if (cs != nullptr && i < cs[r].specs.size()) { cs[r].specs[i].off_since = tick; serial = cs[r].specs[i].serial; }
                    if ((flags & (kFlagWatched | kFlagRecordEvents)) != 0)
                        emit_row(w, v, st, ev, r, tick, serial, static_cast<Lane>(k.lane), static_cast<std::uint8_t>(i + 1), TweenEventKind::Killed, 0,
                                 (flags & kFlagWatched) != 0, (flags & kFlagRecordEvents) != 0);
                }
                (void)v.set_component_enabled(r, ecs::type_id<TweenChannels>(), false);
            }
        }
        if (tick % kSweepEvery == 0) lane_removed += sweep_multi<TweenChannels, TweenChannelSpecs>(w, v, b, ch, tick);
        return;
    }
    const TweenChannelSpecs* cold_r = nullptr;
    TweenChannelSpecs* cold_w = nullptr;
    const std::uint32_t base_hz = st.base_hz;
    const EaseTable* tables = st.tables;
    std::int64_t done = 0;
    for (std::uint32_t wd = 0; wd < b.words; ++wd) {
        std::uint64_t m = b.word(wd);
        while (m != 0) {
            const std::uint32_t r = wd * 64 + static_cast<std::uint32_t>(std::countr_zero(m));
            m &= m - 1;
            TweenChannels& c = ch[r];
            bool running = false;
            for (std::size_t i = 0; i < c.tracks.size(); ++i) {
                TweenChannelTrack& k = c.tracks[i];
                if ((k.clock.flags & kFlagActive) == 0 || (k.clock.flags & kFlagPaused) != 0) continue;
                if ((k.clock.channel_flags & kChanWorld) != 0) { running = true; continue; }
                const std::uint32_t li = k.lane < 3 ? k.lane : 0;
                ++rows[li];
                if (inside_loop(k.clock, base_hz)) [[likely]] {
                    write_channel_local(tr[r], k, point_inside(tables, k.clock));
                    running = true;
                    continue;
                }
                if (step_channel_slow(w, v, st, r, i, static_cast<std::uint8_t>(i + 1), tick, k, tr[r], cold_r, cold_w, ev, done)) running = true;
            }
            if (!running) (void)v.set_component_enabled(r, ecs::type_id<TweenChannels>(), false);
        }
    }
    lane_done += done;
    if (tick % kSweepEvery == 0) lane_removed += sweep_multi<TweenChannels, TweenChannelSpecs>(w, v, b, ch, tick);
}

struct ColumnRef {
    ecs::TypeId type = 0;
    std::uint8_t* base = nullptr;
    std::uint32_t size = 0;
};

// Slow path for a field track that left `inside_loop`: unwatched tracks without loop/end delays skip cold reads on loop boundaries.
JAGE_TWEEN_NOINLINE bool step_field_slow(const ecs::World& w, ecs::ChunkView& v, State& st, std::uint32_t r, std::size_t i, std::uint8_t slot, std::uint32_t tick, TweenFieldTrack& k,
                                         void* comp, const TweenFieldSpecs*& cold_r, TweenFieldSpecs*& cold_w, TweenEvents*& ev, std::int64_t& done) {
    const std::uint8_t flags = k.clock.flags;
    const bool want_list = (flags & kFlagWatched) != 0;
    const bool want_comp = (flags & kFlagRecordEvents) != 0;
    const bool want_ev = want_list || want_comp;
    if (k.clock.step_hz != st.base_hz) {
        if (cold_r == nullptr) cold_r = static_cast<const TweenFieldSpecs*>(v.column_read(ecs::type_id<TweenFieldSpecs>()));
        if (cold_r == nullptr || i >= cold_r[r].specs.size()) {
            k.clock.flags = static_cast<std::uint8_t>(k.clock.flags & ~kFlagActive);
            if (want_ev) emit_row(w, v, st, ev, r, tick, 0, Lane::Field, slot, TweenEventKind::Killed, 0, want_list, want_comp);
            return false;
        }
        refresh_step(k.clock, cold_r[r].specs[i], st.base_hz);
    }
    Advance ad;
    if ((k.clock.channel_flags & kChanDelays) != 0) {
        if (cold_r == nullptr) cold_r = static_cast<const TweenFieldSpecs*>(v.column_read(ecs::type_id<TweenFieldSpecs>()));
        ad = cold_r != nullptr && i < cold_r[r].specs.size() ? advance_with_delays(k.clock, cold_r[r].specs[i], st.base_hz) : advance(k.clock);
    } else {
        ad = advance(k.clock);
    }
    auto serial = [&]() -> std::uint32_t {
        if (cold_w != nullptr && i < cold_w[r].specs.size()) return cold_w[r].specs[i].serial;
        if (cold_r == nullptr) cold_r = static_cast<const TweenFieldSpecs*>(v.column_read(ecs::type_id<TweenFieldSpecs>()));
        return cold_r != nullptr && i < cold_r[r].specs.size() ? cold_r[r].specs[i].serial : 0;
    };
    auto write_off = [&]() {
        if (cold_w == nullptr) cold_w = static_cast<TweenFieldSpecs*>(v.column(ecs::type_id<TweenFieldSpecs>()));
        if (cold_w != nullptr && i < cold_w[r].specs.size()) cold_w[r].specs[i].off_since = tick;
    };
    if (want_ev) {
        if (ad.started) emit_row(w, v, st, ev, r, tick, serial(), Lane::Field, slot, TweenEventKind::Started, 0, want_list, want_comp);
        if (ad.loop_done) emit_row(w, v, st, ev, r, tick, serial(), Lane::Field, slot, TweenEventKind::LoopDone, ad.loop, want_list, want_comp);
    }
    if (ad.completed) {
        field_write_end(comp, k, ad.end_loop > 0 ? ad.end_loop : end_loops(k.clock, k.clock.phase));
        k.clock.flags = static_cast<std::uint8_t>(k.clock.flags & ~kFlagActive);
        write_off();
        if (want_ev) emit_row(w, v, st, ev, r, tick, serial(), Lane::Field, slot, TweenEventKind::Completed, 0, want_list, want_comp);
        ++done;
        return false;
    }
    if (ad.write_end) {
        field_write_end(comp, k, ad.end_loop > 0 ? ad.end_loop : end_loops(k.clock, k.clock.phase));
    } else if (ad.write) {
        const Sample pt = point_at(st.tables, k.clock, k.clock.phase);
        if (!field_write_floats(comp, k, pt)) field_write_at(comp, k, pt);
    }
    if (ad.rewound) {
        k.clock.flags = static_cast<std::uint8_t>(k.clock.flags | kFlagPaused);
        write_off();
        if (want_ev) emit_row(w, v, st, ev, r, tick, serial(), Lane::Field, slot, TweenEventKind::Rewound, 0, want_list, want_comp);
        return false;
    }
    return true;
}

JAGE_TWEEN_NOINLINE void kill_invalid_field(const ecs::World& w, ecs::ChunkView& v, State& st, std::uint32_t r, std::size_t i, std::uint8_t slot, std::uint32_t tick, TweenFieldTrack& k,
                                            TweenFieldSpecs*& cold_w, TweenEvents*& ev) {
    const std::uint8_t flags = k.clock.flags;
    k.clock.flags = static_cast<std::uint8_t>(k.clock.flags & ~kFlagActive);
    if (cold_w == nullptr) cold_w = static_cast<TweenFieldSpecs*>(v.column(ecs::type_id<TweenFieldSpecs>()));
    std::uint32_t serial = 0;
    if (cold_w != nullptr && i < cold_w[r].specs.size()) {
        cold_w[r].specs[i].off_since = tick;
        serial = cold_w[r].specs[i].serial;
    }
    if ((flags & (kFlagWatched | kFlagRecordEvents)) != 0)
        emit_row(w, v, st, ev, r, tick, serial, Lane::Field, slot, TweenEventKind::Killed, 0, (flags & kFlagWatched) != 0, (flags & kFlagRecordEvents) != 0);
}

// Steps one primary world-space track on `(cv, r)` against its parent's current-step world transform.
template <typename Track>
void step_world_primary(ecs::World& w, ecs::ChunkView& cv, std::uint32_t r, State& st, Lane lane, std::uint32_t tick, const ParentWorld& pw,
                        scene::Transform* tr, std::int64_t& lane_rows, std::int64_t& done, bool& any_world_track) {
    using Cold = typename SpecOf<Track>::type;
    if (cv.archetype->column_index(ecs::type_id<Track>()) < 0) return;
    const auto* trk_r = static_cast<const Track*>(cv.column_read(ecs::type_id<Track>()));
    if ((trk_r[r].clock.channel_flags & kChanWorld) == 0) return;
    any_world_track = true;
    if (!cv.component_enabled(r, ecs::type_id<Track>())) return;
    cv.archetype->make_writable(cv.chunk_index);
    auto* tracks = static_cast<Track*>(cv.column(ecs::type_id<Track>()));
    Track& k = tracks[r];
    TweenEvents* ev = nullptr;
    const std::uint8_t flags = k.clock.flags;
    const bool want_list = (flags & kFlagWatched) != 0;
    const bool want_comp = (flags & kFlagRecordEvents) != 0;
    const bool want_ev = want_list || want_comp;
    if (tr == nullptr) {
        auto* cs = static_cast<Cold*>(cv.column(ecs::type_id<Cold>()));
        const std::uint32_t serial = cs != nullptr ? cs[r].spec.serial : 0;
        if (cs != nullptr) cs[r].spec.off_since = tick;
        (void)cv.set_component_enabled(r, ecs::type_id<Track>(), false);
        if (want_ev) emit_row(w, cv, st, ev, r, tick, serial, lane, 0, TweenEventKind::Killed, 0, want_list, want_comp);
        return;
    }
    ++lane_rows;
    const Cold* cold_r = nullptr;
    Cold* cold_w = nullptr;
    if (k.clock.step_hz != st.base_hz) {
        cold_r = static_cast<const Cold*>(cv.column_read(ecs::type_id<Cold>()));
        if (cold_r == nullptr) {
            (void)cv.set_component_enabled(r, ecs::type_id<Track>(), false);
            if (want_ev) emit_row(w, cv, st, ev, r, tick, 0, lane, 0, TweenEventKind::Killed, 0, want_list, want_comp);
            return;
        }
        refresh_step(k.clock, cold_r[r].spec, st.base_hz);
    }
    Advance ad;
    if ((k.clock.channel_flags & kChanDelays) != 0) {
        if (cold_r == nullptr) cold_r = static_cast<const Cold*>(cv.column_read(ecs::type_id<Cold>()));
        ad = cold_r != nullptr ? advance_with_delays(k.clock, cold_r[r].spec, st.base_hz) : advance(k.clock);
    } else {
        ad = advance(k.clock);
    }
    auto serial = [&]() -> std::uint32_t {
        if (cold_w != nullptr) return cold_w[r].spec.serial;
        if (cold_r == nullptr) cold_r = static_cast<const Cold*>(cv.column_read(ecs::type_id<Cold>()));
        return cold_r != nullptr ? cold_r[r].spec.serial : 0;
    };
    auto write_off = [&]() {
        if (cold_w == nullptr) cold_w = static_cast<Cold*>(cv.column(ecs::type_id<Cold>()));
        if (cold_w != nullptr) cold_w[r].spec.off_since = tick;
    };
    if (want_ev) {
        if (ad.started) emit_row(w, cv, st, ev, r, tick, serial(), lane, 0, TweenEventKind::Started, 0, want_list, want_comp);
        if (ad.loop_done) emit_row(w, cv, st, ev, r, tick, serial(), lane, 0, TweenEventKind::LoopDone, ad.loop, want_list, want_comp);
    }
    if (ad.completed) {
        write_end_world(pw, *tr, k, ad.end_loop > 0 ? ad.end_loop : end_loops(k.clock, k.clock.phase));
        write_off();
        (void)cv.set_component_enabled(r, ecs::type_id<Track>(), false);
        if (want_ev) emit_row(w, cv, st, ev, r, tick, serial(), lane, 0, TweenEventKind::Completed, 0, want_list, want_comp);
        ++done;
        return;
    }
    if (ad.write_end) write_end_world(pw, *tr, k, ad.end_loop > 0 ? ad.end_loop : end_loops(k.clock, k.clock.phase));
    else if (ad.write) write_lane_world(pw, *tr, k, point_at(st.tables, k.clock, k.clock.phase));
    if (ad.rewound) {
        k.clock.flags = static_cast<std::uint8_t>(k.clock.flags | kFlagPaused);
        write_off();
        (void)cv.set_component_enabled(r, ecs::type_id<Track>(), false);
        if (want_ev) emit_row(w, cv, st, ev, r, tick, serial(), lane, 0, TweenEventKind::Rewound, 0, want_list, want_comp);
    }
}

void step_world_channels(ecs::World& w, ecs::ChunkView& cv, std::uint32_t r, State& st, std::uint32_t tick, const ParentWorld& pw,
                         scene::Transform* tr, std::int64_t rows[3], std::int64_t& done, bool& any_world_track) {
    if (cv.archetype->column_index(ecs::type_id<TweenChannels>()) < 0) return;
    const auto* ch_r = static_cast<const TweenChannels*>(cv.column_read(ecs::type_id<TweenChannels>()));
    bool has_world = false;
    for (const TweenChannelTrack& k : ch_r[r].tracks)
        if ((k.clock.channel_flags & kChanWorld) != 0) { has_world = true; break; }
    if (!has_world) return;
    any_world_track = true;
    if (!cv.component_enabled(r, ecs::type_id<TweenChannels>())) return;
    cv.archetype->make_writable(cv.chunk_index);
    auto* ch = static_cast<TweenChannels*>(cv.column(ecs::type_id<TweenChannels>()));
    TweenChannels& c = ch[r];
    const TweenChannelSpecs* cold_r = nullptr;
    TweenChannelSpecs* cold_w = nullptr;
    TweenEvents* ev = nullptr;
    bool running = false;
    for (std::size_t i = 0; i < c.tracks.size(); ++i) {
        TweenChannelTrack& k = c.tracks[i];
        if ((k.clock.flags & kFlagActive) == 0 || (k.clock.flags & kFlagPaused) != 0) continue;
        if ((k.clock.channel_flags & kChanWorld) == 0) { running = true; continue; }
        const auto lane = static_cast<Lane>(k.lane);
        const auto slot = static_cast<std::uint8_t>(i + 1);
        const std::uint8_t flags = k.clock.flags;
        const bool want_list = (flags & kFlagWatched) != 0;
        const bool want_comp = (flags & kFlagRecordEvents) != 0;
        const bool want_ev = want_list || want_comp;
        if (tr == nullptr) {
            if (cold_w == nullptr) cold_w = static_cast<TweenChannelSpecs*>(cv.column(ecs::type_id<TweenChannelSpecs>()));
            k.clock.flags = static_cast<std::uint8_t>(flags & ~(kFlagActive | kFlagPaused));
            std::uint32_t serial = 0;
            if (cold_w != nullptr && i < cold_w[r].specs.size()) { cold_w[r].specs[i].off_since = tick; serial = cold_w[r].specs[i].serial; }
            if (want_ev) emit_row(w, cv, st, ev, r, tick, serial, lane, slot, TweenEventKind::Killed, 0, want_list, want_comp);
            continue;
        }
        ++rows[k.lane < 3 ? k.lane : 0];
        if (k.clock.step_hz != st.base_hz) {
            if (cold_r == nullptr) cold_r = static_cast<const TweenChannelSpecs*>(cv.column_read(ecs::type_id<TweenChannelSpecs>()));
            if (cold_r == nullptr || i >= cold_r[r].specs.size()) {
                k.clock.flags = static_cast<std::uint8_t>(k.clock.flags & ~kFlagActive);
                if (want_ev) emit_row(w, cv, st, ev, r, tick, 0, lane, slot, TweenEventKind::Killed, 0, want_list, want_comp);
                continue;
            }
            refresh_step(k.clock, cold_r[r].specs[i], st.base_hz);
        }
        Advance ad;
        if ((k.clock.channel_flags & kChanDelays) != 0) {
            if (cold_r == nullptr) cold_r = static_cast<const TweenChannelSpecs*>(cv.column_read(ecs::type_id<TweenChannelSpecs>()));
            ad = cold_r != nullptr && i < cold_r[r].specs.size() ? advance_with_delays(k.clock, cold_r[r].specs[i], st.base_hz) : advance(k.clock);
        } else {
            ad = advance(k.clock);
        }
        auto serial = [&]() -> std::uint32_t {
            if (cold_w != nullptr && i < cold_w[r].specs.size()) return cold_w[r].specs[i].serial;
            if (cold_r == nullptr) cold_r = static_cast<const TweenChannelSpecs*>(cv.column_read(ecs::type_id<TweenChannelSpecs>()));
            return cold_r != nullptr && i < cold_r[r].specs.size() ? cold_r[r].specs[i].serial : 0;
        };
        auto write_off = [&]() {
            if (cold_w == nullptr) cold_w = static_cast<TweenChannelSpecs*>(cv.column(ecs::type_id<TweenChannelSpecs>()));
            if (cold_w != nullptr && i < cold_w[r].specs.size()) cold_w[r].specs[i].off_since = tick;
        };
        if (want_ev) {
            if (ad.started) emit_row(w, cv, st, ev, r, tick, serial(), lane, slot, TweenEventKind::Started, 0, want_list, want_comp);
            if (ad.loop_done) emit_row(w, cv, st, ev, r, tick, serial(), lane, slot, TweenEventKind::LoopDone, ad.loop, want_list, want_comp);
        }
        if (ad.completed) {
            write_channel_world_end(pw, *tr, k, ad.end_loop > 0 ? ad.end_loop : end_loops(k.clock, k.clock.phase));
            k.clock.flags = static_cast<std::uint8_t>(k.clock.flags & ~kFlagActive);
            write_off();
            if (want_ev) emit_row(w, cv, st, ev, r, tick, serial(), lane, slot, TweenEventKind::Completed, 0, want_list, want_comp);
            ++done;
            continue;
        }
        if (ad.write_end) write_channel_world_end(pw, *tr, k, ad.end_loop > 0 ? ad.end_loop : end_loops(k.clock, k.clock.phase));
        else if (ad.write) write_channel_world(pw, *tr, k, point_at(st.tables, k.clock, k.clock.phase));
        if (ad.rewound) {
            k.clock.flags = static_cast<std::uint8_t>(k.clock.flags | kFlagPaused);
            write_off();
            if (want_ev) emit_row(w, cv, st, ev, r, tick, serial(), lane, slot, TweenEventKind::Rewound, 0, want_list, want_comp);
            continue;
        }
        running = true;
    }
    if (!running) (void)cv.set_component_enabled(r, ecs::type_id<TweenChannels>(), false);
}

}  // namespace

State::State(ecs::World& w, std::uint32_t base_rate)
    : world(w), world_id(w.id()), base_hz(base_rate), transform_query(world, desc_transform()),
      fields_query(world, desc_fields()),
      world_driver_query(world, desc_all({ecs::type_id<TweenWorldDriver>()}, true)),
      world_tracks_query(world, desc_all({ecs::type_id<TweenWorldSpace>()}, true)),
      delays_query(world, desc_all({ecs::type_id<TweenDelays>()}, true)),
      events_query(world, desc_events()),
      settings_query(world, desc_all({ecs::type_id<TweenSettings>()}, true)), request_query(world, desc_all({ecs::type_id<TweenRequest>()}, true)),
      all_tracks_query(world, desc_all_tracks()), writable(writable_types()), tables(ease_tables().data()),
      event_slots(std::make_unique<EventSlot[]>(kEventSlots)) {
    const std::lock_guard lock(registry_mutex());
    registry().push_back(Entry{world_id, this});
    g_generation.fetch_add(1, std::memory_order_release);
    take_loose_queue(world_id, queue);
    if (!queue.empty()) world.request_playback();
    if (g_loose_events.load(std::memory_order_relaxed) != 0) {
        const std::lock_guard ev_lock(loose_events_mutex());
        std::vector<LooseEvents>& all = loose_events();
        const auto it = std::find_if(all.begin(), all.end(), [&](const LooseEvents& le) { return le.world == world_id; });
        if (it != all.end()) {
            const std::size_t n = it->events.size();
            main_events.insert(main_events.end(), it->events.begin(), it->events.end());
            all.erase(it);
            g_loose_events.fetch_sub(n, std::memory_order_relaxed);
        }
    }
    bind_queue_to_state(*this);
}

State::CounterSlot& State::slot() noexcept {
    const unsigned w = jobs::current_worker();
    const std::uint32_t i = w < kCounterSlots - 1 ? w : kCounterSlots - 1;
    std::uint32_t used = slots_used.load(std::memory_order_relaxed);
    while (used <= i && !slots_used.compare_exchange_weak(used, i + 1, std::memory_order_relaxed)) {}
    return counters[i];
}

void State::push_worker_event(const EventEntry& rec) {
    const unsigned w = jobs::current_worker();
    if (w < jobs::kMaxWorkers) {
        std::uint32_t used = event_slots_used.load(std::memory_order_relaxed);
        while (used <= w && !event_slots_used.compare_exchange_weak(used, w + 1, std::memory_order_release, std::memory_order_relaxed)) {}
        event_slots[w].events.push_back(rec);
        return;
    }
    const std::lock_guard lock(foreign_events_mutex);
    event_slots[jobs::kMaxWorkers].events.push_back(rec);
    foreign_events_dirty.store(true, std::memory_order_release);
}

State::~State() {
    unbind_queue_from_state(*this);
    return_loose_queue(world_id, queue);
    std::vector<EventEntry> pending;
    if (!main_events.empty()) {
        pending.insert(pending.end(), main_events.begin(), main_events.end());
        main_events.clear();
    }
    const std::uint32_t used = event_slots_used.load(std::memory_order_acquire);
    for (std::uint32_t i = 0; i < used; ++i) {
        std::vector<EventEntry>& slot_ev = event_slots[i].events;
        if (slot_ev.empty()) continue;
        pending.insert(pending.end(), slot_ev.begin(), slot_ev.end());
        slot_ev.clear();
    }
    if (foreign_events_dirty.exchange(false, std::memory_order_acq_rel)) {
        const std::lock_guard lock(foreign_events_mutex);
        std::vector<EventEntry>& fe = event_slots[jobs::kMaxWorkers].events;
        if (!fe.empty()) {
            pending.insert(pending.end(), fe.begin(), fe.end());
            fe.clear();
        }
    }
    if (!pending.empty()) {
        const std::lock_guard ev_lock(loose_events_mutex());
        std::vector<LooseEvents>& all = loose_events();
        auto it = std::find_if(all.begin(), all.end(), [&](const LooseEvents& le) { return le.world == world_id; });
        if (it == all.end()) { all.push_back(LooseEvents{world_id, {}}); it = all.end() - 1; }
        const std::size_t n = pending.size();
        it->events.insert(it->events.end(), pending.begin(), pending.end());
        g_loose_events.fetch_add(n, std::memory_order_relaxed);
    }
    const std::lock_guard lock(registry_mutex());
    std::erase_if(registry(), [this](const Entry& e) { return e.state == this; });
    g_generation.fetch_add(1, std::memory_order_release);
}

void on_world_destroyed(ecs::World& w) {
    destroy_stage(w);
    release_managed_queue(w);
    const std::uint64_t wid = w.id();
    drop_loose_queue(wid);
    if (g_loose_events.load(std::memory_order_relaxed) == 0) return;
    const std::lock_guard lock(loose_events_mutex());
    std::vector<LooseEvents>& all = loose_events();
    const auto it = std::find_if(all.begin(), all.end(), [&](const LooseEvents& le) { return le.world == wid; });
    if (it == all.end()) return;
    const std::size_t n = it->events.size();
    all.erase(it);
    g_loose_events.fetch_sub(n, std::memory_order_relaxed);
}

State* state_of(const ecs::World& w) noexcept {
    const std::uint64_t gen = g_generation.load(std::memory_order_acquire);
    if (t_cache.generation == gen && t_cache.world == w.id()) return t_cache.state;
    State* found = nullptr;
    {
        const std::lock_guard lock(registry_mutex());
        for (const Entry& e : registry()) if (e.world == w.id()) { found = e.state; break; }
    }
    t_cache = Cache{gen, w.id(), found};
    return found;
}

std::vector<ecs::TypeId> writable_types() {
    std::vector<ecs::TypeId> out;
    const ecs::TypeId own[] = {ecs::type_id<TweenPosition>(), ecs::type_id<TweenRotation>(), ecs::type_id<TweenScale>(), ecs::type_id<TweenChannels>(), ecs::type_id<TweenFields>(),
                               ecs::type_id<TweenPositionSpec>(), ecs::type_id<TweenRotationSpec>(), ecs::type_id<TweenScaleSpec>(), ecs::type_id<TweenChannelSpecs>(),
                               ecs::type_id<TweenFieldSpecs>(), ecs::type_id<TweenEvents>(), ecs::type_id<TweenDelays>(), ecs::type_id<TweenSettings>(), ecs::type_id<TweenRequest>(),
                               ecs::type_id<TweenWorldSpace>(), ecs::type_id<TweenWorldDriver>()};
    for (const schema::Type* t : schema::types()) {
        if (!t->is_component || std::find(std::begin(own), std::end(own), t->hash) != std::end(own)) continue;
        bool tweenable = false;
        for (const schema::Field& f : t->fields) tweenable = tweenable || field_kind_tweenable(f.kind) || f.kind == schema::Kind::Struct;
        if (tweenable) out.push_back(t->hash);
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

void append_event(TweenEvents& ev, std::uint32_t tick, std::uint32_t serial, Lane lane, std::uint8_t slot, TweenEventKind kind, std::int32_t loop) noexcept {
    if (ev.tick != tick) {
        // a record of the step before stays readable until its step is over
        std::size_t kept = 0;
        for (std::size_t i = 0; i < ev.events.size(); ++i)
            if (ev.events[i].tick + 1u >= tick) ev.events[kept++] = ev.events[i];
        while (ev.events.size() > kept) ev.events.pop_back();
        ev.tick = tick;
    }
    TweenEventRecord rec;
    rec.tick = tick;
    rec.serial = serial;
    rec.loop = loop;
    rec.lane = static_cast<std::uint8_t>(lane);
    rec.slot = slot;
    rec.kind = static_cast<std::uint8_t>(kind);
    ev.events.push_back(rec);
}

void push_world_event(ecs::World& w, std::uint32_t step, ecs::Entity e, std::uint32_t serial, Lane lane, std::uint8_t slot, TweenEventKind kind, std::int32_t loop) {
    EventEntry rec;
    rec.step = step;
    rec.entity = e;
    rec.handle = make_handle(w, e.id(), serial, lane);
    rec.lane = lane;
    rec.slot = slot;
    rec.kind = kind;
    rec.loop = loop;
    if (State* st = state_of(w)) {
        if (st->suppressing_list_events()) return;
        st->main_events.push_back(rec);
        return;
    }
    const std::lock_guard lock(loose_events_mutex());
    std::vector<LooseEvents>& all = loose_events();
    auto it = std::find_if(all.begin(), all.end(), [&](const LooseEvents& le) { return le.world == w.id(); });
    if (it == all.end()) { all.push_back(LooseEvents{w.id(), {}}); it = all.end() - 1; }
    it->events.push_back(rec);
    g_loose_events.fetch_add(1, std::memory_order_relaxed);
}

// The rows of a chunk of roots with WorldPositions whose place a track of this step may write; none of any other chunk.
class PlacedRows {
public:
    explicit PlacedRows(const ecs::ChunkView& v) noexcept
        : placed_(v.archetype->column_index(ecs::type_id<scene::WorldPosition>()) >= 0 && v.archetype->column_index(ecs::type_id<ecs::Parent>()) < 0) {}
    [[nodiscard]] bool placed() const noexcept { return placed_; }
    void add(std::uint32_t row) noexcept {
        if (!placed_ || row / 64 >= bits_.size()) return;
        bits_[row / 64] |= std::uint64_t{1} << (row % 64);
        any_ = true;
    }
    // The rows with a running track of the type that `writes(row)` says moves them.
    template <typename Writes> void add_lane(const ecs::ChunkView& v, ecs::TypeId type, Writes&& writes) {
        LaneBits b;
        if (!placed_ || !lane_bits(v, type, b)) return;
        for (std::uint32_t wd = 0; wd < b.words; ++wd)
            for (std::uint64_t m = b.word(wd); m != 0; m &= m - 1)
                if (const std::uint32_t r = wd * 64 + static_cast<std::uint32_t>(std::countr_zero(m)); writes(r)) add(r);
    }
    void lead(const ecs::World& w, ecs::ChunkView& v) const noexcept { if (any_) scene::lead_transforms(w, v, bits_); }
    void follow(const ecs::World& w, ecs::ChunkView& v) const noexcept { if (any_) scene::follow_transforms(w, v, bits_); }
private:
    static constexpr std::size_t kWords = (ecs::kChunkSize / (sizeof(scene::Transform) + sizeof(scene::WorldPosition)) + 63) / 64;
    std::array<std::uint64_t, kWords> bits_{};
    bool placed_ = false, any_ = false;
};

void transform_kernel(ecs::World& w, ecs::ChunkView& v, void* user) {
    State& st = *static_cast<State*>(user);
    const std::uint32_t tick = w.tick();
    emit_counters(st, w);
    PlacedRows placed(v);
    if (placed.placed()) [[unlikely]] {
        const auto always = [](std::uint32_t) { return true; };
        placed.add_lane(v, ecs::type_id<TweenPosition>(), always);
        placed.add_lane(v, ecs::type_id<TweenRotation>(), always);
        const auto* channels = static_cast<const TweenChannels*>(v.column_read(ecs::type_id<TweenChannels>()));
        placed.add_lane(v, ecs::type_id<TweenChannels>(), [channels](std::uint32_t r) {
            return std::ranges::any_of(channels[r].tracks, [](const TweenChannelTrack& k) { return (k.clock.flags & kFlagActive) != 0 && k.lane != static_cast<std::uint8_t>(Lane::Scale); });
        });
        placed.lead(w, v);
    }
    scene::Transform* tr = nullptr;
    TweenEvents* ev = nullptr;
    bool tr_checked = false;
    std::int64_t rows[3] = {}, done = 0, removed = 0;
    run_lane<TweenPosition>(w, v, st, Lane::Position, tr_checked, tr, ev, rows[0], done, removed);
    run_lane<TweenRotation>(w, v, st, Lane::Rotation, tr_checked, tr, ev, rows[1], done, removed);
    run_lane<TweenScale>(w, v, st, Lane::Scale, tr_checked, tr, ev, rows[2], done, removed);
    if (v.archetype->column_index(ecs::type_id<TweenChannels>()) >= 0) [[unlikely]]
        run_channels(w, v, st, tr_checked, tr, ev, rows, done, removed);
    else if (v.archetype->column_index(ecs::type_id<TweenChannelSpecs>()) >= 0) [[unlikely]]
        removed += remove_orphan_spec<TweenChannelSpecs>(w, v);
    placed.follow(w, v);
    if ((rows[0] | rows[1] | rows[2] | done | removed) != 0) {
        State::CounterSlot& c = st.slot();
        const std::uint32_t p = tick & 1u;
        if (rows[0] != 0) c.rows[p][0].fetch_add(rows[0], std::memory_order_relaxed);
        if (rows[1] != 0) c.rows[p][1].fetch_add(rows[1], std::memory_order_relaxed);
        if (rows[2] != 0) c.rows[p][2].fetch_add(rows[2], std::memory_order_relaxed);
        if (done != 0) c.completions[p].fetch_add(done, std::memory_order_relaxed);
        if (removed != 0) c.removals[p].fetch_add(removed, std::memory_order_relaxed);
    }
}

void fields_kernel(ecs::World& w, ecs::ChunkView& v, void* user) {
    State& st = *static_cast<State*>(user);
    emit_counters(st, w);
    LaneBits b;
    if (!lane_bits(v, ecs::type_id<TweenFields>(), b)) {
        if (v.archetype->column_index(ecs::type_id<TweenFieldSpecs>()) >= 0) [[unlikely]]
            count_removed(st, w.tick(), remove_orphan_spec<TweenFieldSpecs>(w, v));
        return;
    }
    const std::uint32_t tick = w.tick();
    if (!any_on(b)) {
        if (tick % kSweepEvery == 0) count_removed(st, tick, sweep_multi<TweenFields, TweenFieldSpecs>(w, v, b, v.get_read<TweenFields>().data(), tick));
        return;
    }
    TweenFields* fields = v.get<TweenFields>().data();
    PlacedRows placed(v);
    placed.add_lane(v, ecs::type_id<TweenFields>(), [fields](std::uint32_t r) {
        return std::ranges::any_of(fields[r].tracks, [](const TweenFieldTrack& k) { return (k.clock.flags & kFlagActive) != 0 && k.type == ecs::type_id<scene::Transform>(); });
    });
    placed.lead(w, v);
    const TweenFieldSpecs* cold_r = nullptr;
    TweenFieldSpecs* cold_w = nullptr;
    TweenEvents* ev = nullptr;
    const std::uint32_t base_hz = st.base_hz;
    const EaseTable* tables = st.tables;
    std::array<ColumnRef, 8> cache{};
    std::uint32_t cached = 0;
    auto locate = [&](ecs::TypeId type) -> const ColumnRef* {
        for (std::uint32_t i = 0; i < cached; ++i) if (cache[i].type == type) return &cache[i];
        const ecs::Archetype& a = *v.archetype;
        const int ci = a.column_index(type);
        if (ci < 0) return nullptr;
        ColumnRef c{type, static_cast<std::uint8_t*>(v.column(type)), a.columns()[static_cast<std::size_t>(ci)].size};
        if (cached < cache.size()) { cache[cached] = c; return &cache[cached++]; }
        cache[cache.size() - 1] = c;
        return &cache[cache.size() - 1];
    };
    std::int64_t rows = 0, done = 0;
    for (std::uint32_t wd = 0; wd < b.words; ++wd) {
        std::uint64_t m = b.word(wd);
        while (m != 0) {
            const std::uint32_t r = wd * 64 + static_cast<std::uint32_t>(std::countr_zero(m));
            m &= m - 1;
            TweenFields& f = fields[r];
            bool running = false;
            for (std::size_t i = 0; i < f.tracks.size(); ++i) {
                TweenFieldTrack& k = f.tracks[i];
                if ((k.clock.flags & kFlagActive) == 0 || (k.clock.flags & kFlagPaused) != 0) continue;
                const auto slot = static_cast<std::uint8_t>(i);
                const ColumnRef* col = locate(k.type);
                const auto kind = static_cast<schema::Kind>(k.kind);
                // a row from a save or snapshot that does not fit its component ends as Killed and writes nothing
                if (col == nullptr || !field_kind_tweenable(kind) || k.components > field_components(kind) ||
                    std::uint64_t{k.offset} + field_width(kind) > col->size) [[unlikely]] {
                    kill_invalid_field(w, v, st, r, i, slot, tick, k, cold_w, ev);
                    continue;
                }
                void* comp = col->base + std::size_t{r} * col->size;
                ++rows;
                if (inside_loop(k.clock, base_hz)) [[likely]] {
                    const Sample pt = point_inside(tables, k.clock);
                    if (!field_write_floats(comp, k, pt)) field_write_at(comp, k, pt);
                    running = true;
                    continue;
                }
                if (step_field_slow(w, v, st, r, i, slot, tick, k, comp, cold_r, cold_w, ev, done)) running = true;
            }
            if (!running) (void)v.set_component_enabled(r, ecs::type_id<TweenFields>(), false);
        }
    }
    placed.follow(w, v);
    State::CounterSlot& c = st.slot();
    c.rows[tick & 1u][3].fetch_add(rows, std::memory_order_relaxed);
    if (done != 0) c.completions[tick & 1u].fetch_add(done, std::memory_order_relaxed);
    if (tick % kSweepEvery == 0) count_removed(st, tick, sweep_multi<TweenFields, TweenFieldSpecs>(w, v, b, fields, tick));
}

void world_kernel(ecs::World& w, ecs::ChunkView& v, void* user) {
    State& st = *static_cast<State*>(user);
    const std::uint32_t tick = w.tick();
    emit_counters(st, w);
    const std::span<ecs::ChunkView> chunks = st.world_tracks_query.chunks();
    if (chunks.empty()) {
        for (const ecs::Entity drv : v.entities()) w.commands().destroy(drv);
        return;
    }
    st.world_order.clear();
    for (std::uint32_t ci = 0; ci < chunks.size(); ++ci) {
        const std::span<const ecs::Entity> ents = chunks[ci].entities();
        for (std::uint32_t r = 0; r < chunks[ci].count; ++r)
            st.world_order.push_back(State::WorldItem{ecs::depth_of(w, ents[r]), ents[r].id(), ci, r});
    }
    std::sort(st.world_order.begin(), st.world_order.end(), [](const State::WorldItem& a, const State::WorldItem& b) noexcept {
        return a.depth != b.depth ? a.depth < b.depth : a.entity_id < b.entity_id;
    });
    std::int64_t rows[3] = {}, done = 0;
    const bool sweep = tick % kSweepEvery == 0;
    for (const State::WorldItem& item : st.world_order) {
        ecs::ChunkView& cv = chunks[item.chunk];
        const std::uint32_t r = item.row;
        const ecs::Entity e = cv.entities()[r];
        if (!cv.enabled(r)) continue;
        scene::Transform* tr = nullptr;
        if (cv.archetype->column_index(ecs::type_id<scene::Transform>()) >= 0) {
            cv.archetype->make_writable(cv.chunk_index);
            tr = static_cast<scene::Transform*>(cv.column(ecs::type_id<scene::Transform>())) + r;
        }
        PlacedRows placed(cv);
        if (tr != nullptr && (cv.component_enabled(r, ecs::type_id<TweenPosition>()) || cv.component_enabled(r, ecs::type_id<TweenRotation>()) ||
                              cv.component_enabled(r, ecs::type_id<TweenChannels>())))
            placed.add(r);
        placed.lead(w, cv);
        const ParentWorld pw = parent_world_of(w, e);
        bool any_world = false;
        step_world_primary<TweenPosition>(w, cv, r, st, Lane::Position, tick, pw, tr, rows[0], done, any_world);
        step_world_primary<TweenRotation>(w, cv, r, st, Lane::Rotation, tick, pw, tr, rows[1], done, any_world);
        step_world_primary<TweenScale>(w, cv, r, st, Lane::Scale, tick, pw, tr, rows[2], done, any_world);
        step_world_channels(w, cv, r, st, tick, pw, tr, rows, done, any_world);
        placed.follow(w, cv);
        if (!any_world && sweep) w.commands().remove(e, ecs::type_id<TweenWorldSpace>());
    }
    if ((rows[0] | rows[1] | rows[2] | done) != 0) {
        State::CounterSlot& c = st.slot();
        const std::uint32_t p = tick & 1u;
        if (rows[0] != 0) c.rows[p][0].fetch_add(rows[0], std::memory_order_relaxed);
        if (rows[1] != 0) c.rows[p][1].fetch_add(rows[1], std::memory_order_relaxed);
        if (rows[2] != 0) c.rows[p][2].fetch_add(rows[2], std::memory_order_relaxed);
        if (done != 0) c.completions[p].fetch_add(done, std::memory_order_relaxed);
    }
}

void sync_step_state(State& st, const ecs::World& w) { emit_counters(st, w); }

void delays_kernel(ecs::World& w, ecs::ChunkView& v, void* user) {
    State& st = *static_cast<State*>(user);
    const std::uint32_t tick = w.tick();
    emit_counters(st, w);
    LaneBits b;
    if (!lane_bits(v, ecs::type_id<TweenDelays>(), b)) return;
    auto sweep_delays = [&](const TweenDelays* dl) {
        const std::span<const ecs::Entity> ents = v.entities();
        std::int64_t removed = 0;
        for (std::uint32_t wd = 0; wd < b.words; ++wd) {
            std::uint64_t m = b.off_word(wd);
            while (m != 0) {
                const std::uint32_t r = wd * 64 + static_cast<std::uint32_t>(std::countr_zero(m));
                m &= m - 1;
                bool removable = true;
                for (const TweenDelayTrack& k : dl[r].tracks) {
                    const bool past = tick - k.spec.off_since >= k.spec.keep;
                    removable = removable && (k.clock.flags & (kFlagPaused | kFlagActive)) == 0 && past;
                }
                if (!removable) continue;
                w.commands().remove(ents[r], ecs::type_id<TweenDelays>());
                ++removed;
            }
        }
        count_removed(st, tick, removed);
    };
    if (!any_on(b)) {
        if (tick % kSweepEvery == 0) sweep_delays(v.get_read<TweenDelays>().data());
        return;
    }
    TweenDelays* dls = v.get<TweenDelays>().data();
    const bool emit_allowed = !st.suppressing_list_events();
    std::int64_t done = 0;
    auto push_delay_ev = [&](std::uint32_t serial, TweenEventKind kind, std::int32_t loop) {
        if (!emit_allowed) return;
        EventEntry rec;
        rec.step = tick;
        rec.entity = ecs::kNullEntity;
        rec.handle = make_handle(w, 0, serial, Lane::Delay);
        rec.lane = Lane::Delay;
        rec.slot = 0;
        rec.kind = kind;
        rec.loop = loop;
        st.push_worker_event(rec);
    };
    for (std::uint32_t wd = 0; wd < b.words; ++wd) {
        std::uint64_t m = b.word(wd);
        while (m != 0) {
            const std::uint32_t r = wd * 64 + static_cast<std::uint32_t>(std::countr_zero(m));
            m &= m - 1;
            TweenDelays& dl = dls[r];
            bool running = false;
            for (TweenDelayTrack& k : dl.tracks) {
                if ((k.clock.flags & kFlagActive) == 0 || (k.clock.flags & kFlagPaused) != 0) continue;
                if (inside_loop(k.clock, st.base_hz)) [[likely]] { running = true; continue; }
                if (k.clock.step_hz != st.base_hz) refresh_step(k.clock, k.spec, st.base_hz);
                const Advance ad = (k.clock.channel_flags & kChanDelays) != 0 ? advance_with_delays(k.clock, k.spec, st.base_hz) : advance(k.clock);
                const bool watched = (k.clock.flags & kFlagWatched) != 0;
                if (watched) {
                    if (ad.started) push_delay_ev(k.spec.serial, TweenEventKind::Started, 0);
                    if (ad.loop_done) push_delay_ev(k.spec.serial, TweenEventKind::LoopDone, ad.loop);
                }
                if (ad.completed) {
                    k.clock.flags = static_cast<std::uint8_t>(k.clock.flags & ~kFlagActive);
                    k.spec.off_since = tick;
                    if (watched) push_delay_ev(k.spec.serial, TweenEventKind::Completed, 0);
                    ++done;
                    continue;
                }
                if (ad.rewound) {
                    k.clock.flags = static_cast<std::uint8_t>(k.clock.flags | kFlagPaused);
                    k.spec.off_since = tick;
                    if (watched) push_delay_ev(k.spec.serial, TweenEventKind::Rewound, 0);
                    continue;
                }
                running = true;
            }
            if (!running) (void)v.set_component_enabled(r, ecs::type_id<TweenDelays>(), false);
        }
    }
    if (done != 0) st.slot().completions[tick & 1u].fetch_add(done, std::memory_order_relaxed);
    if (tick % kSweepEvery == 0) sweep_delays(dls);
}

void events_kernel(ecs::World& w, ecs::ChunkView& v, void* user) {
    State& st = *static_cast<State*>(user);
    const std::uint32_t tick = w.tick();
    emit_counters(st, w);
    if (tick % kSweepEvery != 0) return;
    const std::span<const ecs::Entity> ents = v.entities();
    const TweenEvents* ev = v.get_read<TweenEvents>().data();
    std::int64_t removed = 0;
    for (std::uint32_t r = 0; r < v.count; ++r)
        if (ev[r].tick != tick) { w.commands().remove(ents[r], ecs::type_id<TweenEvents>()); ++removed; }
    count_removed(st, tick, removed);
}

std::int64_t scaled_frame_ns(const State& st, std::int64_t real_ns) noexcept {
    if (real_ns <= 0 || st.sim == nullptr) return real_ns > 0 ? real_ns : 0;
    if (st.sim->paused() || st.sim->held()) return 0;
    const std::uint64_t num = st.sim->scale_num();
    const std::uint64_t den = std::max<std::uint32_t>(1, st.sim->scale_den());
    return static_cast<std::int64_t>((static_cast<std::uint64_t>(real_ns) * num) / den);
}

namespace {
bool has_pending_queue(void* user) {
    const State& st = *static_cast<const State*>(user);
    return st.managed_queue != nullptr && st.managed_queue->count != 0;
}
void drain_step(ecs::World& w, const sim::Tick&, void* user) {
    State& st = *static_cast<State*>(user);
    if (st.managed_queue != nullptr) (void)drain_managed_queue(w);
}
void transform_step(ecs::World& w, ecs::ChunkView& v, const sim::Tick&, void* user) { transform_kernel(w, v, user); }
void fields_step(ecs::World& w, ecs::ChunkView& v, const sim::Tick&, void* user) { fields_kernel(w, v, user); }
void world_step(ecs::World& w, ecs::ChunkView& v, const sim::Tick&, void* user) { world_kernel(w, v, user); }
void delays_step(ecs::World& w, ecs::ChunkView& v, const sim::Tick&, void* user) { delays_kernel(w, v, user); }
void events_step(ecs::World& w, ecs::ChunkView& v, const sim::Tick&, void* user) { events_kernel(w, v, user); }
bool has_watched_tweens(void* user) {
    const State& st = *static_cast<const State*>(user);
    if (st.has_pending_events) return true;
    return st.managed_queue != nullptr && st.managed_queue->watched != 0;
}
void dispatch_step(ecs::World& w, const sim::Tick&, void* user) {
    State& st = *static_cast<State*>(user);
    if (st.managed_queue != nullptr) dispatch_managed_events(w, st);
}
bool has_stage_frame(void* user) {
    const State& st = *static_cast<const State*>(user);
    return (st.stage_queue != nullptr && st.stage_queue->count != 0) || (st.stage != nullptr && st.stage->has_work(Point::Frame));
}
void present_frame_step(ecs::World& w, const sim::Tick& tk, void*) {
    (void)step_managed_stage_frame(w, tk.cycle, tk.dt_ns);
}
bool has_stage_late(void* user) {
    const State& st = *static_cast<const State*>(user);
    return (st.stage_queue != nullptr && st.stage_queue->count != 0) || (st.stage != nullptr && st.stage->has_work(Point::Late));
}
void present_late_step(ecs::World& w, const sim::Tick& tk, void* user) {
    State& st = *static_cast<State*>(user);
    (void)step_managed_stage_point(w, Point::Late, scaled_frame_ns(st, tk.dt_ns), tk.dt_ns);
}
void add_writable(std::vector<ecs::TypeId>& writes, const State& st) {
    for (const ecs::TypeId type : st.writable) if (std::find(writes.begin(), writes.end(), type) == writes.end()) writes.push_back(type);
}
}  // namespace

std::vector<ecs::SystemDesc> phase_systems(State& st) {
    std::vector<ecs::SystemDesc> out;
    ecs::SystemDesc t = ecs::system_desc("tween.transform", &st.transform_query, &transform_kernel, &st);
    ecs::SystemDesc f = ecs::system_desc("tween.fields", &st.fields_query, &fields_kernel, &st);
    add_writable(f.writes, st);
    ecs::SystemDesc ws = ecs::system_desc("tween.world", &st.world_driver_query, &world_kernel, &st);
    ecs::SystemDesc dl = ecs::system_desc("tween.delays", &st.delays_query, &delays_kernel, &st);
    ecs::SystemDesc e = ecs::system_desc("tween.events", &st.events_query, &events_kernel, &st);
    out.push_back(std::move(t));
    out.push_back(std::move(f));
    out.push_back(std::move(ws));
    out.push_back(std::move(dl));
    out.push_back(std::move(e));
    return out;
}

std::shared_ptr<State> attach_systems(sim::Simulation& simulation, std::string* error) {
    auto st = std::make_shared<State>(simulation.world(), simulation.clock().base_hz);
    st->sim = &simulation;
    st->stage = Stage::find(simulation.world());
    sim::System d = sim::declared("tween.drain");
    d.main = &drain_step;
    d.should_run = &has_pending_queue;
    d.user = st.get();
    sim::System t = sim::declared("tween.transform");
    t.query = &st->transform_query;
    t.each = &transform_step;
    t.user = st.get();
    sim::System f = sim::declared("tween.fields");
    f.query = &st->fields_query;
    f.each = &fields_step;
    f.user = st.get();
    add_writable(f.writes, *st);
    sim::System ws = sim::declared("tween.world");
    ws.query = &st->world_driver_query;
    ws.each = &world_step;
    ws.user = st.get();
    sim::System dl = sim::declared("tween.delays");
    dl.query = &st->delays_query;
    dl.each = &delays_step;
    dl.user = st.get();
    sim::System e = sim::declared("tween.events");
    e.query = &st->events_query;
    e.each = &events_step;
    e.user = st.get();
    sim::System p = sim::declared("tween.dispatch");
    p.main = &dispatch_step;
    p.should_run = &has_watched_tweens;
    p.user = st.get();
    sim::System pf = sim::declared("tween.present.frame");
    pf.main = &present_frame_step;
    pf.should_run = &has_stage_frame;
    pf.user = st.get();
    sim::System pl = sim::declared("tween.present.late");
    pl.main = &present_late_step;
    pl.should_run = &has_stage_late;
    pl.user = st.get();
    if (simulation.add(std::move(d), error) == sim::kNoSystem || simulation.add(std::move(t), error) == sim::kNoSystem ||
        simulation.add(std::move(f), error) == sim::kNoSystem || simulation.add(std::move(ws), error) == sim::kNoSystem ||
        simulation.add(std::move(dl), error) == sim::kNoSystem || simulation.add(std::move(e), error) == sim::kNoSystem ||
        simulation.add(std::move(p), error) == sim::kNoSystem || simulation.add(std::move(pf), error) == sim::kNoSystem ||
        simulation.add(std::move(pl), error) == sim::kNoSystem)
        return nullptr;
    return st;
}

}  // namespace jage::tween::detail

namespace jage::tween {

void take_events(ecs::World& world, std::vector<EventEntry>& out) {
    detail::drain_queue(world);
    out.clear();
    if (detail::State* st = detail::state_of(world)) {
        if (!st->main_events.empty()) {
            out.insert(out.end(), st->main_events.begin(), st->main_events.end());
            st->main_events.clear();
        }
        const std::uint32_t used = st->event_slots_used.load(std::memory_order_acquire);
        for (std::uint32_t i = 0; i < used; ++i) {
            std::vector<EventEntry>& slot_ev = st->event_slots[i].events;
            if (slot_ev.empty()) continue;
            out.insert(out.end(), slot_ev.begin(), slot_ev.end());
            slot_ev.clear();
        }
        if (st->foreign_events_dirty.exchange(false, std::memory_order_acq_rel)) {
            const std::lock_guard lock(st->foreign_events_mutex);
            std::vector<EventEntry>& fe = st->event_slots[jobs::kMaxWorkers].events;
            if (!fe.empty()) {
                out.insert(out.end(), fe.begin(), fe.end());
                fe.clear();
            }
        }
    } else if (detail::g_loose_events.load(std::memory_order_relaxed) != 0) {
        const std::lock_guard lock(detail::loose_events_mutex());
        std::vector<detail::LooseEvents>& all = detail::loose_events();
        const auto it = std::find_if(all.begin(), all.end(), [&](const detail::LooseEvents& le) { return le.world == world.id(); });
        if (it != all.end()) {
            out.insert(out.end(), it->events.begin(), it->events.end());
            detail::g_loose_events.fetch_sub(it->events.size(), std::memory_order_relaxed);
            all.erase(it);
        }
    }
    if (out.size() > 1) {
        std::sort(out.begin(), out.end(), [](const EventEntry& a, const EventEntry& b) noexcept {
            if (a.step != b.step) return a.step < b.step;
            if (a.entity.id() != b.entity.id()) return a.entity.id() < b.entity.id();
            if (a.lane != b.lane) return a.lane < b.lane;
            if (a.slot != b.slot) return a.slot < b.slot;
            if (a.kind != b.kind) return a.kind < b.kind;
            if (a.loop != b.loop) return a.loop < b.loop;
            return a.handle.serial < b.handle.serial;
        });
    }
}

}  // namespace jage::tween
