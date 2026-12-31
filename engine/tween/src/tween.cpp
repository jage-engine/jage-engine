// Starts, control, retarget, settings and field bindings of the simulation tier (main thread).
#include "jage/tween/tween.hpp"

#include <algorithm>
#include <cmath>
#include <string>

#include "internal.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/saturate.hpp"
#include "jage/scene/components.hpp"

#if defined(__clang__)
#pragma STDC FP_CONTRACT OFF
#pragma clang fp contract(off)
#elif defined(_MSC_VER)
#pragma fp_contract(off)
#else
#pragma STDC FP_CONTRACT OFF
#endif

namespace jage::tween {
namespace {

using namespace detail;

constexpr double kDegrees = 57.295779513082320876798;
constexpr double D(float f) noexcept { return static_cast<double>(f); }
constexpr std::size_t kMaxFieldTracks = 255;
constexpr std::size_t kMaxChannelTracks = 64;

void fail(std::string_view what) { core::emit(core::Severity::Error, "tween", what); }

bool finite3(schema::Vec3 v) noexcept { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); }
bool finite_val(const Value& v, int n) noexcept {
    for (int i = 0; i < n; ++i) if (!std::isfinite(v.v[i])) return false;
    return true;
}
double length3_masked(schema::Vec3 a, schema::Vec3 b, std::uint8_t mask) noexcept {
    const double x = (mask & kAxisX) != 0 ? D(b.x) - D(a.x) : 0.0;
    const double y = (mask & kAxisY) != 0 ? D(b.y) - D(a.y) : 0.0;
    const double z = (mask & kAxisZ) != 0 ? D(b.z) - D(a.z) : 0.0;
    return std::sqrt(x * x + y * y + z * z);
}

bool normalize_quat_checked(schema::Quat q, schema::Quat& out) noexcept {
    const double n = std::sqrt(D(q.x) * D(q.x) + D(q.y) * D(q.y) + D(q.z) * D(q.z) + D(q.w) * D(q.w));
    if (!std::isfinite(n) || !(n > 1e-12)) return false;
    out = {static_cast<float>(D(q.x) / n), static_cast<float>(D(q.y) / n), static_cast<float>(D(q.z) / n), static_cast<float>(D(q.w) / n)};
    return true;
}

TweenSettings* find_settings(ecs::World& w, bool write) {
    State* st = state_of(w);
    auto first = [write](std::span<ecs::ChunkView> chunks) -> TweenSettings* {
        if (chunks.empty()) return nullptr;
        ecs::ChunkView& v = chunks.front();
        return write ? v.get<TweenSettings>().data() : const_cast<TweenSettings*>(v.get_read<TweenSettings>().data());
    };
    if (st != nullptr) return first(st->settings_query.chunks());
    ecs::QueryDesc d;
    d.all = {ecs::type_id<TweenSettings>()};
    d.include_disabled = true;
    ecs::Query q(w, d);
    return first(q.chunks());
}

ecs::Entity find_settings_entity(ecs::World& w) {
    State* st = state_of(w);
    auto first = [](std::span<ecs::ChunkView> chunks) -> ecs::Entity {
        return chunks.empty() || chunks.front().count == 0 ? ecs::kNullEntity : chunks.front().entities()[0];
    };
    if (st != nullptr) return first(st->settings_query.chunks());
    ecs::QueryDesc d;
    d.all = {ecs::type_id<TweenSettings>()};
    d.include_disabled = true;
    ecs::Query q(w, d);
    return first(q.chunks());
}

ecs::Entity make_settings_entity(ecs::World& w) {
    const ecs::Entity existing = find_settings_entity(w);
    if (existing.valid()) return existing;
    return w.create<TweenSettings>();
}

TweenSettings* make_settings(ecs::World& w) {
    if (TweenSettings* s = find_settings(w, true)) return s;
    const ecs::Entity e = w.create<TweenSettings>();
    return w.get<TweenSettings>(e);
}

void ensure_world_driver(ecs::World& w) {
    if (State* st = state_of(w)) {
        if (!st->world_driver_query.chunks().empty()) return;
    } else {
        ecs::QueryDesc d;
        d.all = {ecs::type_id<TweenWorldDriver>()};
        d.include_disabled = true;
        ecs::Query q(w, d);
        if (!q.chunks().empty()) return;
    }
    (void)w.create<TweenWorldDriver>();
}

constinit thread_local BatchStartContext* tl_batch_start = nullptr;

// The hot clock and cold spec of a start: checks the spec, derives the duration and the delay phase; false with the reason.
bool prepare(ecs::World& w, const Spec& spec, double span, bool transform_lane, TweenClock& c, TweenSpec& sp, const char*& why) {
    if (!std::isfinite(spec.duration) || !std::isfinite(spec.delay) || !std::isfinite(spec.loop_delay) || !std::isfinite(spec.end_delay) || !std::isfinite(spec.time_scale)) {
        why = "a duration, delay or time scale is not finite";
        return false;
    }
    if (spec.duration < 0 || spec.delay < 0 || spec.loop_delay < 0 || spec.end_delay < 0) {
        why = "a duration, speed or delay is negative";
        return false;
    }
    if (spec.loops == 0 || spec.loops < -1) { why = "loops must be at least 1 or -1 (endless)"; return false; }
    if (static_cast<std::uint16_t>(spec.ease) >= kEaseCount) { why = "the ease is not one of the 31"; return false; }
    if (static_cast<std::uint8_t>(spec.loop) > static_cast<std::uint8_t>(Loop::Incremental)) { why = "the loop mode is not Restart, Yoyo or Incremental"; return false; }
    if (spec.from && spec.from_to) { why = "from and from_to cannot both be set"; return false; }
    if (transform_lane) {
        if (spec.axis_mask == 0 || (spec.axis_mask & ~kAxisXYZ) != 0) { why = "the axis mask must select at least one of x, y, z"; return false; }
        if (static_cast<std::uint8_t>(spec.space) > static_cast<std::uint8_t>(Space::World)) { why = "the space must be Local or World"; return false; }
    } else if (spec.space != Space::Local) {
        why = "Space::World is only valid on transform lanes";
        return false;
    }
    double duration = spec.duration;
    if (spec.by_speed) {
        if (!(spec.duration > 0)) { why = "a speed of 0 never arrives"; return false; }
        duration = span / spec.duration;
        if (!std::isfinite(duration)) { why = "the span over the speed is not finite"; return false; }
    }
    if (!(duration > 0) && spec.loops == -1) { why = "an endless tween needs a duration above 0"; return false; }
    BatchStartContext* batch = tl_batch_start != nullptr && tl_batch_start->world_id == w.id() ? tl_batch_start : nullptr;
    const TweenSettings* s = (batch != nullptr && batch->settings_valid) ? batch->settings : find_settings(w, false);
    c = TweenClock{};
    sp = TweenSpec{};
    sp.duration = static_cast<float>(duration);
    sp.delay = static_cast<float>(spec.delay);
    sp.loop_delay = static_cast<float>(spec.loop_delay);
    sp.end_delay = static_cast<float>(spec.end_delay);
    c.loops = spec.loops;
    c.ease = static_cast<std::uint16_t>(spec.ease);
    c.loop = static_cast<std::uint8_t>(spec.loop);
    c.axis_mask = transform_lane ? spec.axis_mask : kAxisXYZ;
    if (transform_lane && spec.space == Space::World) c.channel_flags = static_cast<std::uint8_t>(c.channel_flags | kChanWorld);
    if (sp.loop_delay > 0) c.channel_flags = static_cast<std::uint8_t>(c.channel_flags | kChanHasLoopDelay);
    if (sp.end_delay > 0) c.channel_flags = static_cast<std::uint8_t>(c.channel_flags | kChanHasEndDelay);
    sp.tag = spec.tag;
    sp.group = spec.group;
    sp.own_time_scale = to_scale(spec.time_scale);
    sp.time_scale = combine_scales(sp.own_time_scale, combine_scales(group_scale_of(s, spec.group), world_scale_of(s)));
    if (sp.time_scale < 0 && spec.loops == -1) { why = "an endless tween with a negative time scale has no end to start from"; return false; }
    if (sp.time_scale < 0 && (spec.delay > 0 || spec.loop_delay > 0 || spec.end_delay > 0)) {
        why = "a tween with a negative time scale starts at its end and takes no delay";
        return false;
    }
    sp.keep = static_cast<std::uint16_t>(s != nullptr ? std::min<std::uint32_t>(s->keep_steps, 0xffffu) : kDefaultKeepSteps);
    if (spec.snap) c.flags = static_cast<std::uint8_t>(c.flags | kFlagSnap);
    if (spec.watched) c.flags = static_cast<std::uint8_t>(c.flags | kFlagWatched);
    if (spec.record_events) c.flags = static_cast<std::uint8_t>(c.flags | kFlagRecordEvents);
    if (!(sp.duration > 0) && sp.delay > 0) {
        c.flags = static_cast<std::uint8_t>(c.flags | kFlagInstant);
        sp.duration = sp.delay;
    } else if (!(sp.duration > 0) && sp.end_delay > 0) {
        c.flags = static_cast<std::uint8_t>(c.flags | kFlagInstant);
        c.channel_flags = static_cast<std::uint8_t>(c.channel_flags | kChanHoldingEnd);
        sp.duration = sp.end_delay;
    }
    const State* st = batch != nullptr ? batch->state : state_of(w);
    if (st != nullptr) {
        resolve_step(c, sp, st->base_hz);
        c.phase = (c.channel_flags & kChanHoldingEnd) != 0 ? core::LoopTime{1, hold_steps(static_cast<double>(sp.end_delay), st->base_hz)} : play_start(c, sp);
    } else {
        rescale(c, sp);
        c.phase = (c.channel_flags & kChanHoldingEnd) != 0 ? core::LoopTime{1, 0} : play_start(c, sp);
    }
    return true;
}

bool immediate(const TweenSpec& sp) noexcept { return !(sp.duration > 0); }

TweenEvents* events_of(ecs::World& w, ecs::Entity e) {
    if (!w.has<TweenEvents>(e) && !w.add(e, ecs::type_id<TweenEvents>())) return nullptr;
    return w.get<TweenEvents>(e);
}
void note_track(ecs::World& w, ecs::Entity e, std::uint8_t flags, std::uint32_t serial, Lane lane, std::uint8_t slot, TweenEventKind kind) {
    if ((flags & kFlagWatched) != 0) push_world_event(w, w.tick() + 1, e, serial, lane, slot, kind, 0);
    if ((flags & kFlagRecordEvents) != 0)
        if (TweenEvents* ev = events_of(w, e)) append_event(*ev, w.tick() + 1, serial, lane, slot, kind, 0);
}
void count_start(ecs::World& w) {
    if (tl_batch_start != nullptr && tl_batch_start->world_id == w.id()) {
        ++tl_batch_start->starts;
        return;
    }
    if (State* st = state_of(w)) st->starts.fetch_add(1, std::memory_order_relaxed);
}

void channels_bit(ecs::World& w, ecs::Entity e) {
    const TweenChannels* ch = w.get_read<TweenChannels>(e);
    bool running = false;
    if (ch != nullptr) for (const TweenChannelTrack& k : ch->tracks) running = running || ((k.clock.flags & kFlagActive) != 0 && (k.clock.flags & kFlagPaused) == 0);
    if (w.component_enabled(e, ecs::type_id<TweenChannels>()) != running) w.set_component_enabled(e, ecs::type_id<TweenChannels>(), running);
}

template <typename Track> ecs::TypeId lane_type() { return ecs::type_id<Track>(); }

template <typename Track> TweenChannelTrack to_channel_track(const Track& v, Lane lane) noexcept;
template <> TweenChannelTrack to_channel_track<TweenPosition>(const TweenPosition& v, Lane lane) noexcept {
    TweenChannelTrack c;
    c.clock = v.clock;
    c.clock.flags = static_cast<std::uint8_t>(c.clock.flags | kFlagActive);
    c.from = {v.from.x, v.from.y, v.from.z, 0};
    c.to = {v.to.x, v.to.y, v.to.z, 0};
    c.lane = static_cast<std::uint8_t>(lane);
    return c;
}
template <> TweenChannelTrack to_channel_track<TweenScale>(const TweenScale& v, Lane lane) noexcept {
    TweenChannelTrack c;
    c.clock = v.clock;
    c.clock.flags = static_cast<std::uint8_t>(c.clock.flags | kFlagActive);
    c.from = {v.from.x, v.from.y, v.from.z, 0};
    c.to = {v.to.x, v.to.y, v.to.z, 0};
    c.lane = static_cast<std::uint8_t>(lane);
    return c;
}
template <> TweenChannelTrack to_channel_track<TweenRotation>(const TweenRotation& v, Lane lane) noexcept {
    TweenChannelTrack c;
    c.clock = v.clock;
    c.clock.flags = static_cast<std::uint8_t>(c.clock.flags | kFlagActive);
    c.from = v.from;
    c.to = v.to;
    c.axis = v.axis;
    c.angle = v.angle;
    c.lane = static_cast<std::uint8_t>(lane);
    return c;
}

// Ensures a generated serial does not collide with any active track of the same lane on `e`.
std::uint32_t unique_lane_serial(const ecs::World& w, ecs::Entity e, Lane lane, std::uint32_t candidate, std::uint32_t skip_primary, std::size_t skip_slot) noexcept {
    auto clashes = [&](std::uint32_t s) -> bool {
        if (s == 0) return true;
        if (skip_primary == 0) {
            if (lane == Lane::Position && (w.component_enabled(e, ecs::type_id<TweenPosition>()) ||
                                           (w.has<TweenPosition>(e) && (w.get_read<TweenPosition>(e)->clock.flags & kFlagPaused) != 0)))
                if (const auto* sp = w.get_read<TweenPositionSpec>(e); sp != nullptr && sp->spec.serial == s) return true;
            if (lane == Lane::Rotation && (w.component_enabled(e, ecs::type_id<TweenRotation>()) ||
                                           (w.has<TweenRotation>(e) && (w.get_read<TweenRotation>(e)->clock.flags & kFlagPaused) != 0)))
                if (const auto* sp = w.get_read<TweenRotationSpec>(e); sp != nullptr && sp->spec.serial == s) return true;
            if (lane == Lane::Scale && (w.component_enabled(e, ecs::type_id<TweenScale>()) ||
                                        (w.has<TweenScale>(e) && (w.get_read<TweenScale>(e)->clock.flags & kFlagPaused) != 0)))
                if (const auto* sp = w.get_read<TweenScaleSpec>(e); sp != nullptr && sp->spec.serial == s) return true;
        }
        if (const auto* ch = w.get_read<TweenChannels>(e)) {
            if (const auto* cs = w.get_read<TweenChannelSpecs>(e)) {
                const std::size_t n = std::min(ch->tracks.size(), cs->specs.size());
                for (std::size_t i = 0; i < n; ++i)
                    if (i != skip_slot && ch->tracks[i].lane == static_cast<std::uint8_t>(lane) && (ch->tracks[i].clock.flags & kFlagActive) != 0 && cs->specs[i].serial == s)
                        return true;
            }
        }
        return false;
    };
    while (clashes(candidate)) candidate = candidate + 1u == 0 ? 1u : candidate + 1u;
    return candidate;
}

// A transform lane's start: kills overlapping tracks on the same lane, preserves disjoint-axis tracks (routing overflow to TweenChannels).
template <typename Track, typename End, typename From>
Handle start_transform(ecs::World& w, ecs::Entity e, Lane lane, TweenSpec sp, Track value, bool write_from, bool write_end_now, std::uint32_t serial, End&& end, From&& from) {
    using Cold = typename SpecOf<Track>::type;
    const ecs::TypeId track_tid = lane_type<Track>();
    const std::uint8_t new_mask = value.clock.axis_mask;
    Track* k = w.get<Track>(e);
    Cold* kc = k != nullptr ? w.get<Cold>(e) : nullptr;
    std::uint32_t previous = 0;
    bool primary_busy_disjoint = false;
    bool was_enabled = false;
    bool moved = false;
    if (k != nullptr) {
        previous = kc != nullptr ? kc->spec.serial : 0;
        const bool same_start = serial != 0 && serial == previous;
        const std::uint8_t old_flags = k->clock.flags;
        was_enabled = w.component_enabled(e, track_tid);
        const bool primary_live = was_enabled || (old_flags & kFlagPaused) != 0;
        if (primary_live) {
            if (same_start || (k->clock.axis_mask & new_mask) != 0) {
                if (!same_start) {
                    k->clock.flags = static_cast<std::uint8_t>(old_flags & ~kFlagPaused);
                    if (kc != nullptr) kc->spec.off_since = w.tick();
                    if (immediate(sp) && was_enabled) {
                        w.set_component_enabled(e, track_tid, false);
                        was_enabled = false;
                    }
                    if ((old_flags & (kFlagWatched | kFlagRecordEvents)) != 0) {
                        note_track(w, e, old_flags, previous, lane, 0, TweenEventKind::Killed);
                        if ((old_flags & kFlagRecordEvents) != 0) moved = true;
                    }
                }
            } else {
                primary_busy_disjoint = true;
            }
        }
    }
    // Check any active TweenChannels tracks on the same lane for axis overlap (or same serial).
    std::size_t reuse_slot = kMaxChannelTracks;
    if (w.get_read<TweenChannels>(e) != nullptr) {
        TweenChannels* ch = w.get<TweenChannels>(e);
        TweenChannelSpecs* cs = w.get<TweenChannelSpecs>(e);
        const std::size_t n = ch->tracks.size();
        for (std::size_t i = 0; i < n; ++i) {
            if (moved) {
                ch = w.get<TweenChannels>(e);
                cs = w.get<TweenChannelSpecs>(e);
                if (ch == nullptr || i >= ch->tracks.size()) break;
            }
            TweenChannelTrack& ct = ch->tracks[i];
            if (ct.lane != static_cast<std::uint8_t>(lane) || (ct.clock.flags & kFlagActive) == 0) continue;
            const std::uint32_t c_serial = cs != nullptr && i < cs->specs.size() ? cs->specs[i].serial : 0;
            const bool same_start = serial != 0 && serial == c_serial;
            if (same_start || (ct.clock.axis_mask & new_mask) != 0) {
                const std::uint8_t old_flags = ct.clock.flags;
                ct.clock.flags = static_cast<std::uint8_t>(old_flags & ~(kFlagActive | kFlagPaused));
                if (cs != nullptr && i < cs->specs.size()) cs->specs[i].off_since = w.tick();
                if (reuse_slot == kMaxChannelTracks) reuse_slot = i;
                if (!same_start && (old_flags & (kFlagWatched | kFlagRecordEvents)) != 0) {
                    note_track(w, e, old_flags, c_serial, lane, static_cast<std::uint8_t>(i + 1), TweenEventKind::Killed);
                    if ((old_flags & kFlagRecordEvents) != 0) moved = true;
                }
            }
        }
        if (w.has<TweenChannels>(e)) channels_bit(w, e);
    }

    if (immediate(sp)) {
        sp.serial = serial != 0 ? serial : unique_lane_serial(w, e, lane, next_serial(w.tick(), previous, e.id(), static_cast<std::uint32_t>(lane)), 0, kMaxChannelTracks);
        count_start(w);
        {
            const Carry carry(w, e, lane != Lane::Scale);
            end(*w.get<scene::Transform>(e), value);
        }
        note_track(w, e, value.clock.flags, sp.serial, lane, 0, TweenEventKind::Completed);
        return make_handle(w, e.id(), sp.serial, lane);
    }

    if ((value.clock.flags & kFlagRecordEvents) != 0 && !w.has<TweenEvents>(e)) {
        if (!w.add(e, ecs::type_id<TweenEvents>())) { fail("the entity's row cannot take TweenEvents"); return {}; }
        moved = true;
    }
    if ((value.clock.channel_flags & kChanWorld) != 0) {
        if (!w.has<TweenWorldSpace>(e)) {
            if (!w.add(e, ecs::type_id<TweenWorldSpace>())) { fail("the entity's row cannot take world-space tracking"); return {}; }
            moved = true;
        }
        ensure_world_driver(w);
    }

    if (!primary_busy_disjoint) {
        sp.serial = serial != 0 ? serial : unique_lane_serial(w, e, lane, next_serial(w.tick(), previous, e.id(), static_cast<std::uint32_t>(lane)), 1, kMaxChannelTracks);
        count_start(w);
        if (moved) {
            k = w.get<Track>(e);
            kc = k != nullptr ? w.get<Cold>(e) : nullptr;
        }
        if (k == nullptr) {
            if (!w.add(e, track_tid)) { fail("the entity's row cannot take the track"); return {}; }
            if (!w.has<Cold>(e) && !w.add(e, ecs::type_id<Cold>())) { fail("the entity's row cannot take the track"); return {}; }
            k = w.get<Track>(e);
            kc = w.get<Cold>(e);
            was_enabled = false;
        } else if (kc == nullptr) {
            if (!w.add(e, ecs::type_id<Cold>())) { fail("the entity's row cannot take the track"); return {}; }
            k = w.get<Track>(e);
            kc = w.get<Cold>(e);
        }
        *k = value;
        kc->spec = sp;
        if (!was_enabled) w.set_component_enabled(e, track_tid, true);
        const Carry carry(w, e, lane != Lane::Scale && (write_end_now || write_from));
        if (write_end_now) end(*w.get<scene::Transform>(e), *k);
        else if (write_from) from(*w.get<scene::Transform>(e), *k);
        return make_handle(w, e.id(), sp.serial, lane);
    }

    // Disjoint concurrent track on the same lane: place in TweenChannels.
    TweenChannels* ch = w.get<TweenChannels>(e);
    TweenChannelSpecs* cs = w.get<TweenChannelSpecs>(e);
    std::size_t slot = reuse_slot;
    if (ch != nullptr && slot == kMaxChannelTracks) {
        for (std::size_t i = 0; i < ch->tracks.size(); ++i)
            if ((ch->tracks[i].clock.flags & kFlagActive) == 0) { slot = i; break; }
        if (slot == kMaxChannelTracks) slot = ch->tracks.size();
    } else if (ch == nullptr) {
        slot = 0;
    }
    if (slot >= kMaxChannelTracks) { fail("the entity holds too many concurrent channel tracks"); return {}; }
    const std::uint32_t prev_c = cs != nullptr && slot < cs->specs.size() ? cs->specs[slot].serial : previous;
    sp.serial = serial != 0 ? serial
                            : unique_lane_serial(w, e, lane, next_serial(w.tick(), prev_c, e.id(), static_cast<std::uint32_t>(lane) + 4u * static_cast<std::uint32_t>(slot + 1)),
                                                 0, slot);
    count_start(w);
    if (ch == nullptr) {
        if (!w.add(e, ecs::type_id<TweenChannels>())) { fail("the entity's row cannot take TweenChannels"); return {}; }
        if (!w.has<TweenChannelSpecs>(e) && !w.add(e, ecs::type_id<TweenChannelSpecs>())) { fail("the entity's row cannot take TweenChannelSpecs"); return {}; }
    } else if (cs == nullptr) {
        if (!w.add(e, ecs::type_id<TweenChannelSpecs>())) { fail("the entity's row cannot take TweenChannelSpecs"); return {}; }
    }
    ch = w.get<TweenChannels>(e);
    cs = w.get<TweenChannelSpecs>(e);
    while (cs->specs.size() > ch->tracks.size()) cs->specs.pop_back();
    while (cs->specs.size() < ch->tracks.size()) cs->specs.push_back(TweenSpec{});
    const TweenChannelTrack ct = to_channel_track(value, lane);
    if (slot == ch->tracks.size()) {
        ch->tracks.push_back(ct);
        cs->specs.push_back(sp);
    } else {
        ch->tracks[slot] = ct;
        cs->specs[slot] = sp;
    }
    if (!w.component_enabled(e, ecs::type_id<TweenChannels>())) w.set_component_enabled(e, ecs::type_id<TweenChannels>(), true);
    const Carry carry(w, e, lane != Lane::Scale && (write_end_now || write_from));
    if (write_end_now) end(*w.get<scene::Transform>(e), value);
    else if (write_from) from(*w.get<scene::Transform>(e), value);
    return make_handle(w, e.id(), sp.serial, lane);
}

const scene::Transform* transform_of(ecs::World& w, ecs::Entity e) {
    if (!w.alive(e)) { fail("the entity is not alive"); return nullptr; }
    scene::lead_transform(w, e);
    const scene::Transform* t = w.get_read<scene::Transform>(e);
    if (t == nullptr) fail("the entity has no Transform");
    return t;
}

Handle vec_start(ecs::World& w, ecs::Entity e, schema::Vec3 to, const Spec& spec, Lane lane, std::uint32_t serial) {
    const scene::Transform* t = transform_of(w, e);
    if (t == nullptr) return {};
    if (!finite3(to)) { fail("the target is not finite"); return {}; }
    if (spec.from_to && !finite_val(spec.from_value, 3)) { fail("the explicit start value is not finite"); return {}; }
    const bool is_world = spec.space == Space::World;
    const ParentWorld pw = is_world ? parent_world_of(w, e) : ParentWorld{};
    const schema::Vec3 current = lane == Lane::Position
                                     ? (is_world ? world_point(pw, t->position) : t->position)
                                     : (is_world ? world_scale(pw, t->scale) : t->scale);
    schema::Vec3 from = spec.from_to ? schema::Vec3{static_cast<float>(spec.from_value.v[0]), static_cast<float>(spec.from_value.v[1]), static_cast<float>(spec.from_value.v[2])}
                                     : current;
    schema::Vec3 target = spec.relative ? schema::Vec3{from.x + to.x, from.y + to.y, from.z + to.z} : to;
    if (spec.from) std::swap(from, target);
    TweenClock c;
    TweenSpec sp;
    const char* why = nullptr;
    if (!prepare(w, spec, length3_masked(from, target, spec.axis_mask), true, c, sp, why)) { fail(why); return {}; }
    const bool write_from = spec.from || (spec.from_to && !(spec.delay > 0) && sp.time_scale >= 0);
    const bool write_end_now = (c.channel_flags & kChanHoldingEnd) != 0;
    if (lane == Lane::Position) {
        TweenPosition k{c, from, target};
        return start_transform<TweenPosition>(
            w, e, lane, sp, k, write_from, write_end_now, serial,
            [is_world, pw](scene::Transform& tr, const TweenPosition& v) {
                const schema::Vec3 val = vec_end(v.clock, v.from, v.to, end_loops(v.clock, core::LoopTime{}));
                if (is_world) write_pos_world(pw, tr, v.clock, val);
                else write_vec_masked(tr.position, val, v.clock.axis_mask);
            },
            [is_world, pw](scene::Transform& tr, const TweenPosition& v) {
                const schema::Vec3 val = vec_at(v.clock, v.from, v.to, Sample{});
                if (is_world) write_pos_world(pw, tr, v.clock, val);
                else write_vec_masked(tr.position, val, v.clock.axis_mask);
            });
    }
    TweenScale k{c, from, target};
    return start_transform<TweenScale>(
        w, e, lane, sp, k, write_from, write_end_now, serial,
        [is_world, pw](scene::Transform& tr, const TweenScale& v) {
            const schema::Vec3 val = vec_end(v.clock, v.from, v.to, end_loops(v.clock, core::LoopTime{}));
            if (is_world) write_scale_world(pw, tr, v.clock, val);
            else write_vec_masked(tr.scale, val, v.clock.axis_mask);
        },
        [is_world, pw](scene::Transform& tr, const TweenScale& v) {
            const schema::Vec3 val = vec_at(v.clock, v.from, v.to, Sample{});
            if (is_world) write_scale_world(pw, tr, v.clock, val);
            else write_vec_masked(tr.scale, val, v.clock.axis_mask);
        });
}

Handle start_rotation(ecs::World& w, ecs::Entity e, TweenRotation k, const Spec& spec, double span, std::uint32_t serial) {
    TweenClock c;
    TweenSpec sp;
    const char* why = nullptr;
    if (!prepare(w, spec, span, true, c, sp, why)) { fail(why); return {}; }
    if ((k.clock.flags & kFlagEuler) != 0) c.flags = static_cast<std::uint8_t>(c.flags | kFlagEuler);
    k.clock = c;
    const bool is_world = spec.space == Space::World;
    const ParentWorld pw = is_world ? parent_world_of(w, e) : ParentWorld{};
    const bool write_from = spec.from || (spec.from_to && !(spec.delay > 0) && sp.time_scale >= 0);
    const bool write_end_now = (c.channel_flags & kChanHoldingEnd) != 0;
    return start_transform<TweenRotation>(
        w, e, Lane::Rotation, sp, k, write_from, write_end_now, serial,
        [is_world, pw](scene::Transform& tr, const TweenRotation& v) {
            const std::int64_t n = end_loops(v.clock, core::LoopTime{});
            if (is_world) write_rot_world_end(pw, tr, v.clock, v.from, v.to, v.axis, v.angle, n);
            else write_rot_local_end(tr, v.clock, v.from, v.to, v.axis, v.angle, n);
        },
        [is_world, pw](scene::Transform& tr, const TweenRotation& v) {
            if (is_world) write_rot_world(pw, tr, v.clock, v.from, v.to, v.axis, v.angle, Sample{});
            else write_rot_local(tr, v.clock, v.from, v.to, v.axis, v.angle, Sample{});
        });
}

// --- tracks named by handle ----------------------------------------------------------------------------------------------

struct Ref {
    ecs::Entity e;
    Lane lane = Lane::Position;
    std::uint8_t slot = 0;
    TweenClock* clock = nullptr;
    TweenSpec* spec = nullptr;
    void* track = nullptr;
    bool is_channel = false;
    bool running = false;
};

bool running_bit(const ecs::World& w, ecs::Entity e, Lane lane) noexcept {
    switch (lane) {
        case Lane::Position: return w.component_enabled(e, ecs::type_id<TweenPosition>());
        case Lane::Rotation: return w.component_enabled(e, ecs::type_id<TweenRotation>());
        case Lane::Scale: return w.component_enabled(e, ecs::type_id<TweenScale>());
        default: return false;
    }
}

bool resolve_channel(ecs::World& w, ecs::Entity e, Handle h, Ref& out, bool write) {
    TweenChannels* ch = write ? w.get<TweenChannels>(e) : const_cast<TweenChannels*>(w.get_read<TweenChannels>(e));
    TweenChannelSpecs* cs = write ? w.get<TweenChannelSpecs>(e) : const_cast<TweenChannelSpecs*>(w.get_read<TweenChannelSpecs>(e));
    if (ch == nullptr || cs == nullptr) return false;
    const std::size_t n = std::min(ch->tracks.size(), cs->specs.size());
    for (std::size_t i = 0; i < n; ++i) {
        if (ch->tracks[i].lane == static_cast<std::uint8_t>(h.lane) && (ch->tracks[i].clock.flags & kFlagActive) != 0 && cs->specs[i].serial == h.serial) {
            TweenChannelTrack& k = ch->tracks[i];
            out.slot = static_cast<std::uint8_t>(i + 1);
            out.clock = &k.clock;
            out.spec = &cs->specs[i];
            out.track = &k;
            out.is_channel = true;
            out.running = (k.clock.flags & kFlagPaused) == 0;
            return true;
        }
    }
    return false;
}

// The track of a handle when it is running or paused; `write` takes write access (stamps the column).
bool resolve(ecs::World& w, Handle h, Ref& out, bool write) {
    if (!own_handle(w, h)) return false;
    if (h.lane == Lane::Delay) {
        const ecs::Entity se = find_settings_entity(w);
        if (!se.valid()) return false;
        TweenDelays* dl = write ? w.get<TweenDelays>(se) : const_cast<TweenDelays*>(w.get_read<TweenDelays>(se));
        if (dl == nullptr) return false;
        for (std::size_t i = 0; i < dl->tracks.size(); ++i) {
            TweenDelayTrack& t = dl->tracks[i];
            if (t.spec.serial != h.serial || (t.clock.flags & kFlagActive) == 0) continue;
            out = Ref{};
            out.e = se;
            out.lane = Lane::Delay;
            out.slot = static_cast<std::uint8_t>(i);
            out.clock = &t.clock;
            out.spec = &t.spec;
            out.track = &t;
            out.running = (t.clock.flags & kFlagPaused) == 0;
            return true;
        }
        return false;
    }
    const ecs::Entity e = ecs::Entity::from_id(h.owner);
    if (!w.alive(e)) return false;
    out = Ref{};
    out.e = e;
    out.lane = h.lane;
    auto pick = [&](auto* k, auto* kc) -> bool {
        if (k == nullptr || kc == nullptr || kc->spec.serial != h.serial) return false;
        out.clock = &k->clock;
        out.spec = &kc->spec;
        out.track = k;
        out.running = running_bit(w, e, h.lane);
        return out.running || (k->clock.flags & kFlagPaused) != 0;
    };
    switch (h.lane) {
        case Lane::Position:
            if (pick(write ? w.get<TweenPosition>(e) : const_cast<TweenPosition*>(w.get_read<TweenPosition>(e)),
                     write ? w.get<TweenPositionSpec>(e) : const_cast<TweenPositionSpec*>(w.get_read<TweenPositionSpec>(e))))
                return true;
            return resolve_channel(w, e, h, out, write);
        case Lane::Rotation:
            if (pick(write ? w.get<TweenRotation>(e) : const_cast<TweenRotation*>(w.get_read<TweenRotation>(e)),
                     write ? w.get<TweenRotationSpec>(e) : const_cast<TweenRotationSpec*>(w.get_read<TweenRotationSpec>(e))))
                return true;
            return resolve_channel(w, e, h, out, write);
        case Lane::Scale:
            if (pick(write ? w.get<TweenScale>(e) : const_cast<TweenScale*>(w.get_read<TweenScale>(e)),
                     write ? w.get<TweenScaleSpec>(e) : const_cast<TweenScaleSpec*>(w.get_read<TweenScaleSpec>(e))))
                return true;
            return resolve_channel(w, e, h, out, write);
        case Lane::Field: {
            TweenFields* f = write ? w.get<TweenFields>(e) : const_cast<TweenFields*>(w.get_read<TweenFields>(e));
            TweenFieldSpecs* fs = write ? w.get<TweenFieldSpecs>(e) : const_cast<TweenFieldSpecs*>(w.get_read<TweenFieldSpecs>(e));
            if (f == nullptr || fs == nullptr) return false;
            const std::size_t n = std::min(f->tracks.size(), fs->specs.size());
            std::size_t at = n;
            for (std::size_t i = 0; i < n; ++i)
                if (fs->specs[i].serial == h.serial && (f->tracks[i].clock.flags & kFlagActive) != 0) { at = i; break; }
            if (at == n) return false;
            TweenFieldTrack& k = f->tracks[at];
            out.slot = static_cast<std::uint8_t>(at);
            out.clock = &k.clock;
            out.spec = &fs->specs[at];
            out.track = &k;
            out.running = (k.clock.flags & kFlagPaused) == 0;
            return true;
        }
        case Lane::Delay:
        case Lane::Stage:
            return false;
    }
    return false;
}

void fields_bit(ecs::World& w, ecs::Entity e) {
    const TweenFields* f = w.get_read<TweenFields>(e);
    bool running = false;
    if (f != nullptr) for (const TweenFieldTrack& k : f->tracks) running = running || ((k.clock.flags & kFlagActive) != 0 && (k.clock.flags & kFlagPaused) == 0);
    if (w.component_enabled(e, ecs::type_id<TweenFields>()) != running) w.set_component_enabled(e, ecs::type_id<TweenFields>(), running);
}

void delays_bit(ecs::World& w, ecs::Entity e) {
    const TweenDelays* dl = w.get_read<TweenDelays>(e);
    bool running = false;
    if (dl != nullptr) for (const TweenDelayTrack& k : dl->tracks) running = running || ((k.clock.flags & kFlagActive) != 0 && (k.clock.flags & kFlagPaused) == 0);
    if (w.component_enabled(e, ecs::type_id<TweenDelays>()) != running) w.set_component_enabled(e, ecs::type_id<TweenDelays>(), running);
}

void set_running(ecs::World& w, Ref& r, bool on) {
    if (r.is_channel) {
        channels_bit(w, r.e);
    } else {
        switch (r.lane) {
            case Lane::Position: w.set_component_enabled(r.e, ecs::type_id<TweenPosition>(), on); break;
            case Lane::Rotation: w.set_component_enabled(r.e, ecs::type_id<TweenRotation>(), on); break;
            case Lane::Scale: w.set_component_enabled(r.e, ecs::type_id<TweenScale>(), on); break;
            case Lane::Field: fields_bit(w, r.e); break;
            case Lane::Delay: delays_bit(w, r.e); break;
            case Lane::Stage: break;
        }
    }
    r.running = on;
}

void write_point(ecs::World& w, Ref& r, Sample p) {
    if (r.lane == Lane::Delay || r.lane == Lane::Stage) return;
    if (r.lane == Lane::Field) {
        auto& k = *static_cast<TweenFieldTrack*>(r.track);
        const Carry carry(w, r.e, k.type == ecs::type_id<scene::Transform>());
        if (void* comp = w.get(r.e, k.type)) field_write_at(comp, k, p);
        return;
    }
    const Carry carry(w, r.e, r.lane != Lane::Scale);
    scene::Transform* t = w.get<scene::Transform>(r.e);
    if (t == nullptr) return;
    const bool is_world = (r.clock->channel_flags & kChanWorld) != 0;
    const ParentWorld pw = is_world ? parent_world_of(w, r.e) : ParentWorld{};
    if (r.is_channel) {
        auto& k = *static_cast<TweenChannelTrack*>(r.track);
        const schema::Vec3 f{k.from.x, k.from.y, k.from.z}, to{k.to.x, k.to.y, k.to.z};
        if (r.lane == Lane::Position) {
            const schema::Vec3 v = vec_at(k.clock, f, to, p);
            if (is_world) write_pos_world(pw, *t, k.clock, v);
            else write_vec_masked(t->position, v, k.clock.axis_mask);
        } else if (r.lane == Lane::Scale) {
            const schema::Vec3 v = vec_at(k.clock, f, to, p);
            if (is_world) write_scale_world(pw, *t, k.clock, v);
            else write_vec_masked(t->scale, v, k.clock.axis_mask);
        } else {
            if (is_world) write_rot_world(pw, *t, k.clock, k.from, k.to, k.axis, k.angle, p);
            else write_rot_local(*t, k.clock, k.from, k.to, k.axis, k.angle, p);
        }
        return;
    }
    if (r.lane == Lane::Position) {
        auto& k = *static_cast<TweenPosition*>(r.track);
        const schema::Vec3 v = vec_at(k.clock, k.from, k.to, p);
        if (is_world) write_pos_world(pw, *t, k.clock, v);
        else write_vec_masked(t->position, v, k.clock.axis_mask);
    } else if (r.lane == Lane::Scale) {
        auto& k = *static_cast<TweenScale*>(r.track);
        const schema::Vec3 v = vec_at(k.clock, k.from, k.to, p);
        if (is_world) write_scale_world(pw, *t, k.clock, v);
        else write_vec_masked(t->scale, v, k.clock.axis_mask);
    } else {
        auto& k = *static_cast<TweenRotation*>(r.track);
        if (is_world) write_rot_world(pw, *t, k.clock, k.from, k.to, k.axis, k.angle, p);
        else write_rot_local(*t, k.clock, k.from, k.to, k.axis, k.angle, p);
    }
}

void write_end_value(ecs::World& w, Ref& r, std::int64_t loops) {
    if (r.lane == Lane::Delay) return;
    if (r.lane == Lane::Field) {
        auto& k = *static_cast<TweenFieldTrack*>(r.track);
        const Carry carry(w, r.e, k.type == ecs::type_id<scene::Transform>());
        if (void* comp = w.get(r.e, k.type)) field_write_end(comp, k, loops);
        return;
    }
    const Carry carry(w, r.e, r.lane != Lane::Scale);
    scene::Transform* t = w.get<scene::Transform>(r.e);
    if (t == nullptr) return;
    const bool is_world = (r.clock->channel_flags & kChanWorld) != 0;
    const ParentWorld pw = is_world ? parent_world_of(w, r.e) : ParentWorld{};
    if (r.is_channel) {
        auto& k = *static_cast<TweenChannelTrack*>(r.track);
        const schema::Vec3 f{k.from.x, k.from.y, k.from.z}, to{k.to.x, k.to.y, k.to.z};
        if (r.lane == Lane::Position) {
            const schema::Vec3 v = vec_end(k.clock, f, to, loops);
            if (is_world) write_pos_world(pw, *t, k.clock, v);
            else write_vec_masked(t->position, v, k.clock.axis_mask);
        } else if (r.lane == Lane::Scale) {
            const schema::Vec3 v = vec_end(k.clock, f, to, loops);
            if (is_world) write_scale_world(pw, *t, k.clock, v);
            else write_vec_masked(t->scale, v, k.clock.axis_mask);
        } else {
            if (is_world) write_rot_world_end(pw, *t, k.clock, k.from, k.to, k.axis, k.angle, loops);
            else write_rot_local_end(*t, k.clock, k.from, k.to, k.axis, k.angle, loops);
        }
        return;
    }
    if (r.lane == Lane::Position) {
        auto& k = *static_cast<TweenPosition*>(r.track);
        const schema::Vec3 v = vec_end(k.clock, k.from, k.to, loops);
        if (is_world) write_pos_world(pw, *t, k.clock, v);
        else write_vec_masked(t->position, v, k.clock.axis_mask);
    } else if (r.lane == Lane::Scale) {
        auto& k = *static_cast<TweenScale*>(r.track);
        const schema::Vec3 v = vec_end(k.clock, k.from, k.to, loops);
        if (is_world) write_scale_world(pw, *t, k.clock, v);
        else write_vec_masked(t->scale, v, k.clock.axis_mask);
    } else {
        auto& k = *static_cast<TweenRotation*>(r.track);
        if (is_world) write_rot_world_end(pw, *t, k.clock, k.from, k.to, k.axis, k.angle, loops);
        else write_rot_local_end(*t, k.clock, k.from, k.to, k.axis, k.angle, loops);
    }
}

// Ends a track: off, not paused, clears holds, the field/channel/delay slot free, the event recorded for watched or opted-in tracks.
void end_track(ecs::World& w, Ref& r, TweenEventKind kind) {
    const std::uint8_t flags = r.clock->flags;
    r.clock->flags = static_cast<std::uint8_t>(flags & ~(kFlagPaused | ((r.lane == Lane::Field || r.lane == Lane::Delay || r.is_channel) ? kFlagActive : 0)));
    if ((r.clock->channel_flags & (kChanHoldingLoop | kChanHoldingEnd)) != 0) r.clock->phase.fraction = 0;
    r.clock->channel_flags = static_cast<std::uint8_t>(r.clock->channel_flags & ~(kChanHoldingLoop | kChanHoldingEnd));
    r.spec->off_since = w.tick();
    set_running(w, r, false);
    const ecs::Entity ev_e = r.lane == Lane::Delay ? ecs::kNullEntity : r.e;
    const std::uint8_t ev_slot = r.lane == Lane::Delay ? std::uint8_t{0} : r.slot;
    note_track(w, ev_e, flags, r.spec->serial, r.lane, ev_slot, kind);
}

bool apply(ecs::World& w, Ref& r, Control c, double argument) {
    TweenClock& k = *r.clock;
    TweenSpec& sp = *r.spec;
    const std::uint64_t ev_owner = r.lane == Lane::Delay ? std::uint64_t{0} : r.e.id();
    const std::uint8_t ev_slot = r.lane == Lane::Delay ? std::uint8_t{0} : r.slot;
    switch (c) {
        case Control::Pause: {
            const bool was_running = r.running;
            k.flags = static_cast<std::uint8_t>(k.flags | kFlagPaused);
            set_running(w, r, false);
            if (was_running && (k.flags & kFlagWatched) != 0) notify_managed_control(w, ev_owner, sp.serial, r.lane, ev_slot, 6);
            return true;
        }
        case Control::Resume: {
            const bool was_running = r.running;
            k.flags = static_cast<std::uint8_t>(k.flags & ~kFlagPaused);
            set_running(w, r, true);
            if (!was_running && (k.flags & kFlagWatched) != 0) notify_managed_control(w, ev_owner, sp.serial, r.lane, ev_slot, 7);
            return true;
        }
        case Control::Rewind: {
            const bool was_running = r.running;
            k.channel_flags = static_cast<std::uint8_t>(k.channel_flags & ~(kChanHoldingLoop | kChanHoldingEnd));
            k.phase = start_phase(k, sp);
            if ((k.flags & kFlagInstant) == 0) write_point(w, r, point_at(k, core::LoopTime{}));
            k.flags = static_cast<std::uint8_t>(k.flags | kFlagPaused);
            set_running(w, r, false);
            if (was_running && (k.flags & kFlagWatched) != 0) notify_managed_control(w, ev_owner, sp.serial, r.lane, ev_slot, 6);
            return true;
        }
        case Control::Restart: {
            const bool was_running = r.running;
            k.channel_flags = static_cast<std::uint8_t>(k.channel_flags & ~(kChanHoldingLoop | kChanHoldingEnd));
            if ((k.flags & kFlagInstant) != 0 && !(sp.delay > 0) && sp.end_delay > 0) {
                k.channel_flags = static_cast<std::uint8_t>(k.channel_flags | kChanHoldingEnd);
                k.phase = core::LoopTime{1, hold_steps(static_cast<double>(sp.end_delay), k.step_hz != 0 ? k.step_hz : 30u)};
                write_end_value(w, r, 1);
            } else {
                k.phase = play_start(k, sp);
                if ((k.flags & kFlagInstant) == 0 && (k.flags & kFlagReverse) == 0) write_point(w, r, point_at(k, core::LoopTime{}));
                else if ((k.flags & kFlagInstant) == 0) write_end_value(w, r, end_loops(k, k.phase));
            }
            k.flags = static_cast<std::uint8_t>(k.flags & ~kFlagPaused);
            set_running(w, r, true);
            if (!was_running && (k.flags & kFlagWatched) != 0) notify_managed_control(w, ev_owner, sp.serial, r.lane, ev_slot, 7);
            return true;
        }
        case Control::Complete:
            write_end_value(w, r, end_loops(k, k.phase));
            record_managed_end(w, ev_owner, sp.serial, r.lane, 3);
            end_track(w, r, TweenEventKind::Completed);
            return true;
        case Control::Kill:
            record_managed_end(w, ev_owner, sp.serial, r.lane, 4);
            end_track(w, r, TweenEventKind::Killed);
            return true;
        case Control::Seek: {
            if (!std::isfinite(argument) || argument < 0) { fail("a seek to a negative or non-finite time"); return false; }
            k.channel_flags = static_cast<std::uint8_t>(k.channel_flags & ~(kChanHoldingLoop | kChanHoldingEnd));
            const std::uint32_t hz = k.step_hz != 0 ? k.step_hz : (state_of(w) != nullptr ? state_of(w)->base_hz : 30u);
            if ((k.channel_flags & (kChanHasLoopDelay | kChanHasEndDelay)) != 0 && (k.flags & kFlagInstant) == 0) {
                const double dur = static_cast<double>(sp.duration);
                const double ld = static_cast<double>(sp.loop_delay);
                const double ed = static_cast<double>(sp.end_delay);
                const double del = static_cast<double>(sp.delay);
                if (argument < del) {
                    const core::LoopTime played = core::loop_time(argument / dur);
                    k.phase = core::advanced(start_phase(k, sp), core::LoopStep{played.loops, played.fraction});
                    return true;
                }
                const double after_del = argument - del;
                const double stride = dur + ld;
                const auto loop_idx = stride > 0 ? core::saturate_cast<std::int64_t>(std::floor(after_del / stride)) : std::int64_t{0};
                if (k.loops > 0 && loop_idx >= k.loops) {
                    const double loops_end = static_cast<double>(k.loops) * dur + static_cast<double>(k.loops - 1) * ld;
                    const double into_end = after_del - loops_end;
                    if (into_end < ed) {
                        k.phase = core::LoopTime{k.loops, hold_steps(ed - into_end, hz)};
                        k.channel_flags = static_cast<std::uint8_t>(k.channel_flags | kChanHoldingEnd);
                        write_end_value(w, r, k.loops);
                    } else {
                        write_end_value(w, r, k.loops);
                        record_managed_end(w, ev_owner, sp.serial, r.lane, 3);
                        end_track(w, r, TweenEventKind::Completed);
                    }
                    return true;
                }
                const double in_stride = after_del - static_cast<double>(loop_idx) * stride;
                if (in_stride < dur) {
                    k.phase = core::advanced(core::LoopTime{loop_idx, 0}, core::LoopStep{0, core::loop_time(in_stride / dur).fraction});
                    write_point(w, r, point_at(k, k.phase));
                    return true;
                }
                if (k.loops > 0 && loop_idx + 1 >= k.loops) {
                    const double into_end = in_stride - dur;
                    if (into_end < ed) {
                        k.phase = core::LoopTime{k.loops, hold_steps(ed - into_end, hz)};
                        k.channel_flags = static_cast<std::uint8_t>(k.channel_flags | kChanHoldingEnd);
                        write_end_value(w, r, k.loops);
                    } else {
                        write_end_value(w, r, k.loops);
                        record_managed_end(w, ev_owner, sp.serial, r.lane, 3);
                        end_track(w, r, TweenEventKind::Completed);
                    }
                    return true;
                }
                k.phase = core::LoopTime{loop_idx + 1, hold_steps(stride - in_stride, hz)};
                k.channel_flags = static_cast<std::uint8_t>(k.channel_flags | kChanHoldingLoop);
                write_end_value(w, r, loop_idx + 1);
                return true;
            }
            // seconds of the whole play, the delay included (an instant track's duration is its delay)
            const core::LoopTime played = core::loop_time(argument / static_cast<double>(sp.duration));
            k.phase = (k.flags & kFlagInstant) != 0 ? played : core::advanced(start_phase(k, sp), core::LoopStep{played.loops, played.fraction});
            const std::int64_t last = (k.flags & kFlagInstant) != 0 ? 1 : k.loops;
            const bool done = last > 0 && k.phase.loops >= last;
            if (done && (k.flags & kFlagReverse) != 0) {
                k.phase = core::LoopTime{last, 0};
                write_end_value(w, r, end_loops(k, k.phase));
            } else if (done) {
                write_end_value(w, r, end_loops(k, k.phase));
                record_managed_end(w, ev_owner, sp.serial, r.lane, 3);
                end_track(w, r, TweenEventKind::Completed);
            } else if (k.phase.loops >= 0 && (k.flags & kFlagInstant) == 0) {
                write_point(w, r, point_at(k, k.phase));
            }
            return true;
        }
        case Control::TimeScale: {
            if (!std::isfinite(argument)) { fail("a time scale that is not finite"); return false; }
            const std::int64_t own = to_scale(argument);
            const TweenSettings* s = find_settings(w, false);
            const std::int64_t combined = combine_scales(own, combine_scales(group_scale_of(s, sp.group), world_scale_of(s)));
            if (combined < 0 && (k.loops < 0 || sp.delay > 0 || sp.loop_delay > 0 || sp.end_delay > 0)) {
                fail("a negative time scale is refused on an endless or delayed track");
                return false;
            }
            sp.own_time_scale = own;
            sp.time_scale = combined;
            rescale(k, sp);
            return true;
        }
    }
    return false;
}

// Solve `from` analytically only for a forward single-loop Restart track with 1 - alpha > 1e-4; otherwise restart from `cur`.
bool can_solve_retarget(const TweenClock& c, bool restart_clock, bool holding, double alpha) noexcept {
    return !restart_clock && !holding && (c.flags & kFlagReverse) == 0 && c.loops == 1 &&
           c.loop == static_cast<std::uint8_t>(Loop::Restart) && (1.0 - alpha) > 1e-4;
}

void retarget_vec3_track(TweenClock& c, schema::Vec3& from, schema::Vec3& to, schema::Vec3 new_to, bool restart_clock) noexcept {
    if ((c.flags & kFlagInstant) != 0 || c.phase.loops < 0) {
        to = new_to;
        if (restart_clock) {
            c.channel_flags = static_cast<std::uint8_t>(c.channel_flags & ~(kChanHoldingLoop | kChanHoldingEnd));
            c.phase = core::LoopTime{};
        }
        return;
    }
    schema::Vec3 cur;
    double alpha = 0;
    const bool holding = (c.channel_flags & (kChanHoldingLoop | kChanHoldingEnd)) != 0;
    if ((c.channel_flags & kChanHoldingEnd) != 0) {
        cur = vec_end(c, from, to, end_loops(c, c.phase));
    } else if ((c.channel_flags & kChanHoldingLoop) != 0) {
        cur = vec_end(c, from, to, c.phase.loops > 0 ? c.phase.loops : 1);
    } else {
        const Sample p = point_at(c, c.phase);
        cur = vec_at_raw(c, from, to, p);
        alpha = static_cast<double>(p.eased) + (c.loop == static_cast<std::uint8_t>(Loop::Incremental) ? static_cast<double>(p.loop) : 0.0);
    }
    if (can_solve_retarget(c, restart_clock, holding, alpha)) {
        const double rem = 1.0 - alpha;
        from = {static_cast<float>((D(cur.x) - D(new_to.x) * alpha) / rem),
                static_cast<float>((D(cur.y) - D(new_to.y) * alpha) / rem),
                static_cast<float>((D(cur.z) - D(new_to.z) * alpha) / rem)};
        to = new_to;
        return;
    }
    from = cur;
    to = new_to;
    c.channel_flags = static_cast<std::uint8_t>(c.channel_flags & ~(kChanHoldingLoop | kChanHoldingEnd));
    c.phase = core::LoopTime{};
}

void retarget_quat_track(TweenClock& c, schema::Quat& from, schema::Quat& to, schema::Vec3& axis, float& angle, schema::Quat new_to, bool restart_clock) noexcept {
    if ((c.flags & kFlagInstant) != 0 || c.phase.loops < 0) {
        to = new_to;
        if (D(from.x) * D(to.x) + D(from.y) * D(to.y) + D(from.z) * D(to.z) + D(from.w) * D(to.w) < 0) to = {-to.x, -to.y, -to.z, -to.w};
        shortest_turn(from, to, axis, angle);
        if (restart_clock) {
            c.channel_flags = static_cast<std::uint8_t>(c.channel_flags & ~(kChanHoldingLoop | kChanHoldingEnd));
            c.phase = core::LoopTime{};
        }
        return;
    }
    const TweenRotation snap{c, from, to, axis, angle};
    schema::Quat q_cur;
    double alpha = 0;
    const bool holding = (c.channel_flags & (kChanHoldingLoop | kChanHoldingEnd)) != 0;
    if ((c.channel_flags & kChanHoldingEnd) != 0) {
        q_cur = rotation_end(snap, end_loops(c, c.phase));
    } else if ((c.channel_flags & kChanHoldingLoop) != 0) {
        q_cur = rotation_end(snap, c.phase.loops > 0 ? c.phase.loops : 1);
    } else {
        const Sample p = point_at(c, c.phase);
        q_cur = quat_normalize(rotation_at(snap, p));
        alpha = static_cast<double>(p.eased) + (c.loop == static_cast<std::uint8_t>(Loop::Incremental) ? static_cast<double>(p.loop) : 0.0);
    }
    schema::Vec3 rem_axis{0, 1, 0};
    float rem_angle = 0;
    shortest_turn(q_cur, new_to, rem_axis, rem_angle);
    schema::Quat aligned = new_to;
    if (D(q_cur.x) * D(aligned.x) + D(q_cur.y) * D(aligned.y) + D(q_cur.z) * D(aligned.z) + D(q_cur.w) * D(aligned.w) < 0)
        aligned = {-aligned.x, -aligned.y, -aligned.z, -aligned.w};
    if (can_solve_retarget(c, restart_clock, holding, alpha)) {
        const double total = static_cast<double>(rem_angle) / (1.0 - alpha);
        from = quat_normalize(quat_mul(q_cur, quat_axis_angle(rem_axis, -alpha * total)));
        to = aligned;
        axis = rem_axis;
        angle = static_cast<float>(total);
        return;
    }
    from = q_cur;
    to = aligned;
    axis = rem_axis;
    angle = rem_angle;
    c.channel_flags = static_cast<std::uint8_t>(c.channel_flags & ~(kChanHoldingLoop | kChanHoldingEnd));
    c.phase = core::LoopTime{};
}

void retarget_field_track(TweenFieldTrack& k, Value new_to, bool restart_clock) noexcept {
    constexpr double kPi = 3.14159265358979323846;
    const auto kind = static_cast<schema::Kind>(k.kind);
    if ((k.clock.flags & kFlagInstant) != 0 || k.clock.phase.loops < 0) {
        for (std::uint8_t i = 0; i < k.components; ++i)
            k.to[i] = (kind == schema::Kind::F32 || field_components(kind) > 1) ? static_cast<double>(static_cast<float>(new_to.v[i])) : new_to.v[i];
        if (restart_clock) {
            k.clock.channel_flags = static_cast<std::uint8_t>(k.clock.channel_flags & ~(kChanHoldingLoop | kChanHoldingEnd));
            k.clock.phase = core::LoopTime{};
        }
        return;
    }
    const bool holding = (k.clock.channel_flags & (kChanHoldingLoop | kChanHoldingEnd)) != 0;
    const Sample p = point_at(k.clock, k.clock.phase);
    const double alpha = static_cast<double>(p.eased) + (k.clock.loop == static_cast<std::uint8_t>(Loop::Incremental) ? static_cast<double>(p.loop) : 0.0);
    bool solved = false;
    if (kind == schema::Kind::Quat) {
        const schema::Quat qf{static_cast<float>(k.from[0]), static_cast<float>(k.from[1]), static_cast<float>(k.from[2]), static_cast<float>(k.from[3])};
        const schema::Quat qt{static_cast<float>(k.to[0]), static_cast<float>(k.to[1]), static_cast<float>(k.to[2]), static_cast<float>(k.to[3])};
        const schema::Quat q_cur = holding ? (((k.clock.loop == static_cast<std::uint8_t>(Loop::Yoyo) && (end_loops(k.clock, k.clock.phase) & 1) == 0)) ? qf : qt)
                                           : slerp_quat(qf, qt, p.eased);
        const schema::Quat q_new{static_cast<float>(new_to.v[0]), static_cast<float>(new_to.v[1]), static_cast<float>(new_to.v[2]), static_cast<float>(new_to.v[3])};
        schema::Vec3 rem_axis{0, 1, 0};
        float rem_angle = 0;
        shortest_turn(q_cur, q_new, rem_axis, rem_angle);
        schema::Quat next_from = q_cur;
        if (can_solve_retarget(k.clock, restart_clock, holding, alpha)) {
            const double total = static_cast<double>(rem_angle) / (1.0 - alpha);
            if (total < kPi) {
                next_from = quat_normalize(quat_mul(q_cur, quat_axis_angle(rem_axis, -alpha * total)));
                solved = true;
            }
        }
        k.from[0] = D(next_from.x); k.from[1] = D(next_from.y); k.from[2] = D(next_from.z); k.from[3] = D(next_from.w);
        k.to[0] = D(q_new.x); k.to[1] = D(q_new.y); k.to[2] = D(q_new.z); k.to[3] = D(q_new.w);
    } else {
        solved = can_solve_retarget(k.clock, restart_clock, holding, alpha);
        const double rem = 1.0 - alpha;
        const bool home = holding && k.clock.loop == static_cast<std::uint8_t>(Loop::Yoyo) && (end_loops(k.clock, k.clock.phase) & 1) == 0;
        const std::int64_t end_n = (k.clock.channel_flags & kChanHoldingEnd) != 0 ? end_loops(k.clock, k.clock.phase) : (k.clock.phase.loops > 0 ? k.clock.phase.loops : 1);
        for (std::uint8_t i = 0; i < k.components; ++i) {
            double cur = 0;
            if (holding) {
                cur = home ? k.from[i] : k.to[i];
                if (k.clock.loop == static_cast<std::uint8_t>(Loop::Incremental) && end_n > 1) cur += (k.to[i] - k.from[i]) * static_cast<double>(end_n - 1);
            } else {
                cur = k.from[i] + (k.to[i] - k.from[i]) * alpha;
            }
            const double target = (kind == schema::Kind::F32 || field_components(kind) > 1) ? static_cast<double>(static_cast<float>(new_to.v[i])) : new_to.v[i];
            k.to[i] = target;
            k.from[i] = solved ? (cur - target * alpha) / rem : cur;
            if (kind == schema::Kind::F32 || field_components(kind) > 1) k.from[i] = static_cast<double>(static_cast<float>(k.from[i]));
        }
    }
    if (!solved) {
        k.clock.channel_flags = static_cast<std::uint8_t>(k.clock.channel_flags & ~(kChanHoldingLoop | kChanHoldingEnd));
        k.clock.phase = core::LoopTime{};
    }
}

// Every running or paused track of an entity, primary lanes in order, then channels, then field slots.
template <typename Fn> void each_track_of(ecs::World& w, ecs::Entity e, Fn&& fn) {
    auto lane = [&](Lane l, auto* kc) {
        if (kc == nullptr) return;
        Ref r;
        if (resolve(w, make_handle(w, e.id(), kc->spec.serial, l), r, true)) fn(r);
    };
    if (w.has<TweenPosition>(e)) lane(Lane::Position, w.get_read<TweenPositionSpec>(e));
    if (w.has<TweenRotation>(e)) lane(Lane::Rotation, w.get_read<TweenRotationSpec>(e));
    if (w.has<TweenScale>(e)) lane(Lane::Scale, w.get_read<TweenScaleSpec>(e));
    if (const TweenChannels* ch = w.get_read<TweenChannels>(e)) {
        const std::size_t n = ch->tracks.size();
        for (std::size_t i = 0; i < n; ++i) {
            const TweenChannels* now = w.get_read<TweenChannels>(e);
            const TweenChannelSpecs* cold = w.get_read<TweenChannelSpecs>(e);
            if (now == nullptr || cold == nullptr || i >= now->tracks.size() || i >= cold->specs.size()) break;
            if ((now->tracks[i].clock.flags & kFlagActive) == 0) continue;
            Ref r;
            if (resolve(w, make_handle(w, e.id(), cold->specs[i].serial, static_cast<Lane>(now->tracks[i].lane)), r, true)) fn(r);
        }
    }
    if (const TweenFields* f = w.get_read<TweenFields>(e)) {
        const std::size_t n = f->tracks.size();
        for (std::size_t i = 0; i < n; ++i) {
            const TweenFields* now = w.get_read<TweenFields>(e);
            const TweenFieldSpecs* cold = w.get_read<TweenFieldSpecs>(e);
            if (now == nullptr || cold == nullptr || i >= now->tracks.size() || i >= cold->specs.size()) break;
            if ((now->tracks[i].clock.flags & kFlagActive) == 0) continue;
            Ref r;
            if (resolve(w, make_handle(w, e.id(), cold->specs[i].serial, Lane::Field), r, true)) fn(r);
        }
    }
    if (const TweenDelays* dl = w.get_read<TweenDelays>(e)) {
        const std::size_t n = dl->tracks.size();
        for (std::size_t i = 0; i < n; ++i) {
            const TweenDelays* now = w.get_read<TweenDelays>(e);
            if (now == nullptr || i >= now->tracks.size()) break;
            if ((now->tracks[i].clock.flags & kFlagActive) == 0) continue;
            Ref r;
            if (resolve(w, make_handle(w, 0, now->tracks[i].spec.serial, Lane::Delay), r, true)) fn(r);
        }
    }
}

}  // namespace

std::string_view control_name(Control c) noexcept {
    switch (c) {
        case Control::Pause: return "pause";
        case Control::Resume: return "resume";
        case Control::Rewind: return "rewind";
        case Control::Restart: return "restart";
        case Control::Complete: return "complete";
        case Control::Kill: return "kill";
        case Control::Seek: return "seek";
        case Control::TimeScale: return "time-scale";
    }
    return "pause";
}

Handle move(ecs::World& world, ecs::Entity e, schema::Vec3 to, const Spec& spec) { drain_queue(world); return vec_start(world, e, to, spec, Lane::Position, 0); }
Handle scale(ecs::World& world, ecs::Entity e, schema::Vec3 to, const Spec& spec) { drain_queue(world); return vec_start(world, e, to, spec, Lane::Scale, 0); }
Handle rotate(ecs::World& world, ecs::Entity e, schema::Quat to, const Spec& spec) { drain_queue(world); return start_rotate(world, e, to, spec, 0); }
Handle rotate_euler(ecs::World& world, ecs::Entity e, schema::Vec3 degrees, const Spec& spec) { drain_queue(world); return start_euler(world, e, degrees, spec, 0); }
Handle field(ecs::World& world, ecs::Entity e, const FieldBinding& binding, Value to, const Spec& spec) {
    drain_queue(world);
    return start_field(world, e, binding, to, spec, 0);
}
Handle delay(ecs::World& world, double seconds, const Spec& spec) {
    drain_queue(world);
    Spec s = spec;
    s.duration = seconds;
    return start_delay(world, s, 0);
}

WorldSlot world_slot_of(const ecs::World& world) noexcept {
    const std::uint64_t id = world.id();
    const std::uint64_t n = id > 0 ? id - 1 : 0;
    WorldSlot out;
    out.slot = static_cast<std::uint16_t>(n % 65535u + 1u);
    out.epoch = static_cast<std::uint8_t>((n / 65535u) & 0xffu);
    return out;
}

Handle detail::make_handle(const ecs::World& w, std::uint64_t owner, std::uint32_t serial, Lane lane) noexcept {
    const WorldSlot s = world_slot_of(w);
    return Handle{owner, serial, lane, s.epoch, s.slot};
}

bool detail::own_handle(const ecs::World& w, Handle h) {
    if (!h.valid()) return false;
    const WorldSlot s = world_slot_of(w);
    if (h.world_slot == s.slot && h.world_epoch == s.epoch) return true;
    fail("a handle of another world (slot " + std::to_string(h.world_slot) + " epoch " + std::to_string(h.world_epoch) + ") was refused by world slot " +
         std::to_string(s.slot) + " epoch " + std::to_string(s.epoch));
    return false;
}

BatchStartContext* detail::set_batch_start_context(BatchStartContext* ctx) noexcept {
    BatchStartContext* prev = tl_batch_start;
    tl_batch_start = ctx;
    return prev;
}

Handle detail::start_vec(ecs::World& w, ecs::Entity e, schema::Vec3 to, const Spec& spec, Lane lane, std::uint32_t serial) { return vec_start(w, e, to, spec, lane, serial); }

Handle detail::start_rotate(ecs::World& world, ecs::Entity e, schema::Quat to, const Spec& spec, std::uint32_t serial) {
    const scene::Transform* t = transform_of(world, e);
    if (t == nullptr) return {};
    schema::Quat unit;
    if (!normalize_quat_checked(to, unit)) { fail("the target rotation is not a finite, non-zero quaternion"); return {}; }
    const bool is_world = spec.space == Space::World;
    const ParentWorld pw = is_world ? parent_world_of(world, e) : ParentWorld{};
    schema::Quat from_q = is_world ? world_rotation(pw, t->rotation) : t->rotation;
    if (spec.from_to) {
        const schema::Quat raw{static_cast<float>(spec.from_value.v[0]), static_cast<float>(spec.from_value.v[1]),
                               static_cast<float>(spec.from_value.v[2]), static_cast<float>(spec.from_value.v[3])};
        if (!normalize_quat_checked(raw, from_q)) { fail("the explicit start rotation is not a finite, non-zero quaternion"); return {}; }
    }
    schema::Quat target_q = spec.relative ? quat_normalize(quat_mul(from_q, unit)) : unit;
    if (spec.axis_mask != kAxisXYZ) {
        // Partial axis mask on rotation routes through Euler angles so disjoint rotation axes compose.
        schema::Vec3 f_deg = quat_euler(from_q), t_deg = quat_euler(target_q);
        if (spec.from) std::swap(f_deg, t_deg);
        TweenRotation k;
        k.from = {f_deg.x, f_deg.y, f_deg.z, 0};
        k.to = {t_deg.x, t_deg.y, t_deg.z, 0};
        k.clock.flags = kFlagEuler;
        return start_rotation(world, e, k, spec, length3_masked(f_deg, t_deg, spec.axis_mask), serial);
    }
    TweenRotation k;
    k.from = from_q;
    k.to = target_q;
    if (spec.from) std::swap(k.from, k.to);
    // the end value is the quaternion the shortest path arrives at
    if (D(k.from.x) * D(k.to.x) + D(k.from.y) * D(k.to.y) + D(k.from.z) * D(k.to.z) + D(k.from.w) * D(k.to.w) < 0) k.to = {-k.to.x, -k.to.y, -k.to.z, -k.to.w};
    shortest_turn(k.from, k.to, k.axis, k.angle);
    return start_rotation(world, e, k, spec, static_cast<double>(k.angle) * kDegrees, serial);
}

Handle detail::start_euler(ecs::World& world, ecs::Entity e, schema::Vec3 degrees, const Spec& spec, std::uint32_t serial) {
    const scene::Transform* t = transform_of(world, e);
    if (t == nullptr) return {};
    if (!finite3(degrees)) { fail("the target angles are not finite"); return {}; }
    if (spec.from_to && !finite_val(spec.from_value, 3)) { fail("the explicit start angles are not finite"); return {}; }
    const bool is_world = spec.space == Space::World;
    const ParentWorld pw = is_world ? parent_world_of(world, e) : ParentWorld{};
    const schema::Vec3 current = quat_euler(is_world ? world_rotation(pw, t->rotation) : t->rotation);
    schema::Vec3 from = spec.from_to ? schema::Vec3{static_cast<float>(spec.from_value.v[0]), static_cast<float>(spec.from_value.v[1]), static_cast<float>(spec.from_value.v[2])}
                                     : current;
    schema::Vec3 target = spec.relative ? schema::Vec3{from.x + degrees.x, from.y + degrees.y, from.z + degrees.z} : degrees;
    if (spec.from) std::swap(from, target);
    TweenRotation k;
    k.from = {from.x, from.y, from.z, 0};
    k.to = {target.x, target.y, target.z, 0};
    k.clock.flags = kFlagEuler;
    return start_rotation(world, e, k, spec, length3_masked(from, target, spec.axis_mask), serial);
}

namespace {
// The binding names a field of the type: one of its fields, a float of a vector or colour, or a field of a nested struct.
bool field_in_schema(const schema::Type& t, std::uint32_t base, const FieldBinding& b) {
    for (const schema::Field& f : t.fields) {
        if (f.count != 1) continue;
        const std::uint32_t at = base + f.offset;
        if (f.kind == b.kind && at == b.offset) return true;
        const std::uint8_t parts = field_components(f.kind);
        if (b.kind == schema::Kind::F32 && parts > 1 && f.kind != schema::Kind::Quat && b.offset >= at && b.offset < at + 4u * parts && (b.offset - at) % 4u == 0) return true;
        if (f.kind == schema::Kind::Struct)
            if (const schema::Type* nested = schema::find_type(f.type); nested != nullptr && field_in_schema(*nested, at, b)) return true;
    }
    return false;
}
}  // namespace

Handle detail::start_field(ecs::World& world, ecs::Entity e, const FieldBinding& binding, Value to, const Spec& spec, std::uint32_t serial) {
    const schema::Type* type = schema::find_type(binding.type);
    const auto label = [&] { return type != nullptr ? std::string(type->name) : std::to_string(binding.type); };
    if (!world.alive(e)) { fail("field " + label() + ": the entity is not alive"); return {}; }
    if (type == nullptr || !type->is_component) { fail("field of type " + label() + ": not a registered component"); return {}; }
    if (!field_kind_tweenable(binding.kind)) { fail("field of " + label() + ": a " + std::string(schema::kind_name(binding.kind)) + " field cannot be tweened"); return {}; }
    if (!field_in_schema(*type, 0, binding)) { fail("field of " + label() + ": no field of that kind at that offset"); return {}; }
    if (!field_type_writable(world, binding.type)) {
        fail("field of " + label() + ": the type was registered after the tween systems attached to this world's Simulation (build the Simulation after registering it)");
        return {};
    }
    if (!world.has(e, binding.type)) { fail("field of " + label() + ": the entity has no " + label()); return {}; }
    for (const double v : to.v) if (!std::isfinite(v)) { fail("field of " + label() + ": the target is not finite"); return {}; }
    if (spec.from_to) {
        for (const double v : spec.from_value.v) if (!std::isfinite(v)) { fail("field of " + label() + ": the explicit start value is not finite"); return {}; }
    }
    if (binding.kind == schema::Kind::Quat) {
        const double n = std::sqrt(to.v[0] * to.v[0] + to.v[1] * to.v[1] + to.v[2] * to.v[2] + to.v[3] * to.v[3]);
        if (!(n > 1e-12)) { fail("field of " + label() + ": the target rotation is a zero quaternion"); return {}; }
        for (double& v : to.v) v = v / n;
    }
    const std::uint8_t comps = field_components(binding.kind);
    double start_val[4] = {};
    if (spec.from_to) {
        for (std::uint8_t i = 0; i < comps; ++i) start_val[i] = spec.from_value.v[i];
        if (binding.kind == schema::Kind::Quat) {
            const double fn = std::sqrt(start_val[0] * start_val[0] + start_val[1] * start_val[1] + start_val[2] * start_val[2] + start_val[3] * start_val[3]);
            if (!(fn > 1e-12)) { fail("field of " + label() + ": the explicit start rotation is a zero quaternion"); return {}; }
            for (double& v : start_val) v = v / fn;
        }
    } else {
        if (binding.type == ecs::type_id<scene::Transform>()) scene::lead_transform(world, e);
        field_read(world.get_read(e, binding.type), binding.offset, binding.kind, comps, start_val);
    }
    TweenFieldTrack k;
    k.type = binding.type;
    k.offset = binding.offset;
    k.kind = static_cast<std::uint8_t>(binding.kind);
    k.components = comps;
    for (std::uint8_t i = 0; i < 4; ++i) { k.from[i] = start_val[i]; k.to[i] = i < comps ? to.v[i] : 0.0; }
    if (spec.relative) {
        if (binding.kind == schema::Kind::Quat) {
            const schema::Quat q = quat_mul({static_cast<float>(start_val[0]), static_cast<float>(start_val[1]), static_cast<float>(start_val[2]), static_cast<float>(start_val[3])},
                                            {static_cast<float>(to.v[0]), static_cast<float>(to.v[1]), static_cast<float>(to.v[2]), static_cast<float>(to.v[3])});
            const double qn = std::sqrt(D(q.x) * D(q.x) + D(q.y) * D(q.y) + D(q.z) * D(q.z) + D(q.w) * D(q.w));
            if (qn > 1e-12) { k.to[0] = D(q.x) / qn; k.to[1] = D(q.y) / qn; k.to[2] = D(q.z) / qn; k.to[3] = D(q.w) / qn; }
            else { k.to[0] = D(q.x); k.to[1] = D(q.y); k.to[2] = D(q.z); k.to[3] = D(q.w); }
        } else if (binding.kind != schema::Kind::Bool) {
            for (std::uint8_t i = 0; i < comps; ++i) k.to[i] = start_val[i] + to.v[i];
        }
    }
    if (binding.kind == schema::Kind::F32 || field_components(binding.kind) > 1)
        for (std::uint8_t i = 0; i < 4; ++i) { k.from[i] = static_cast<double>(static_cast<float>(k.from[i])); k.to[i] = static_cast<double>(static_cast<float>(k.to[i])); }
    if (spec.from) for (std::uint8_t i = 0; i < 4; ++i) std::swap(k.from[i], k.to[i]);
    double span = 0;
    for (std::uint8_t i = 0; i < comps; ++i) span += (k.to[i] - k.from[i]) * (k.to[i] - k.from[i]);
    span = std::sqrt(span);
    TweenClock c;
    TweenSpec sp;
    const char* why = nullptr;
    if (!prepare(world, spec, span, false, c, sp, why)) { fail("field of " + label() + ": " + why); return {}; }
    c.flags = static_cast<std::uint8_t>(c.flags | kFlagActive);
    k.clock = c;
    // the slot: the running track of the same field, else a free one, else a new one
    TweenFields* f = world.get<TweenFields>(e);
    TweenFieldSpecs* fs = world.get<TweenFieldSpecs>(e);
    std::size_t slot = f != nullptr ? f->tracks.size() : 0;
    if (f != nullptr) {
        for (std::size_t i = 0; i < f->tracks.size(); ++i)
            if ((f->tracks[i].clock.flags & kFlagActive) != 0 && f->tracks[i].type == k.type && f->tracks[i].offset == k.offset) { slot = i; break; }
        if (slot == f->tracks.size())
            for (std::size_t i = 0; i < f->tracks.size(); ++i) if ((f->tracks[i].clock.flags & kFlagActive) == 0) { slot = i; break; }
    }
    if (slot >= kMaxFieldTracks) { fail("field of " + label() + ": the entity holds 255 field tracks already"); return {}; }
    const auto s8 = static_cast<std::uint8_t>(slot);
    count_start(world);
    std::uint32_t previous = 0;
    if (f != nullptr && slot < f->tracks.size()) {
        TweenFieldTrack& old = f->tracks[slot];
        previous = fs != nullptr && slot < fs->specs.size() ? fs->specs[slot].serial : 0;
        const std::uint8_t old_flags = old.clock.flags;
        if ((old_flags & kFlagActive) != 0 && !(serial != 0 && serial == previous)) {
            old.clock.flags = static_cast<std::uint8_t>(old_flags & ~(kFlagActive | kFlagPaused));
            if (fs != nullptr && slot < fs->specs.size()) fs->specs[slot].off_since = world.tick();
            note_track(world, e, old_flags, previous, Lane::Field, s8, TweenEventKind::Killed);
            f = world.get<TweenFields>(e);
            fs = world.get<TweenFieldSpecs>(e);
        }
    }
    sp.serial = serial != 0 ? serial : next_serial(world.tick(), previous, e.id(), static_cast<std::uint32_t>(Lane::Field) + 4u * static_cast<std::uint32_t>(slot));
    // a field track is found by its serial: none of the entity's other running tracks holds it
    if (f != nullptr && fs != nullptr && serial == 0) {
        const std::size_t n = std::min(f->tracks.size(), fs->specs.size());
        for (bool clash = true; clash;) {
            clash = false;
            for (std::size_t i = 0; i < n; ++i)
                if (i != slot && (f->tracks[i].clock.flags & kFlagActive) != 0 && fs->specs[i].serial == sp.serial) clash = true;
            if (clash) sp.serial = sp.serial + 1u == 0 ? 1u : sp.serial + 1u;
        }
    }
    const Carry carry(world, e, binding.type == ecs::type_id<scene::Transform>());
    if (immediate(sp)) {
        field_write_end(world.get(e, binding.type), k, end_loops(k.clock, core::LoopTime{}));
        if (world.has<TweenFields>(e)) fields_bit(world, e);
        note_track(world, e, k.clock.flags, sp.serial, Lane::Field, s8, TweenEventKind::Completed);
        return make_handle(world, e.id(), sp.serial, Lane::Field);
    }
    if (f == nullptr) {
        if (!world.add(e, ecs::type_id<TweenFields>())) { fail("field of " + label() + ": the entity's row cannot take the track"); return {}; }
        if (!world.has<TweenFieldSpecs>(e) && !world.add(e, ecs::type_id<TweenFieldSpecs>())) { fail("field of " + label() + ": the entity's row cannot take the track"); return {}; }
    } else if (fs == nullptr) {
        if (!world.add(e, ecs::type_id<TweenFieldSpecs>())) { fail("field of " + label() + ": the entity's row cannot take the track"); return {}; }
    }
    if ((k.clock.flags & kFlagRecordEvents) != 0 && !world.has<TweenEvents>(e)) {
        if (!world.add(e, ecs::type_id<TweenEvents>())) { fail("field of " + label() + ": the entity's row cannot take TweenEvents"); return {}; }
    }
    f = world.get<TweenFields>(e);
    fs = world.get<TweenFieldSpecs>(e);
    while (fs->specs.size() > f->tracks.size()) fs->specs.pop_back();
    while (fs->specs.size() < f->tracks.size()) fs->specs.push_back(TweenSpec{});
    if (slot == f->tracks.size()) {
        f->tracks.push_back(k);
        fs->specs.push_back(sp);
    } else {
        f->tracks[slot] = k;
        fs->specs[slot] = sp;
    }
    if (!world.component_enabled(e, ecs::type_id<TweenFields>())) world.set_component_enabled(e, ecs::type_id<TweenFields>(), true);
    if ((k.clock.channel_flags & kChanHoldingEnd) != 0) field_write_end(world.get(e, binding.type), k, 1);
    else if (spec.from || (spec.from_to && !(spec.delay > 0) && sp.time_scale >= 0)) field_write_at(world.get(e, binding.type), k, Sample{});
    return make_handle(world, e.id(), sp.serial, Lane::Field);
}

bool bind_field(std::string_view path, FieldBinding& out, std::string& error) {
    const std::size_t dot = path.find('.');
    if (dot == std::string_view::npos) { error = "a field path is Component.field"; return false; }
    const schema::Type* type = schema::find_type(path.substr(0, dot));
    if (type == nullptr || !type->is_component) { error = "no component named " + std::string(path.substr(0, dot)); return false; }
    out = FieldBinding{};
    out.type = type->hash;
    std::string_view rest = path.substr(dot + 1);
    const schema::Type* at = type;
    while (!rest.empty()) {
        const std::size_t d = rest.find('.');
        const std::string_view part = rest.substr(0, d);
        rest = d == std::string_view::npos ? std::string_view() : rest.substr(d + 1);
        if (at == nullptr) {
            if (out.kind == schema::Kind::Quat) { error = "a quaternion is tweened whole"; return false; }
            static constexpr std::string_view kAxes = "xyzw", kChannels = "rgba";
            const std::size_t i = part.size() == 1 ? (out.kind == schema::Kind::Color ? kChannels.find(part[0]) : kAxes.find(part[0])) : std::string_view::npos;
            if (i == std::string_view::npos || i >= out.components || !rest.empty()) { error = "no component " + std::string(part) + " of a " + std::string(schema::kind_name(out.kind)); return false; }
            out.offset += static_cast<std::uint32_t>(i * 4);
            out.kind = schema::Kind::F32;
            out.components = 1;
            return true;
        }
        const schema::Field* f = nullptr;
        for (const schema::Field& x : at->fields) if (x.name == part) { f = &x; break; }
        if (f == nullptr) { error = std::string(at->name) + " has no field " + std::string(part); return false; }
        if (f->count != 1) { error = std::string(at->name) + "." + std::string(part) + " is an array"; return false; }
        out.offset += f->offset;
        out.kind = f->kind;
        out.components = field_components(f->kind);
        at = f->kind == schema::Kind::Struct ? schema::find_type(f->type) : nullptr;
        if (at == nullptr && f->kind != schema::Kind::Vec2 && f->kind != schema::Kind::Vec3 && f->kind != schema::Kind::Vec4 && f->kind != schema::Kind::Quat &&
            f->kind != schema::Kind::Color && !rest.empty()) { error = std::string(part) + " has no parts"; return false; }
    }
    if (out.kind == schema::Kind::Struct) { error = "the path ends on a struct; name one of its fields"; return false; }
    if (!field_kind_tweenable(out.kind)) { error = "a " + std::string(schema::kind_name(out.kind)) + " field cannot be tweened"; return false; }
    return true;
}

namespace {
template <typename Fn> void for_each_track_entity(ecs::World& w, Fn&& fn) {
    auto visit = [&](std::span<ecs::ChunkView> chunks) {
        for (ecs::ChunkView& v : chunks) {
            const std::span<const ecs::Entity> ents = v.entities();
            for (std::uint32_t row = 0; row < v.count; ++row) fn(ents[row]);
        }
    };
    if (State* st = state_of(w)) {
        visit(st->all_tracks_query.chunks());
        return;
    }
    ecs::QueryDesc d;
    d.any = {ecs::type_id<TweenPosition>(), ecs::type_id<TweenRotation>(), ecs::type_id<TweenScale>(), ecs::type_id<TweenChannels>(), ecs::type_id<TweenFields>(), ecs::type_id<TweenDelays>()};
    d.include_disabled = true;
    ecs::Query q(w, d);
    visit(q.chunks());
}
}  // namespace

bool control(ecs::World& world, Handle h, Control c, double argument) {
    drain_queue(world);
    Ref r;
    if (!resolve(world, h, r, true)) return false;
    return apply(world, r, c, argument);
}

bool retarget(ecs::World& world, Handle h, schema::Vec3 new_to, bool restart_clock) {
    drain_queue(world);
    Ref r;
    if (!resolve(world, h, r, true)) return false;
    if ((r.clock->flags & kFlagReverse) != 0) { fail("retarget of a reversed track"); return false; }
    if (!finite3(new_to)) { fail("retarget target is not finite"); return false; }
    if (r.lane == Lane::Field) {
        auto& k = *static_cast<TweenFieldTrack*>(r.track);
        if (static_cast<schema::Kind>(k.kind) != schema::Kind::Vec3) { fail("retarget(Vec3) requires a Vec3 field track"); return false; }
        retarget_field_track(k, value(D(new_to.x), D(new_to.y), D(new_to.z)), restart_clock);
        return true;
    }
    if (r.lane == Lane::Rotation && (r.clock->flags & kFlagEuler) == 0) {
        fail("retarget(Vec3) on a quaternion rotation track requires a Quat target");
        return false;
    }
    if (r.is_channel) {
        auto& k = *static_cast<TweenChannelTrack*>(r.track);
        schema::Vec3 f{k.from.x, k.from.y, k.from.z}, t{k.to.x, k.to.y, k.to.z};
        retarget_vec3_track(k.clock, f, t, new_to, restart_clock);
        k.from = {f.x, f.y, f.z, 0};
        k.to = {t.x, t.y, t.z, 0};
        return true;
    }
    if (r.lane == Lane::Position) {
        auto& k = *static_cast<TweenPosition*>(r.track);
        retarget_vec3_track(k.clock, k.from, k.to, new_to, restart_clock);
    } else if (r.lane == Lane::Scale) {
        auto& k = *static_cast<TweenScale*>(r.track);
        retarget_vec3_track(k.clock, k.from, k.to, new_to, restart_clock);
    } else {
        auto& k = *static_cast<TweenRotation*>(r.track);
        schema::Vec3 f{k.from.x, k.from.y, k.from.z}, t{k.to.x, k.to.y, k.to.z};
        retarget_vec3_track(k.clock, f, t, new_to, restart_clock);
        k.from = {f.x, f.y, f.z, 0};
        k.to = {t.x, t.y, t.z, 0};
    }
    return true;
}

bool retarget(ecs::World& world, Handle h, schema::Quat new_to, bool restart_clock) {
    drain_queue(world);
    Ref r;
    if (!resolve(world, h, r, true)) return false;
    if ((r.clock->flags & kFlagReverse) != 0) { fail("retarget of a reversed track"); return false; }
    schema::Quat unit;
    if (!normalize_quat_checked(new_to, unit)) { fail("retarget rotation is not a finite, non-zero quaternion"); return false; }
    if (r.lane == Lane::Field) {
        auto& k = *static_cast<TweenFieldTrack*>(r.track);
        if (static_cast<schema::Kind>(k.kind) != schema::Kind::Quat) { fail("retarget(Quat) requires a Quat field track"); return false; }
        retarget_field_track(k, value(D(unit.x), D(unit.y), D(unit.z), D(unit.w)), restart_clock);
        return true;
    }
    if (r.lane != Lane::Rotation) { fail("retarget(Quat) requires a rotation track"); return false; }
    if ((r.clock->flags & kFlagEuler) != 0) {
        const schema::Vec3 deg = quat_euler(unit);
        if (r.is_channel) {
            auto& k = *static_cast<TweenChannelTrack*>(r.track);
            schema::Vec3 f{k.from.x, k.from.y, k.from.z}, t{k.to.x, k.to.y, k.to.z};
            retarget_vec3_track(k.clock, f, t, deg, restart_clock);
            k.from = {f.x, f.y, f.z, 0};
            k.to = {t.x, t.y, t.z, 0};
        } else {
            auto& k = *static_cast<TweenRotation*>(r.track);
            schema::Vec3 f{k.from.x, k.from.y, k.from.z}, t{k.to.x, k.to.y, k.to.z};
            retarget_vec3_track(k.clock, f, t, deg, restart_clock);
            k.from = {f.x, f.y, f.z, 0};
            k.to = {t.x, t.y, t.z, 0};
        }
        return true;
    }
    if (r.is_channel) {
        auto& k = *static_cast<TweenChannelTrack*>(r.track);
        retarget_quat_track(k.clock, k.from, k.to, k.axis, k.angle, unit, restart_clock);
    } else {
        auto& k = *static_cast<TweenRotation*>(r.track);
        retarget_quat_track(k.clock, k.from, k.to, k.axis, k.angle, unit, restart_clock);
    }
    return true;
}

bool retarget(ecs::World& world, Handle h, Value new_to, bool restart_clock) {
    drain_queue(world);
    Ref r;
    if (!resolve(world, h, r, true)) return false;
    if ((r.clock->flags & kFlagReverse) != 0) { fail("retarget of a reversed track"); return false; }
    if (!finite_val(new_to, 4)) { fail("retarget target is not finite"); return false; }
    if (r.lane == Lane::Field) {
        auto& k = *static_cast<TweenFieldTrack*>(r.track);
        if (static_cast<schema::Kind>(k.kind) == schema::Kind::Quat) {
            const double n = std::sqrt(new_to.v[0] * new_to.v[0] + new_to.v[1] * new_to.v[1] + new_to.v[2] * new_to.v[2] + new_to.v[3] * new_to.v[3]);
            if (!(n > 1e-12)) { fail("retarget rotation is a zero quaternion"); return false; }
            for (double& v : new_to.v) v = v / n;
        }
        retarget_field_track(k, new_to, restart_clock);
        return true;
    }
    if (r.lane == Lane::Rotation && (r.clock->flags & kFlagEuler) == 0) {
        return retarget(world, h, schema::Quat{static_cast<float>(new_to.v[0]), static_cast<float>(new_to.v[1]), static_cast<float>(new_to.v[2]), static_cast<float>(new_to.v[3])},
                        restart_clock);
    }
    return retarget(world, h, schema::Vec3{static_cast<float>(new_to.v[0]), static_cast<float>(new_to.v[1]), static_cast<float>(new_to.v[2])}, restart_clock);
}

bool watch(ecs::World& world, Handle h) {
    drain_queue(world);
    Ref r;
    if (!resolve(world, h, r, true)) return false;
    r.clock->flags = static_cast<std::uint8_t>(r.clock->flags | kFlagWatched);
    return true;
}

bool record_events(ecs::World& world, Handle h) {
    drain_queue(world);
    Ref r;
    if (!resolve(world, h, r, true)) return false;
    if (!world.has<TweenEvents>(r.e)) {
        if (!world.add(r.e, ecs::type_id<TweenEvents>())) { fail("the entity's row cannot take TweenEvents"); return false; }
        if (!resolve(world, h, r, true)) return false;
    }
    r.clock->flags = static_cast<std::uint8_t>(r.clock->flags | kFlagRecordEvents);
    return true;
}

std::uint32_t control_all(ecs::World& world, Filter filter, Control c, double argument) {
    drain_queue(world);
    std::uint32_t n = 0;
    auto take = [&](Ref& r) {
        const bool hit = filter.by == Filter::By::All || filter.by == Filter::By::Entity || (filter.by == Filter::By::Tag && r.spec->tag == filter.value) ||
                         (filter.by == Filter::By::Group && r.spec->group == filter.value);
        if (hit && apply(world, r, c, argument)) ++n;
    };
    if (filter.by == Filter::By::Entity) {
        const ecs::Entity e = ecs::Entity::from_id(filter.value);
        if (world.alive(e)) each_track_of(world, e, take);
        return n;
    }
    for_each_track_entity(world, [&](ecs::Entity e) { each_track_of(world, e, take); });
    return n;
}

bool alive(const ecs::World& world, Handle h) noexcept {
    drain_queue(const_cast<ecs::World&>(world));
    Ref r;
    return resolve(const_cast<ecs::World&>(world), h, r, false);
}

bool phase(const ecs::World& world, Handle h, core::LoopTime& out) noexcept {
    drain_queue(const_cast<ecs::World&>(world));
    Ref r;
    if (!resolve(const_cast<ecs::World&>(world), h, r, false)) return false;
    out = (r.clock->channel_flags & (kChanHoldingLoop | kChanHoldingEnd)) != 0 ? core::LoopTime{r.clock->phase.loops, 0} : r.clock->phase;
    return true;
}

Handle detail::start_delay(ecs::World& world, const Spec& spec, std::uint32_t serial) {
    TweenClock c;
    TweenSpec sp;
    const char* why = nullptr;
    if (!prepare(world, spec, 0.0, false, c, sp, why)) { fail(std::string("delay: ") + why); return {}; }
    c.flags = static_cast<std::uint8_t>(c.flags | kFlagActive);
    const ecs::Entity se = make_settings_entity(world);
    TweenDelays* dl = world.get<TweenDelays>(se);
    std::size_t slot = dl != nullptr ? dl->tracks.size() : 0;
    std::uint32_t previous = 0;
    if (dl != nullptr) {
        for (std::size_t i = 0; i < dl->tracks.size(); ++i) {
            if ((dl->tracks[i].clock.flags & kFlagActive) == 0) {
                slot = i;
                previous = dl->tracks[i].spec.serial;
                break;
            }
        }
    }
    sp.serial = serial != 0 ? serial : next_serial(world.tick(), previous, 0, static_cast<std::uint32_t>(Lane::Delay) + 4u * static_cast<std::uint32_t>(slot));
    if (dl != nullptr && serial == 0) {
        for (bool clash = true; clash;) {
            clash = false;
            for (std::size_t i = 0; i < dl->tracks.size(); ++i)
                if ((dl->tracks[i].clock.flags & kFlagActive) != 0 && dl->tracks[i].spec.serial == sp.serial) clash = true;
            if (clash) sp.serial = sp.serial + 1u == 0 ? 1u : sp.serial + 1u;
        }
    }
    count_start(world);
    if (immediate(sp)) {
        record_managed_end(world, 0, sp.serial, Lane::Delay, 3);
        if ((c.flags & kFlagWatched) != 0) push_world_event(world, world.tick() + 1, ecs::kNullEntity, sp.serial, Lane::Delay, 0, TweenEventKind::Completed, 0);
        return make_handle(world, 0, sp.serial, Lane::Delay);
    }
    if (dl == nullptr) {
        if (!world.add(se, ecs::type_id<TweenDelays>())) { fail("delay: settings entity cannot take TweenDelays"); return {}; }
        dl = world.get<TweenDelays>(se);
    }
    if (slot == dl->tracks.size()) dl->tracks.push_back(TweenDelayTrack{c, sp});
    else dl->tracks[slot] = TweenDelayTrack{c, sp};
    if (!world.component_enabled(se, ecs::type_id<TweenDelays>())) world.set_component_enabled(se, ecs::type_id<TweenDelays>(), true);
    return make_handle(world, 0, sp.serial, Lane::Delay);
}

bool set_world_time_scale(ecs::World& world, double time_scale) {
    if (!std::isfinite(time_scale)) { fail("a world time scale that is not finite"); return false; }
    drain_queue(world);
    const std::int64_t wr = to_scale(time_scale);
    const TweenSettings* cur_s = find_settings(world, false);
    bool refused = false;
    for_each_track_entity(world, [&](ecs::Entity e) {
        if (refused) return;
        each_track_of(world, e, [&](Ref& ref) {
            if (refused) return;
            const std::int64_t combined = combine_scales(ref.spec->own_time_scale, combine_scales(group_scale_of(cur_s, ref.spec->group), wr));
            if (combined < 0 && (ref.clock->loops < 0 || ref.spec->delay > 0 || ref.spec->loop_delay > 0 || ref.spec->end_delay > 0)) refused = true;
        });
    });
    if (refused) { fail("a negative world time scale is refused while an endless or delayed track runs"); return false; }
    TweenSettings* s = make_settings(world);
    s->world_time_scale = wr;
    for_each_track_entity(world, [&](ecs::Entity e) {
        each_track_of(world, e, [&](Ref& ref) {
            const TweenSettings* now_s = find_settings(world, false);
            ref.spec->time_scale = combine_scales(ref.spec->own_time_scale, combine_scales(group_scale_of(now_s, ref.spec->group), wr));
            rescale(*ref.clock, *ref.spec);
        });
    });
    return true;
}

double world_time_scale(const ecs::World& world) noexcept {
    drain_queue(const_cast<ecs::World&>(world));
    return from_scale(world_scale_of(find_settings(const_cast<ecs::World&>(world), false)));
}

bool set_group_time_scale(ecs::World& world, std::uint16_t group, double time_scale) {
    if (!std::isfinite(time_scale)) { fail("a group time scale that is not finite"); return false; }
    drain_queue(world);
    const std::int64_t r = to_scale(time_scale);
    const std::int64_t wr = world_scale_of(find_settings(world, false));
    const std::int64_t eff = combine_scales(r, wr);
    bool refused = false;
    for_each_track_entity(world, [&](ecs::Entity e) {
        if (refused) return;
        each_track_of(world, e, [&](Ref& ref) {
            if (refused || ref.spec->group != group) return;
            const std::int64_t combined = combine_scales(ref.spec->own_time_scale, eff);
            if (combined < 0 && (ref.clock->loops < 0 || ref.spec->delay > 0 || ref.spec->loop_delay > 0 || ref.spec->end_delay > 0)) refused = true;
        });
    });
    if (refused) { fail("a negative group time scale is refused while the group holds an endless or delayed track"); return false; }
    TweenSettings* s = make_settings(world);
    auto it = std::find_if(s->groups.begin(), s->groups.end(), [&](const TweenGroupTimeScale& g) { return g.group >= group; });
    const std::size_t at = static_cast<std::size_t>(it - s->groups.begin());
    if (at < s->groups.size() && s->groups[at].group == group) {
        if (r == kTimeScaleOne) s->groups.erase(s->groups.begin() + static_cast<std::ptrdiff_t>(at));
        else s->groups[at].time_scale = r;
    } else if (r != kTimeScaleOne) {
        TweenGroupTimeScale g;
        g.time_scale = r;
        g.group = group;
        s->groups.insert(s->groups.begin() + static_cast<std::ptrdiff_t>(at), g);
    }
    for_each_track_entity(world, [&](ecs::Entity e) {
        each_track_of(world, e, [&](Ref& ref) {
            if (ref.spec->group != group) return;
            ref.spec->time_scale = combine_scales(ref.spec->own_time_scale, eff);
            rescale(*ref.clock, *ref.spec);
        });
    });
    if (Stage* st = Stage::find(world)) (void)st->set_group_rate(group, time_scale);
    return true;
}

double group_time_scale(const ecs::World& world, std::uint16_t group) noexcept {
    drain_queue(const_cast<ecs::World&>(world));
    return from_scale(group_scale_of(find_settings(const_cast<ecs::World&>(world), false), group));
}

bool set_keep_steps(ecs::World& world, std::uint32_t steps) {
    if (steps > 0xffffu) { fail("keep steps above 65535"); return false; }
    drain_queue(world);
    make_settings(world)->keep_steps = steps;
    auto set_keep = [&](auto* kc) { if (kc != nullptr) kc->spec.keep = static_cast<std::uint16_t>(steps); };
    for_each_track_entity(world, [&](ecs::Entity e) {
        if (world.has<TweenPositionSpec>(e)) set_keep(world.get<TweenPositionSpec>(e));
        if (world.has<TweenRotationSpec>(e)) set_keep(world.get<TweenRotationSpec>(e));
        if (world.has<TweenScaleSpec>(e)) set_keep(world.get<TweenScaleSpec>(e));
        if (TweenChannelSpecs* c = world.get<TweenChannelSpecs>(e)) for (TweenSpec& k : c->specs) k.keep = static_cast<std::uint16_t>(steps);
        if (TweenFieldSpecs* f = world.get<TweenFieldSpecs>(e)) for (TweenSpec& k : f->specs) k.keep = static_cast<std::uint16_t>(steps);
        if (TweenDelays* dl = world.get<TweenDelays>(e)) for (TweenDelayTrack& k : dl->tracks) k.spec.keep = static_cast<std::uint16_t>(steps);
    });
    return true;
}

std::uint32_t keep_steps(const ecs::World& world) noexcept {
    drain_queue(const_cast<ecs::World&>(world));
    const TweenSettings* s = find_settings(const_cast<ecs::World&>(world), false);
    return s != nullptr ? s->keep_steps : kDefaultKeepSteps;
}

bool field_type_writable(const ecs::World& world, ecs::TypeId type) noexcept {
    const State* st = state_of(world);
    if (st == nullptr) {
        const schema::Type* t = schema::find_type(type);
        return t != nullptr && t->is_component;
    }
    return std::binary_search(st->writable.begin(), st->writable.end(), type);
}

EventReader::EventReader(ecs::World& world) : world_(world), query_(world, [] { ecs::QueryDesc d; d.all = {ecs::type_id<TweenEvents>()}; return d; }()) {}

namespace detail {
TweenSettings* settings_of(ecs::World& w) noexcept { return find_settings(w, true); }
const TweenSettings* settings_of(const ecs::World& w) noexcept { return find_settings(const_cast<ecs::World&>(w), false); }
std::int64_t group_scale_of(const TweenSettings* s, std::uint16_t group) noexcept {
    if (s == nullptr) return kTimeScaleOne;
    for (const TweenGroupTimeScale& g : s->groups) if (g.group == group) return g.time_scale;
    return kTimeScaleOne;
}
std::int64_t world_scale_of(const TweenSettings* s) noexcept {
    return s != nullptr ? s->world_time_scale : kTimeScaleOne;
}
}  // namespace detail

}  // namespace jage::tween
