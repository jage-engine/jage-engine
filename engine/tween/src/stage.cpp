// Presentation-tier per-world Stage: chunked SoA pools outside the ECS world, Frame/Late points, scaled/unscaled ns clock.
#include "jage/tween/stage.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "internal.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/saturate.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/schema/schema.hpp"
#include "jage/sim/sim.hpp"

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

constexpr double kTwoPow64 = 18446744073709551616.0;
constexpr double kInvTwoPow64 = 1.0 / 18446744073709551616.0;
constexpr float kInvTwoPow32f = 1.0f / 4294967296.0f;
constexpr double kNsPerSec = 1e9;
constexpr std::uint32_t kParallelThreshold = 4096;

[[nodiscard]] inline float eased_f32(const EaseTable* tables, std::uint16_t ease, float t) noexcept {
    if (!(t > 0.0f)) return 0.0f;
    if (t >= 1.0f) return 1.0f;
    if (ease == 0 || ease >= kEaseCount) return t;
    const auto ez = static_cast<Ease>(ease);
    if (!ease_is_closed_form(ez)) return ease_hermite(tables[ease], t);
    return evaluate(ez, static_cast<double>(t));
}

constexpr std::uint8_t kStageUnscaled = 1;
constexpr std::uint8_t kStageLate = 2;
constexpr std::uint8_t kStageSnap = 4;
constexpr std::uint8_t kStageInstant = 8;

PresentWriters g_present_writers{};
std::atomic<bool> g_present_ready{false};

void fail_stage(std::string_view what) { core::emit(core::Severity::Error, "tween", what); }
void warn_stage(std::string_view what) { core::emit(core::Severity::Warning, "tween", what); }

struct RowRef {
    std::uint32_t packed = ~0u;  // bit 31: is_wide, bits 10..30: chunk, bits 0..9: row
    [[nodiscard]] bool valid() const noexcept { return packed != ~0u; }
    [[nodiscard]] bool is_wide() const noexcept { return (packed & 0x80000000u) != 0; }
    [[nodiscard]] std::uint32_t chunk() const noexcept { return (packed >> 10) & 0x1fffffu; }
    [[nodiscard]] std::uint32_t row() const noexcept { return packed & 0x3ffu; }
    static RowRef make(bool wide, std::uint32_t ch, std::uint32_t r) noexcept {
        return RowRef{(wide ? 0x80000000u : 0u) | ((ch & 0x1fffffu) << 10) | (r & 0x3ffu)};
    }
    friend bool operator==(RowRef, RowRef) = default;
};

struct RowMeta {
    FieldBinding field{};
    std::string prop_name;
    PropertyKind prop_kind = PropertyKind::Float;
    schema::Kind value_kind = schema::Kind::F32;
    std::uint8_t components = 1;
    bool in_use = false;
};

struct PendingWrite {
    RowRef ref{};
    std::uint64_t target = 0;
    std::uint32_t serial = 0;
    std::uint32_t meta = ~0u;
    Writer writer = Writer::None;
    double v[4] = {};
    bool completed = false;
    bool rewound = false;
};

#if defined(_MSC_VER) && !defined(__clang__)
#pragma warning(push)
#pragma warning(disable : 4324)  // the chunks are padded to a cache line on purpose
#endif
struct alignas(64) FloatChunk {
    static constexpr std::uint32_t kCap = kStageFloatChunkSize;
    static constexpr std::uint32_t kWords = kCap / 64;

    std::uint64_t active[kWords] = {};
    std::uint64_t paused[kWords] = {};
    std::int64_t phase_loops[kCap] = {};
    std::uint64_t phase_frac[kCap] = {};
    double step_per_ns_2p64[kCap] = {};
    float from[kCap] = {};
    float delta[kCap] = {};
    float value[kCap] = {};
    std::uint16_t ease[kCap] = {};
    std::uint8_t loop_mode[kCap] = {};
    std::uint8_t flags[kCap] = {};
    std::uint8_t writer[kCap] = {};

    // Cold fields (never touched by the hot inside-loop float step)
    double scaled_inv_dur_ns[kCap] = {};
    float to[kCap] = {};
    std::int64_t own_rate[kCap] = {};
    std::int64_t rate[kCap] = {};
    float duration[kCap] = {};
    float delay[kCap] = {};
    std::int32_t loops[kCap] = {};
    std::uint32_t serial[kCap] = {};
    std::uint32_t tag[kCap] = {};
    std::uint16_t group[kCap] = {};
    std::uint64_t target[kCap] = {};
    std::uint32_t meta[kCap] = {};
    RowRef target_next[kCap] = {};

    std::uint32_t active_count = 0;
    std::uint32_t frame_count = 0;
    std::uint32_t late_count = 0;
    std::uint32_t writer_count = 0;
    std::uint32_t special_flags_count = 0;  // unscaled | snap | instant
    std::vector<StageEvent> local_events;
    std::vector<PendingWrite> local_writes;
    std::vector<std::uint32_t> local_ended;
};

struct alignas(64) WideChunk {
    static constexpr std::uint32_t kCap = kStageWideChunkSize;
    static constexpr std::uint32_t kWords = kCap / 64;

    std::uint64_t active[kWords] = {};
    std::uint64_t paused[kWords] = {};
    std::int64_t phase_loops[kCap] = {};
    std::uint64_t phase_frac[kCap] = {};
    double scaled_inv_dur_ns[kCap] = {};
    double from[kCap][4] = {};
    double to[kCap][4] = {};
    double value[kCap][4] = {};
    std::uint16_t ease[kCap] = {};
    std::uint8_t loop_mode[kCap] = {};
    std::uint8_t flags[kCap] = {};
    std::uint8_t writer[kCap] = {};

    std::int64_t own_rate[kCap] = {};
    std::int64_t rate[kCap] = {};
    float duration[kCap] = {};
    float delay[kCap] = {};
    std::int32_t loops[kCap] = {};
    std::uint32_t serial[kCap] = {};
    std::uint32_t tag[kCap] = {};
    std::uint16_t group[kCap] = {};
    std::uint64_t target[kCap] = {};
    std::uint32_t meta[kCap] = {};
    RowRef target_next[kCap] = {};

    std::uint32_t active_count = 0;
    std::uint32_t frame_count = 0;
    std::uint32_t late_count = 0;
};
#if defined(_MSC_VER) && !defined(__clang__)
#pragma warning(pop)
#endif

// Open-addressed table mapping serial -> RowRef using backward-shift deletion (0 tombstones, 0 allocs after warm-up).
struct SerialMap {
    struct Slot { std::uint32_t key = 0; RowRef val{}; std::uint8_t occupied = 0; };
    std::vector<Slot> slots;
    std::uint32_t count = 0;

    SerialMap() : slots(4096) {}

    static std::size_t hash_key(std::uint32_t k) noexcept { return static_cast<std::size_t>(k) * 2654435761u; }

    void grow(std::size_t cap) {
        std::vector<Slot> old = std::move(slots);
        slots.assign(cap, Slot{});
        count = 0;
        for (const Slot& s : old) if (s.occupied != 0) insert(s.key, s.val);
    }

    void insert(std::uint32_t key, RowRef val) {
        if ((count + 1) * 10 >= slots.size() * 7) grow(slots.size() * 2);
        const std::size_t mask = slots.size() - 1;
        std::size_t i = hash_key(key) & mask;
        for (;;) {
            Slot& s = slots[i];
            if (s.occupied == 0) { s = Slot{key, val, 1}; ++count; return; }
            if (s.key == key) { s.val = val; return; }
            i = (i + 1) & mask;
        }
    }

    [[nodiscard]] RowRef find(std::uint32_t key) const noexcept {
        if (key == 0 || count == 0) return {};
        const std::size_t mask = slots.size() - 1;
        std::size_t i = hash_key(key) & mask;
        for (;;) {
            const Slot& s = slots[i];
            if (s.occupied == 0) return {};
            if (s.key == key) return s.val;
            i = (i + 1) & mask;
        }
    }

    void erase(std::uint32_t key) noexcept {
        if (key == 0 || count == 0) return;
        const std::size_t mask = slots.size() - 1;
        std::size_t i = hash_key(key) & mask;
        for (;;) {
            if (slots[i].occupied == 0) return;
            if (slots[i].key == key) break;
            i = (i + 1) & mask;
        }
        --count;
        std::size_t gap = i;
        for (;;) {
            i = (i + 1) & mask;
            if (slots[i].occupied == 0) { slots[gap] = Slot{}; return; }
            const std::size_t ideal = hash_key(slots[i].key) & mask;
            if (((i - ideal) & mask) >= ((i - gap) & mask)) {
                slots[gap] = slots[i];
                gap = i;
            }
        }
    }
};

enum class TargetKind : std::uint8_t { Entity = 0, Material = 1, AudioBus = 2, AudioParameter = 3, Other = 4 };

TargetKind target_kind_of(Writer w) noexcept {
    switch (w) {
        case Writer::EntityField:
        case Writer::PropertyBlock: return TargetKind::Entity;
        case Writer::RuntimeMaterial: return TargetKind::Material;
        case Writer::AudioBus: return TargetKind::AudioBus;
        case Writer::AudioParameter: return TargetKind::AudioParameter;
        case Writer::None:
        case Writer::ManagedSetter: return TargetKind::Other;
    }
    return TargetKind::Other;
}

struct TargetKey {
    std::uint64_t target = 0;
    TargetKind kind = TargetKind::Other;
    friend bool operator==(TargetKey, TargetKey) = default;
};

// Open-addressed map (TargetKind, target) -> intrusive head RowRef using backward-shift deletion (0 tombstones, 0 allocs after warm-up).
struct TargetHeads {
    struct Slot { TargetKey key{}; RowRef head{}; std::uint8_t occupied = 0; };
    std::vector<Slot> slots;
    std::uint32_t count = 0;

    TargetHeads() : slots(1024) {}

    static std::size_t hash_key(TargetKey tk) noexcept {
        std::uint64_t k = tk.target ^ (static_cast<std::uint64_t>(tk.kind) * 0x9e3779b97f4a7c15ULL);
        k ^= k >> 33;
        k *= 0xff51afd7ed558ccdULL;
        k ^= k >> 33;
        return static_cast<std::size_t>(k);
    }

    void grow(std::size_t cap) {
        std::vector<Slot> old = std::move(slots);
        slots.assign(cap, Slot{});
        count = 0;
        for (const Slot& s : old) if (s.occupied != 0) set(s.key, s.head);
    }

    [[nodiscard]] RowRef find(TargetKey key) const noexcept {
        if (count == 0) return {};
        const std::size_t mask = slots.size() - 1;
        std::size_t i = hash_key(key) & mask;
        for (;;) {
            const Slot& s = slots[i];
            if (s.occupied == 0) return {};
            if (s.key == key) return s.head;
            i = (i + 1) & mask;
        }
    }

    void set(TargetKey key, RowRef head) {
        if (!head.valid()) { erase(key); return; }
        if ((count + 1) * 10 >= slots.size() * 7) grow(slots.size() * 2);
        const std::size_t mask = slots.size() - 1;
        std::size_t i = hash_key(key) & mask;
        for (;;) {
            Slot& s = slots[i];
            if (s.occupied == 0) { s = Slot{key, head, 1}; ++count; return; }
            if (s.key == key) { s.head = head; return; }
            i = (i + 1) & mask;
        }
    }

    void erase(TargetKey key) noexcept {
        if (count == 0) return;
        const std::size_t mask = slots.size() - 1;
        std::size_t i = hash_key(key) & mask;
        for (;;) {
            if (slots[i].occupied == 0) return;
            if (slots[i].key == key) break;
            i = (i + 1) & mask;
        }
        --count;
        std::size_t gap = i;
        for (;;) {
            i = (i + 1) & mask;
            if (slots[i].occupied == 0) { slots[gap] = Slot{}; return; }
            const std::size_t ideal = hash_key(slots[i].key) & mask;
            if (((i - ideal) & mask) >= ((i - gap) & mask)) {
                slots[gap] = slots[i];
                gap = i;
            }
        }
    }
};

struct StepOutcome {
    bool write = false;
    bool started = false;
    bool loop_done = false;
    bool completed = false;
    bool rewound = false;
    std::int32_t loop = 0;
};

double stage_inv_dur_ns(std::int64_t rate, double duration) noexcept {
    if (rate == 0 || !(duration > 0.0)) return 0.0;
    const double ms = std::round(duration * 1000.0);
    if (ms >= 1.0 && std::fabs(duration * 1000.0 - ms) <= 1e-6 * ms) duration = ms * 1e-3;
    const double raw = from_scale(rate) / (duration * kNsPerSec);
    return raw > 0.0 ? std::nextafter(raw, std::numeric_limits<double>::infinity())
                     : std::nextafter(raw, -std::numeric_limits<double>::infinity());
}

core::LoopStep delta_to_step(std::int64_t dt_ns, double scaled_inv_dur_ns) noexcept {
    const double loops = static_cast<double>(dt_ns) * scaled_inv_dur_ns;
    if (!std::isfinite(loops) || loops == 0.0) return {};
    const double whole = std::floor(loops);
    const double frac = loops - whole;
    const auto w = static_cast<std::int64_t>(whole);
    const auto f = frac >= 1.0 ? ~std::uint64_t{0} : frac <= 0.0 ? std::uint64_t{0} : static_cast<std::uint64_t>(frac * kTwoPow64);
    return core::LoopStep{w, f};
}

StepOutcome advance_stage_clock(std::int64_t& phase_loops, std::uint64_t& phase_frac, std::int32_t loops, std::int64_t rate,
                                std::uint8_t flags, std::int64_t dt_ns, double scaled_inv_dur_ns) noexcept {
    StepOutcome out;
    if (dt_ns <= 0 || rate == 0) return out;
    const core::LoopTime prev{phase_loops, phase_frac};
    const core::LoopStep step = delta_to_step(dt_ns, scaled_inv_dur_ns);
    if (step.whole == 0 && step.fraction == 0) return out;
    const core::LoopTime next = core::advanced(prev, step);
    phase_loops = next.loops;
    phase_frac = next.fraction;
    if (rate > 0) {
        if ((flags & kStageInstant) != 0) {
            if (next.loops >= 1) {
                phase_loops = 1;
                phase_frac = 0;
                out.started = prev.loops < 0;
                out.completed = true;
                out.write = true;
            }
            return out;
        }
        if (prev.loops < 0) {
            if (next.loops < 0) return out;
            out.started = true;
        }
        if (loops > 0 && next.loops >= loops) {
            phase_loops = loops;
            phase_frac = 0;
            out.completed = true;
            out.write = true;
            return out;
        }
        if (next.loops > std::max<std::int64_t>(prev.loops, 0)) {
            out.loop_done = true;
            out.loop = static_cast<std::int32_t>(std::min<std::int64_t>(next.loops, std::numeric_limits<std::int32_t>::max()));
        }
        out.write = true;
        return out;
    }
    // Negative rate: plays backward to phase 0
    if (next.loops < 0 || (next.loops == 0 && next.fraction == 0)) {
        phase_loops = 0;
        phase_frac = 0;
        out.rewound = true;
        out.write = true;
        return out;
    }
    if (next.loops < prev.loops) {
        out.loop_done = true;
        out.loop = static_cast<std::int32_t>(std::max<std::int64_t>(next.loops, 0));
    }
    out.write = true;
    return out;
}

float eval_float_at(const EaseTable* tables, float from, float to, std::uint16_t ease, std::uint8_t loop_mode, std::uint8_t flags,
                    std::int64_t phase_loops, std::uint64_t phase_frac) noexcept {
    const std::int64_t lp = phase_loops < 0 ? 0 : phase_loops;
    double t = phase_loops < 0 ? 0.0 : static_cast<double>(phase_frac) * kInvTwoPow64;
    if (loop_mode == static_cast<std::uint8_t>(Loop::Yoyo) && (lp & 1) != 0) t = 1.0 - t;
    const float e = eased(tables, ease, t);
    float v = from + (to - from) * e;
    if (loop_mode == static_cast<std::uint8_t>(Loop::Incremental) && lp > 0) v += (to - from) * static_cast<float>(lp);
    if ((flags & kStageSnap) != 0) v = std::round(v);
    return v;
}

float eval_float_end(float from, float to, std::int32_t loops, std::uint8_t loop_mode, std::uint8_t flags) noexcept {
    float v = to;
    if (loop_mode == static_cast<std::uint8_t>(Loop::Yoyo) && loops > 0 && (loops & 1) == 0) v = from;
    else if (loop_mode == static_cast<std::uint8_t>(Loop::Incremental) && loops > 1) v = from + (to - from) * static_cast<float>(loops);
    if ((flags & kStageSnap) != 0) v = std::round(v);
    return v;
}

void eval_wide_at(const EaseTable* tables, const double from[4], const double to[4], std::uint8_t comps, schema::Kind kind,
                  std::uint16_t ease, std::uint8_t loop_mode, std::uint8_t flags, std::int64_t phase_loops, std::uint64_t phase_frac, double out[4]) noexcept {
    const std::int64_t lp = phase_loops < 0 ? 0 : phase_loops;
    double t = phase_loops < 0 ? 0.0 : static_cast<double>(phase_frac) * kInvTwoPow64;
    if (loop_mode == static_cast<std::uint8_t>(Loop::Yoyo) && (lp & 1) != 0) t = 1.0 - t;
    const float e = eased(tables, ease, t);
    if (kind == schema::Kind::Quat) {
        const schema::Quat a{static_cast<float>(from[0]), static_cast<float>(from[1]), static_cast<float>(from[2]), static_cast<float>(from[3])};
        const schema::Quat b{static_cast<float>(to[0]), static_cast<float>(to[1]), static_cast<float>(to[2]), static_cast<float>(to[3])};
        const schema::Quat q = slerp_quat(a, b, e);
        out[0] = static_cast<double>(q.x); out[1] = static_cast<double>(q.y);
        out[2] = static_cast<double>(q.z); out[3] = static_cast<double>(q.w);
        return;
    }
    if (kind == schema::Kind::Bool) {
        out[0] = e >= 0.5f ? to[0] : from[0];
        out[1] = out[2] = out[3] = 0;
        return;
    }
    for (std::uint8_t k = 0; k < comps; ++k) {
        double v = from[k] + (to[k] - from[k]) * static_cast<double>(e);
        if (loop_mode == static_cast<std::uint8_t>(Loop::Incremental) && lp > 0) v += (to[k] - from[k]) * static_cast<double>(lp);
        if ((flags & kStageSnap) != 0) v = std::round(v);
        out[k] = v;
    }
    for (std::uint8_t k = comps; k < 4; ++k) out[k] = 0;
}

void eval_wide_end(const double from[4], const double to[4], std::uint8_t comps, std::int32_t loops, std::uint8_t loop_mode, std::uint8_t flags, double out[4]) noexcept {
    for (std::uint8_t k = 0; k < comps; ++k) {
        double v = to[k];
        if (loop_mode == static_cast<std::uint8_t>(Loop::Yoyo) && loops > 0 && (loops & 1) == 0) v = from[k];
        else if (loop_mode == static_cast<std::uint8_t>(Loop::Incremental) && loops > 1) v = from[k] + (to[k] - from[k]) * static_cast<double>(loops);
        if ((flags & kStageSnap) != 0) v = std::round(v);
        out[k] = v;
    }
    for (std::uint8_t k = comps; k < 4; ++k) out[k] = 0;
}

void write_entity_field_value(void* comp, const FieldBinding& b, const double v[4]) noexcept {
    auto* dst = static_cast<std::uint8_t*>(comp) + b.offset;
    switch (b.kind) {
        case schema::Kind::Bool: { const bool x = v[0] != 0.0; std::memcpy(dst, &x, sizeof x); return; }
        case schema::Kind::I8: { const auto x = core::saturate_cast<std::int8_t>(std::round(v[0])); std::memcpy(dst, &x, sizeof x); return; }
        case schema::Kind::I16: { const auto x = core::saturate_cast<std::int16_t>(std::round(v[0])); std::memcpy(dst, &x, sizeof x); return; }
        case schema::Kind::I32: { const auto x = core::saturate_cast<std::int32_t>(std::round(v[0])); std::memcpy(dst, &x, sizeof x); return; }
        case schema::Kind::U8: { const auto x = core::saturate_cast<std::uint8_t>(std::round(v[0])); std::memcpy(dst, &x, sizeof x); return; }
        case schema::Kind::U16: { const auto x = core::saturate_cast<std::uint16_t>(std::round(v[0])); std::memcpy(dst, &x, sizeof x); return; }
        case schema::Kind::U32: { const auto x = core::saturate_cast<std::uint32_t>(std::round(v[0])); std::memcpy(dst, &x, sizeof x); return; }
        case schema::Kind::F32: { const auto x = static_cast<float>(v[0]); std::memcpy(dst, &x, sizeof x); return; }
        case schema::Kind::F64: { std::memcpy(dst, &v[0], sizeof(double)); return; }
        case schema::Kind::Vec2:
        case schema::Kind::Vec3:
        case schema::Kind::Vec4:
        case schema::Kind::Quat:
        case schema::Kind::Color: {
            float f[4] = {static_cast<float>(v[0]), static_cast<float>(v[1]), static_cast<float>(v[2]), static_cast<float>(v[3])};
            std::memcpy(dst, f, sizeof(float) * b.components);
            return;
        }
        default: return;
    }
}

bool world_frame_writes_refused(ecs::World* world) noexcept {
    if (world == nullptr) return false;
    if (const State* st = state_of(*world); st != nullptr && st->sim != nullptr && st->sim->recording()) return true;
    static constexpr ecs::TypeId kNetTimeHash = core::fnv1a64("NetTime");
    if (schema::find_type(kNetTimeHash) != nullptr) {
        for (const auto& a : world->archetypes())
            if (a->has(kNetTimeHash) && a->entity_count() != 0) return true;
    }
    return false;
}

bool check_stage_spec(const StageSpec& ss, double span, double& out_duration, std::string& why) {
    const Spec& spec = ss.spec;
    if (!std::isfinite(spec.duration) || !std::isfinite(spec.delay) || !std::isfinite(spec.time_scale)) { why = "a duration, delay or rate is not finite"; return false; }
    if (spec.duration < 0 || spec.delay < 0) { why = "a duration, speed or delay is negative"; return false; }
    if (spec.loops == 0 || spec.loops < -1) { why = "loops must be at least 1 or -1 (endless)"; return false; }
    if (static_cast<std::uint16_t>(spec.ease) >= kEaseCount) { why = "the ease is not one of the 31"; return false; }
    if (static_cast<std::uint8_t>(spec.loop) > static_cast<std::uint8_t>(Loop::Incremental)) { why = "the loop mode is not Restart, Yoyo or Incremental"; return false; }
    out_duration = spec.duration;
    if (spec.by_speed) {
        if (!(spec.duration > 0)) { why = "a speed of 0 never arrives"; return false; }
        out_duration = span / spec.duration;
        if (!std::isfinite(out_duration)) { why = "the span over the speed is not finite"; return false; }
    }
    if (!(out_duration > 0) && spec.loops == -1) { why = "an endless tween needs a duration above 0"; return false; }
    if (spec.time_scale < 0 && spec.loops == -1) { why = "an endless tween with a negative rate has no end to start from"; return false; }
    if (spec.time_scale < 0 && spec.delay > 0) { why = "a tween with a negative rate starts at its end and takes no delay"; return false; }
    return true;
}

struct StageRegistry {
    std::mutex mu;
    std::vector<std::pair<std::uint64_t, std::unique_ptr<Stage>>> stages;
};

StageRegistry& stage_registry() {
    static auto* r = new StageRegistry();
    return *r;
}

}  // namespace

namespace detail {
void destroy_stage(ecs::World& w) {
    if (State* st = state_of(w)) st->stage = nullptr;
    std::lock_guard<std::mutex> lock(stage_registry().mu);
    auto& list = stage_registry().stages;
    for (std::size_t i = 0; i < list.size(); ++i) {
        if (list[i].first != w.id()) continue;
        list[i] = std::move(list.back());
        list.pop_back();
        return;
    }
}
}  // namespace detail

struct Stage::Impl {
    ecs::World* world = nullptr;
    const EaseTable* tables = nullptr;
    std::vector<std::unique_ptr<FloatChunk>> fchunks;
    std::vector<std::unique_ptr<WideChunk>> wchunks;
    std::vector<RowRef> ffree;
    std::vector<RowRef> wfree;
    std::vector<RowMeta> metas;
    std::vector<std::uint32_t> meta_free;
    SerialMap by_serial;
    TargetHeads by_target;
    std::vector<TweenGroupTimeScale> groups;
    std::vector<StageEvent> events;
    std::vector<ManagedValue> managed_values;
    std::size_t prev_step_events = 0;
    std::size_t prev_step_managed = 0;
    std::vector<PendingWrite> pending_writes;
    std::vector<RowRef> to_free;
    std::uint32_t next_serial = 1;
    std::uint32_t active_float = 0;
    std::uint32_t active_wide = 0;
    std::uint32_t frame_total = 0;
    std::uint32_t late_total = 0;
    std::uint64_t frame_writes = 0;
    std::uint64_t last_frame_cycle = ~std::uint64_t{0};

    explicit Impl(ecs::World* w) : world(w), tables(ease_tables().data()) {
        if (w != nullptr) {
            if (const TweenSettings* s = settings_of(*w))
                groups.assign(s->groups.begin(), s->groups.end());
        }
    }

    Handle make_stage_handle(std::uint64_t target, std::uint32_t serial) const noexcept {
        return world != nullptr ? make_handle(*world, target, serial, Lane::Stage) : Handle{target, serial, Lane::Stage, 0, 0};
    }

    RowRef find_handle_row(Handle h) const {
        if (!h.valid()) return {};
        if (h.lane != Lane::Stage && h.lane != Lane::Field) return {};
        if (world != nullptr && !own_handle(*world, h)) return {};
        const RowRef ref = by_serial.find(h.serial);
        if (!ref.valid()) return {};
        if (h.lane == Lane::Field) {
            const std::uint8_t wr = ref.is_wide() ? wchunks[ref.chunk()]->writer[ref.row()] : fchunks[ref.chunk()]->writer[ref.row()];
            if (wr != static_cast<std::uint8_t>(Writer::EntityField)) return {};
        }
        return ref;
    }

    std::uint32_t alloc_serial(std::uint32_t preferred) noexcept {
        if (preferred != 0) return preferred;
        std::uint32_t s = next_serial++;
        if (next_serial == 0 || next_serial >= 0x80000000u) next_serial = 1;
        return s;
    }

    std::int64_t group_rate_raw(std::uint16_t group) const noexcept {
        for (const TweenGroupTimeScale& g : groups) if (g.group == group) return g.time_scale;
        return kTimeScaleOne;
    }

    std::uint32_t alloc_meta() {
        if (!meta_free.empty()) {
            const std::uint32_t idx = meta_free.back();
            meta_free.pop_back();
            metas[idx] = RowMeta{};
            metas[idx].in_use = true;
            return idx;
        }
        const auto idx = static_cast<std::uint32_t>(metas.size());
        metas.emplace_back();
        metas.back().in_use = true;
        return idx;
    }

    void free_meta(std::uint32_t idx) noexcept {
        if (idx == ~0u || idx >= metas.size() || !metas[idx].in_use) return;
        metas[idx].in_use = false;
        metas[idx].prop_name.clear();
        meta_free.push_back(idx);
    }

    RowRef alloc_float() {
        if (!ffree.empty()) {
            const RowRef r = ffree.back();
            ffree.pop_back();
            return r;
        }
        const auto ch = static_cast<std::uint32_t>(fchunks.size());
        fchunks.push_back(std::make_unique<FloatChunk>());
        ffree.reserve(ffree.size() + FloatChunk::kCap);
        for (std::uint32_t r = FloatChunk::kCap; r-- > 1;) ffree.push_back(RowRef::make(false, ch, r));
        return RowRef::make(false, ch, 0);
    }

    RowRef alloc_wide() {
        if (!wfree.empty()) {
            const RowRef r = wfree.back();
            wfree.pop_back();
            return r;
        }
        const auto ch = static_cast<std::uint32_t>(wchunks.size());
        wchunks.push_back(std::make_unique<WideChunk>());
        wfree.reserve(wfree.size() + WideChunk::kCap);
        for (std::uint32_t r = WideChunk::kCap; r-- > 1;) wfree.push_back(RowRef::make(true, ch, r));
        return RowRef::make(true, ch, 0);
    }

    RowRef& target_next_of(RowRef ref) noexcept {
        return ref.is_wide() ? wchunks[ref.chunk()]->target_next[ref.row()] : fchunks[ref.chunk()]->target_next[ref.row()];
    }

    void link_target(Writer writer, std::uint64_t target, RowRef ref) {
        if (target == 0 && target_kind_of(writer) == TargetKind::Other) { target_next_of(ref) = {}; return; }
        const TargetKey key{target, target_kind_of(writer)};
        target_next_of(ref) = by_target.find(key);
        by_target.set(key, ref);
    }

    void unlink_target(Writer writer, std::uint64_t target, RowRef ref) noexcept {
        if (target == 0 && target_kind_of(writer) == TargetKind::Other) return;
        const TargetKey key{target, target_kind_of(writer)};
        RowRef cur = by_target.find(key);
        RowRef prev{};
        while (cur.valid()) {
            const RowRef next = target_next_of(cur);
            if (cur == ref) {
                if (!prev.valid()) by_target.set(key, next);
                else target_next_of(prev) = next;
                target_next_of(ref) = {};
                return;
            }
            prev = cur;
            cur = next;
        }
    }

    bool row_same_property(RowRef ref, Writer writer, std::uint32_t new_meta) const noexcept {
        const std::uint8_t row_writer = ref.is_wide() ? wchunks[ref.chunk()]->writer[ref.row()] : fchunks[ref.chunk()]->writer[ref.row()];
        if (row_writer != static_cast<std::uint8_t>(writer)) return false;
        if (writer == Writer::AudioBus) return true;
        const std::uint32_t row_meta = ref.is_wide() ? wchunks[ref.chunk()]->meta[ref.row()] : fchunks[ref.chunk()]->meta[ref.row()];
        if (row_meta == ~0u || new_meta == ~0u) return false;
        const RowMeta& a = metas[row_meta];
        const RowMeta& b = metas[new_meta];
        if (writer == Writer::EntityField) return a.field.type == b.field.type && a.field.offset == b.field.offset;
        if (writer == Writer::AudioParameter) return a.prop_name == b.prop_name;
        return a.prop_kind == b.prop_kind && a.prop_name == b.prop_name;
    }

    void kill_overlapping_property(Writer writer, std::uint64_t target, std::uint32_t meta_idx) {
        if (writer == Writer::None || writer == Writer::ManagedSetter) return;
        const TargetKey key{target, target_kind_of(writer)};
        to_free.clear();
        for (RowRef cur = by_target.find(key); cur.valid(); cur = target_next_of(cur)) {
            if (row_same_property(cur, writer, meta_idx)) to_free.push_back(cur);
        }
        for (const RowRef ref : to_free) {
            const std::uint64_t old_target = ref.is_wide() ? wchunks[ref.chunk()]->target[ref.row()] : fchunks[ref.chunk()]->target[ref.row()];
            const std::uint32_t old_serial = ref.is_wide() ? wchunks[ref.chunk()]->serial[ref.row()] : fchunks[ref.chunk()]->serial[ref.row()];
            events.push_back(StageEvent{old_target, old_serial, 0, TweenEventKind::Killed});
            release_row(ref);
        }
        to_free.clear();
    }

    void release_row(RowRef ref) noexcept {
        if (!ref.valid()) return;
        if (!ref.is_wide()) {
            FloatChunk& c = *fchunks[ref.chunk()];
            const std::uint32_t r = ref.row();
            const std::uint64_t bit = std::uint64_t{1} << (r & 63u);
            if ((c.active[r >> 6] & bit) == 0) return;
            c.active[r >> 6] &= ~bit;
            c.paused[r >> 6] &= ~bit;
            --c.active_count;
            --active_float;
            if ((c.flags[r] & kStageLate) != 0) { --c.late_count; --late_total; }
            else { --c.frame_count; --frame_total; }
            if (c.writer[r] != static_cast<std::uint8_t>(Writer::None)) --c.writer_count;
            if ((c.flags[r] & (kStageUnscaled | kStageSnap | kStageInstant)) != 0) --c.special_flags_count;
            by_serial.erase(c.serial[r]);
            unlink_target(static_cast<Writer>(c.writer[r]), c.target[r], ref);
            free_meta(c.meta[r]);
            c.meta[r] = ~0u;
            c.serial[r] = 0;
            c.target[r] = 0;
            ffree.push_back(ref);
            return;
        }
        WideChunk& c = *wchunks[ref.chunk()];
        const std::uint32_t r = ref.row();
        const std::uint64_t bit = std::uint64_t{1} << (r & 63u);
        if ((c.active[r >> 6] & bit) == 0) return;
        c.active[r >> 6] &= ~bit;
        c.paused[r >> 6] &= ~bit;
        --c.active_count;
        --active_wide;
        if ((c.flags[r] & kStageLate) != 0) { --c.late_count; --late_total; }
        else { --c.frame_count; --frame_total; }
        by_serial.erase(c.serial[r]);
        unlink_target(static_cast<Writer>(c.writer[r]), c.target[r], ref);
        free_meta(c.meta[r]);
        c.meta[r] = ~0u;
        c.serial[r] = 0;
        c.target[r] = 0;
        wfree.push_back(ref);
    }

    bool apply_write(Writer writer, std::uint64_t target, std::uint32_t serial, std::uint32_t meta_idx, const double v[4], bool writes_refused) {
        switch (writer) {
            case Writer::None: return true;
            case Writer::EntityField: {
                if (world == nullptr || meta_idx == ~0u) return false;
                if (writes_refused) {
                    fail_stage("frame write on entity field refused while a recorder or replication session is active (decision D2)");
                    return false;
                }
                const ecs::Entity e = ecs::Entity::from_id(target);
                if (!world->alive(e)) return false;
                const FieldBinding& fb = metas[meta_idx].field;
                void* comp = world->get(e, fb.type);
                if (comp == nullptr) return false;
                write_entity_field_value(comp, fb, v);
                ++frame_writes;
                return true;
            }
            case Writer::PropertyBlock: {
                if (meta_idx == ~0u || g_present_writers.write_property_block == nullptr) return false;
                const float f[4] = {static_cast<float>(v[0]), static_cast<float>(v[1]), static_cast<float>(v[2]), static_cast<float>(v[3])};
                return g_present_writers.write_property_block(world, target, metas[meta_idx].prop_kind, metas[meta_idx].prop_name, f);
            }
            case Writer::RuntimeMaterial: {
                if (meta_idx == ~0u || g_present_writers.write_material == nullptr) return false;
                const float f[4] = {static_cast<float>(v[0]), static_cast<float>(v[1]), static_cast<float>(v[2]), static_cast<float>(v[3])};
                return g_present_writers.write_material(target, metas[meta_idx].prop_kind, metas[meta_idx].prop_name, f);
            }
            case Writer::AudioBus: {
                if (g_present_writers.write_audio_bus == nullptr) return false;
                return g_present_writers.write_audio_bus(static_cast<std::uint32_t>(target), static_cast<float>(v[0]));
            }
            case Writer::AudioParameter: {
                if (meta_idx == ~0u || g_present_writers.write_audio_param == nullptr) return false;
                return g_present_writers.write_audio_param(metas[meta_idx].prop_name, static_cast<float>(v[0]));
            }
            case Writer::ManagedSetter: {
                ManagedValue mv;
                mv.owner = target;
                mv.serial = serial;
                mv.kind = meta_idx != ~0u ? static_cast<std::uint8_t>(metas[meta_idx].value_kind) : static_cast<std::uint8_t>(schema::Kind::F32);
                mv.components = meta_idx != ~0u ? metas[meta_idx].components : 1;
                for (int k = 0; k < 4; ++k) mv.v[k] = v[k];
                managed_values.push_back(mv);
                return true;
            }
        }
        return true;
    }

    Handle add_float_row(Writer writer, std::uint64_t target, float from, float to, const StageSpec& ss, std::uint32_t meta_idx, std::uint32_t serial_in) {
        if (!std::isfinite(from) || !std::isfinite(to)) {
            free_meta(meta_idx);
            fail_stage("stage float tween target or start is not finite");
            return {};
        }
        if (ss.spec.relative) to = from + to;
        if (ss.spec.from) std::swap(from, to);
        double duration = 0;
        std::string why;
        if (!check_stage_spec(ss, std::fabs(static_cast<double>(to) - static_cast<double>(from)), duration, why)) {
            free_meta(meta_idx);
            fail_stage(why);
            return {};
        }
        const std::uint32_t ser = alloc_serial(serial_in);
        const std::int64_t own_r = to_scale(ss.spec.time_scale);
        const std::int64_t comb_r = combine_scales(own_r, group_rate_raw(ss.spec.group));
        std::uint8_t fl = 0;
        if (ss.unscaled) fl |= kStageUnscaled;
        if (ss.point == Point::Late) fl |= kStageLate;
        if (ss.spec.snap) fl |= kStageSnap;

        kill_overlapping_property(writer, target, meta_idx);

        // Zero duration without delay: write end value immediately and emit Completed
        if (!(duration > 0.0) && !(ss.spec.delay > 0.0)) {
            const float endv = eval_float_end(from, to, ss.spec.loops, static_cast<std::uint8_t>(ss.spec.loop), fl);
            const double dv[4] = {static_cast<double>(endv), 0, 0, 0};
            (void)apply_write(writer, target, ser, meta_idx, dv, world_frame_writes_refused(world));
            free_meta(meta_idx);
            events.push_back(StageEvent{target, ser, 0, TweenEventKind::Completed});
            return make_stage_handle(target, ser);
        }

        if (!(duration > 0.0) && ss.spec.delay > 0.0) {
            fl |= kStageInstant;
            duration = ss.spec.delay;
        }

        const RowRef ref = alloc_float();
        FloatChunk& c = *fchunks[ref.chunk()];
        const std::uint32_t r = ref.row();
        const std::uint64_t bit = std::uint64_t{1} << (r & 63u);
        c.active[r >> 6] |= bit;
        c.paused[r >> 6] &= ~bit;
        c.from[r] = from;
        c.to[r] = to;
        c.delta[r] = to - from;
        c.value[r] = from;
        c.ease[r] = static_cast<std::uint16_t>(ss.spec.ease);
        c.loop_mode[r] = static_cast<std::uint8_t>(ss.spec.loop);
        c.flags[r] = fl;
        c.writer[r] = static_cast<std::uint8_t>(writer);
        c.own_rate[r] = own_r;
        c.rate[r] = comb_r;
        c.duration[r] = static_cast<float>(duration);
        c.delay[r] = static_cast<float>(ss.spec.delay);
        c.loops[r] = ss.spec.loops;
        c.serial[r] = ser;
        c.tag[r] = ss.spec.tag;
        c.group[r] = ss.spec.group;
        c.target[r] = target;
        c.meta[r] = meta_idx;
        c.scaled_inv_dur_ns[r] = stage_inv_dur_ns(comb_r, duration);
        c.step_per_ns_2p64[r] = c.scaled_inv_dur_ns[r] * kTwoPow64;

        if (comb_r < 0 && ss.spec.loops > 0) {
            c.phase_loops[r] = ss.spec.loops;
            c.phase_frac[r] = 0;
        } else if (ss.spec.delay > 0.0) {
            const core::LoopTime stp = core::loop_time(-ss.spec.delay / duration);
            c.phase_loops[r] = stp.loops;
            c.phase_frac[r] = stp.fraction;
        } else {
            c.phase_loops[r] = 0;
            c.phase_frac[r] = 0;
        }

        ++c.active_count;
        ++active_float;
        if ((fl & kStageLate) != 0) { ++c.late_count; ++late_total; }
        else { ++c.frame_count; ++frame_total; }
        if (writer != Writer::None) ++c.writer_count;
        if ((fl & (kStageUnscaled | kStageSnap | kStageInstant)) != 0) ++c.special_flags_count;

        by_serial.insert(ser, ref);
        link_target(writer, target, ref);
        if (ss.spec.from) {
            const float init_v = (fl & kStageSnap) != 0 ? std::round(from) : from;
            c.value[r] = init_v;
            const double dv[4] = {static_cast<double>(init_v), 0, 0, 0};
            (void)apply_write(writer, target, ser, meta_idx, dv, world_frame_writes_refused(world));
        }
        return make_stage_handle(target, ser);
    }

    Handle add_wide_row(Writer writer, std::uint64_t target, schema::Kind kind, Value from, Value to, const StageSpec& ss, std::uint32_t meta_idx, std::uint32_t serial_in) {
        const std::uint8_t comps = field_components(kind);
        for (std::uint8_t k = 0; k < comps; ++k) {
            if (!std::isfinite(from.v[k]) || !std::isfinite(to.v[k])) {
                free_meta(meta_idx);
                fail_stage("stage tween value is not finite");
                return {};
            }
        }
        if (ss.spec.relative) {
            if (kind == schema::Kind::Quat) {
                const schema::Quat q = quat_mul({static_cast<float>(from.v[0]), static_cast<float>(from.v[1]), static_cast<float>(from.v[2]), static_cast<float>(from.v[3])},
                                                {static_cast<float>(to.v[0]), static_cast<float>(to.v[1]), static_cast<float>(to.v[2]), static_cast<float>(to.v[3])});
                to.v[0] = static_cast<double>(q.x); to.v[1] = static_cast<double>(q.y);
                to.v[2] = static_cast<double>(q.z); to.v[3] = static_cast<double>(q.w);
            } else if (kind != schema::Kind::Bool) {
                for (std::uint8_t k = 0; k < comps; ++k) to.v[k] = from.v[k] + to.v[k];
            }
        }
        if (ss.spec.from) for (std::uint8_t k = 0; k < 4; ++k) std::swap(from.v[k], to.v[k]);
        double span = 0;
        for (std::uint8_t k = 0; k < comps; ++k) span += (to.v[k] - from.v[k]) * (to.v[k] - from.v[k]);
        span = std::sqrt(span);
        double duration = 0;
        std::string why;
        if (!check_stage_spec(ss, span, duration, why)) {
            free_meta(meta_idx);
            fail_stage(why);
            return {};
        }
        if (meta_idx == ~0u) meta_idx = alloc_meta();
        metas[meta_idx].value_kind = kind;
        metas[meta_idx].components = comps;

        const std::uint32_t ser = alloc_serial(serial_in);
        const std::int64_t own_r = to_scale(ss.spec.time_scale);
        const std::int64_t comb_r = combine_scales(own_r, group_rate_raw(ss.spec.group));
        std::uint8_t fl = 0;
        if (ss.unscaled) fl |= kStageUnscaled;
        if (ss.point == Point::Late) fl |= kStageLate;
        if (ss.spec.snap) fl |= kStageSnap;

        kill_overlapping_property(writer, target, meta_idx);

        if (!(duration > 0.0) && !(ss.spec.delay > 0.0)) {
            double endv[4] = {};
            eval_wide_end(from.v, to.v, comps, ss.spec.loops, static_cast<std::uint8_t>(ss.spec.loop), fl, endv);
            (void)apply_write(writer, target, ser, meta_idx, endv, world_frame_writes_refused(world));
            free_meta(meta_idx);
            events.push_back(StageEvent{target, ser, 0, TweenEventKind::Completed});
            return make_stage_handle(target, ser);
        }
        if (!(duration > 0.0) && ss.spec.delay > 0.0) {
            fl |= kStageInstant;
            duration = ss.spec.delay;
        }

        const RowRef ref = alloc_wide();
        WideChunk& c = *wchunks[ref.chunk()];
        const std::uint32_t r = ref.row();
        const std::uint64_t bit = std::uint64_t{1} << (r & 63u);
        c.active[r >> 6] |= bit;
        c.paused[r >> 6] &= ~bit;
        for (int k = 0; k < 4; ++k) { c.from[r][k] = from.v[k]; c.to[r][k] = to.v[k]; c.value[r][k] = from.v[k]; }
        c.ease[r] = static_cast<std::uint16_t>(ss.spec.ease);
        c.loop_mode[r] = static_cast<std::uint8_t>(ss.spec.loop);
        c.flags[r] = fl;
        c.writer[r] = static_cast<std::uint8_t>(writer);
        c.own_rate[r] = own_r;
        c.rate[r] = comb_r;
        c.duration[r] = static_cast<float>(duration);
        c.delay[r] = static_cast<float>(ss.spec.delay);
        c.loops[r] = ss.spec.loops;
        c.serial[r] = ser;
        c.tag[r] = ss.spec.tag;
        c.group[r] = ss.spec.group;
        c.target[r] = target;
        c.meta[r] = meta_idx;
        c.scaled_inv_dur_ns[r] = stage_inv_dur_ns(comb_r, duration);

        if (comb_r < 0 && ss.spec.loops > 0) {
            c.phase_loops[r] = ss.spec.loops;
            c.phase_frac[r] = 0;
        } else if (ss.spec.delay > 0.0) {
            const core::LoopTime stp = core::loop_time(-ss.spec.delay / duration);
            c.phase_loops[r] = stp.loops;
            c.phase_frac[r] = stp.fraction;
        } else {
            c.phase_loops[r] = 0;
            c.phase_frac[r] = 0;
        }

        ++c.active_count;
        ++active_wide;
        if ((fl & kStageLate) != 0) { ++c.late_count; ++late_total; }
        else { ++c.frame_count; ++frame_total; }

        by_serial.insert(ser, ref);
        link_target(writer, target, ref);
        if (ss.spec.from) {
            eval_wide_at(tables, from.v, to.v, comps, kind, static_cast<std::uint16_t>(ss.spec.ease), static_cast<std::uint8_t>(ss.spec.loop), fl, 0, 0, c.value[r]);
            (void)apply_write(writer, target, ser, meta_idx, c.value[r], world_frame_writes_refused(world));
        }
        return make_stage_handle(target, ser);
    }

    void step_float_slow(FloatChunk& c, std::uint32_t ch_idx, std::uint32_t r, std::int64_t dt, bool has_writers) {
        const std::uint8_t fl = c.flags[r];
        const StepOutcome ad = advance_stage_clock(c.phase_loops[r], c.phase_frac[r], c.loops[r], c.rate[r], fl, dt, c.scaled_inv_dur_ns[r]);
        if (ad.started) c.local_events.push_back(StageEvent{c.target[r], c.serial[r], 0, TweenEventKind::Started});
        if (ad.loop_done) c.local_events.push_back(StageEvent{c.target[r], c.serial[r], ad.loop, TweenEventKind::LoopDone});
        if (ad.completed) {
            const float val = eval_float_end(c.from[r], c.to[r], c.loops[r], c.loop_mode[r], fl);
            c.value[r] = val;
            if (has_writers && c.writer[r] != static_cast<std::uint8_t>(Writer::None)) {
                c.local_writes.push_back(PendingWrite{RowRef::make(false, ch_idx, r), c.target[r], c.serial[r], c.meta[r],
                                                      static_cast<Writer>(c.writer[r]), {static_cast<double>(val), 0, 0, 0}, true, false});
            }
            c.local_events.push_back(StageEvent{c.target[r], c.serial[r], 0, TweenEventKind::Completed});
            c.local_ended.push_back(r);
            return;
        }
        if (ad.write) {
            const float val = eval_float_at(tables, c.from[r], c.to[r], c.ease[r], c.loop_mode[r], fl, c.phase_loops[r], c.phase_frac[r]);
            c.value[r] = val;
            if (has_writers && c.writer[r] != static_cast<std::uint8_t>(Writer::None)) {
                c.local_writes.push_back(PendingWrite{RowRef::make(false, ch_idx, r), c.target[r], c.serial[r], c.meta[r],
                                                      static_cast<Writer>(c.writer[r]), {static_cast<double>(val), 0, 0, 0}, false, ad.rewound});
            }
        }
        if (ad.rewound) {
            c.paused[r >> 6] |= (std::uint64_t{1} << (r & 63u));
            c.local_events.push_back(StageEvent{c.target[r], c.serial[r], 0, TweenEventKind::Rewound});
        }
    }

    std::uint32_t step_float_chunk(std::uint32_t ch_idx, bool want_late, std::int64_t scaled_ns, std::int64_t unscaled_ns) {
        FloatChunk& c = *fchunks[ch_idx];
        c.local_events.clear();
        c.local_writes.clear();
        c.local_ended.clear();
        if (c.active_count == 0) return 0;
        if (want_late ? c.late_count == 0 : c.frame_count == 0) return 0;

        const bool has_writers = c.writer_count != 0;
        const EaseTable* tbl = tables;
        std::uint32_t stepped = 0;

        // Dense fast path: uniform timing point, no special flags, no writers, positive scaled_ns.
        const bool uniform_plain = !has_writers && c.special_flags_count == 0 && (want_late ? c.frame_count == 0 : c.late_count == 0);
        if (uniform_plain) {
            if (scaled_ns <= 0) return 0;
            const double dtd = static_cast<double>(scaled_ns);
            for (std::uint32_t w = 0; w < FloatChunk::kWords; ++w) {
                std::uint64_t bits = c.active[w] & ~c.paused[w];
                if (bits == ~std::uint64_t{0}) {
                    const std::uint32_t base = w << 6;
                    stepped += 64;
                    for (std::uint32_t r = base; r < base + 64; ++r) {
                        const std::int64_t pl = c.phase_loops[r];
                        const double dfd = dtd * c.step_per_ns_2p64[r];
                        if (pl >= 0 && dfd > 0.0 && dfd < kTwoPow64) {
                            const auto df = static_cast<std::uint64_t>(dfd);
                            const std::uint64_t prev_f = c.phase_frac[r];
                            const std::uint64_t next_f = prev_f + df;
                            if (next_f >= prev_f) {
                                c.phase_frac[r] = next_f;
                                float tf = static_cast<float>(next_f >> 32) * kInvTwoPow32f;
                                const std::uint8_t lm = c.loop_mode[r];
                                if (lm == static_cast<std::uint8_t>(Loop::Yoyo) && (pl & 1) != 0) tf = 1.0f - tf;
                                const float e = eased_f32(tbl, c.ease[r], tf);
                                float val = c.from[r] + c.delta[r] * e;
                                if (lm == static_cast<std::uint8_t>(Loop::Incremental) && pl > 0) val += c.delta[r] * static_cast<float>(pl);
                                c.value[r] = val;
                                continue;
                            }
                        }
                        step_float_slow(c, ch_idx, r, scaled_ns, false);
                    }
                    continue;
                }
                while (bits != 0) {
                    const auto b = static_cast<std::uint32_t>(std::countr_zero(bits));
                    bits &= bits - 1;
                    const std::uint32_t r = (w << 6) | b;
                    ++stepped;
                    const std::int64_t pl = c.phase_loops[r];
                    const double dfd = dtd * c.step_per_ns_2p64[r];
                    if (pl >= 0 && dfd > 0.0 && dfd < kTwoPow64) {
                        const auto df = static_cast<std::uint64_t>(dfd);
                        const std::uint64_t prev_f = c.phase_frac[r];
                        const std::uint64_t next_f = prev_f + df;
                        if (next_f >= prev_f) {
                            c.phase_frac[r] = next_f;
                            float tf = static_cast<float>(next_f >> 32) * kInvTwoPow32f;
                            const std::uint8_t lm = c.loop_mode[r];
                            if (lm == static_cast<std::uint8_t>(Loop::Yoyo) && (pl & 1) != 0) tf = 1.0f - tf;
                            const float e = eased_f32(tbl, c.ease[r], tf);
                            float val = c.from[r] + c.delta[r] * e;
                            if (lm == static_cast<std::uint8_t>(Loop::Incremental) && pl > 0) val += c.delta[r] * static_cast<float>(pl);
                            c.value[r] = val;
                            continue;
                        }
                    }
                    step_float_slow(c, ch_idx, r, scaled_ns, false);
                }
            }
            return stepped;
        }

        for (std::uint32_t w = 0; w < FloatChunk::kWords; ++w) {
            std::uint64_t bits = c.active[w] & ~c.paused[w];
            while (bits != 0) {
                const auto b = static_cast<std::uint32_t>(std::countr_zero(bits));
                bits &= bits - 1;
                const std::uint32_t r = (w << 6) | b;
                const std::uint8_t fl = c.flags[r];
                if (((fl & kStageLate) != 0) != want_late) continue;
                const std::int64_t dt = (fl & kStageUnscaled) != 0 ? unscaled_ns : scaled_ns;
                if (dt <= 0) continue;
                ++stepped;

                const std::int64_t pl = c.phase_loops[r];
                if (pl >= 0 && (fl & kStageInstant) == 0) {
                    const double dfd = static_cast<double>(dt) * c.step_per_ns_2p64[r];
                    if (dfd > 0.0 && dfd < kTwoPow64) {
                        const auto df = static_cast<std::uint64_t>(dfd);
                        const std::uint64_t prev_f = c.phase_frac[r];
                        const std::uint64_t next_f = prev_f + df;
                        if (next_f >= prev_f) {
                            c.phase_frac[r] = next_f;
                            float tf = static_cast<float>(next_f >> 32) * kInvTwoPow32f;
                            const std::uint8_t lm = c.loop_mode[r];
                            if (lm == static_cast<std::uint8_t>(Loop::Yoyo) && (pl & 1) != 0) tf = 1.0f - tf;
                            const float e = eased_f32(tbl, c.ease[r], tf);
                            float val = c.from[r] + c.delta[r] * e;
                            if (lm == static_cast<std::uint8_t>(Loop::Incremental) && pl > 0) val += c.delta[r] * static_cast<float>(pl);
                            if ((fl & kStageSnap) != 0) val = std::round(val);
                            c.value[r] = val;
                            if (has_writers && c.writer[r] != static_cast<std::uint8_t>(Writer::None)) {
                                c.local_writes.push_back(PendingWrite{RowRef::make(false, ch_idx, r), c.target[r], c.serial[r], c.meta[r],
                                                                      static_cast<Writer>(c.writer[r]), {static_cast<double>(val), 0, 0, 0}, false, false});
                            }
                            continue;
                        }
                    }
                }
                step_float_slow(c, ch_idx, r, dt, has_writers);
            }
        }
        return stepped;
    }

    bool control_row(RowRef ref, Control ctrl, double arg) {
        if (!ref.valid()) return false;
        if (!ref.is_wide()) {
            FloatChunk& c = *fchunks[ref.chunk()];
            const std::uint32_t r = ref.row();
            const std::uint64_t bit = std::uint64_t{1} << (r & 63u);
            if ((c.active[r >> 6] & bit) == 0) return false;
            switch (ctrl) {
                case Control::Pause: c.paused[r >> 6] |= bit; return true;
                case Control::Resume: c.paused[r >> 6] &= ~bit; return true;
                case Control::Rewind: {
                    c.phase_loops[r] = 0; c.phase_frac[r] = 0;
                    if (c.delay[r] > 0.0f) {
                        const core::LoopTime stp = core::loop_time(-static_cast<double>(c.delay[r]) / static_cast<double>(c.duration[r]));
                        c.phase_loops[r] = stp.loops; c.phase_frac[r] = stp.fraction;
                    }
                    c.value[r] = c.from[r];
                    const double dv[4] = {static_cast<double>(c.value[r]), 0, 0, 0};
                    (void)apply_write(static_cast<Writer>(c.writer[r]), c.target[r], c.serial[r], c.meta[r], dv, world_frame_writes_refused(world));
                    c.paused[r >> 6] |= bit;
                    return true;
                }
                case Control::Restart: {
                    if (c.rate[r] < 0 && c.loops[r] > 0) { c.phase_loops[r] = c.loops[r]; c.phase_frac[r] = 0; }
                    else if (c.delay[r] > 0.0f) {
                        const core::LoopTime stp = core::loop_time(-static_cast<double>(c.delay[r]) / static_cast<double>(c.duration[r]));
                        c.phase_loops[r] = stp.loops; c.phase_frac[r] = stp.fraction;
                    } else { c.phase_loops[r] = 0; c.phase_frac[r] = 0; }
                    c.value[r] = c.rate[r] < 0 ? eval_float_end(c.from[r], c.to[r], c.loops[r], c.loop_mode[r], c.flags[r]) : c.from[r];
                    const double dv[4] = {static_cast<double>(c.value[r]), 0, 0, 0};
                    (void)apply_write(static_cast<Writer>(c.writer[r]), c.target[r], c.serial[r], c.meta[r], dv, world_frame_writes_refused(world));
                    c.paused[r >> 6] &= ~bit;
                    return true;
                }
                case Control::Complete: {
                    const float val = eval_float_end(c.from[r], c.to[r], c.loops[r], c.loop_mode[r], c.flags[r]);
                    c.value[r] = val;
                    const double dv[4] = {static_cast<double>(val), 0, 0, 0};
                    (void)apply_write(static_cast<Writer>(c.writer[r]), c.target[r], c.serial[r], c.meta[r], dv, world_frame_writes_refused(world));
                    events.push_back(StageEvent{c.target[r], c.serial[r], 0, TweenEventKind::Completed});
                    release_row(ref);
                    return true;
                }
                case Control::Kill: {
                    events.push_back(StageEvent{c.target[r], c.serial[r], 0, TweenEventKind::Killed});
                    release_row(ref);
                    return true;
                }
                case Control::Seek: {
                    if (!std::isfinite(arg)) { fail_stage("stage seek to a non-finite time"); return false; }
                    const double dur = static_cast<double>(c.duration[r]);
                    const core::LoopTime played = core::loop_time((arg - static_cast<double>(c.delay[r])) / dur);
                    c.phase_loops[r] = played.loops;
                    c.phase_frac[r] = played.fraction;
                    const std::int64_t last = (c.flags[r] & kStageInstant) != 0 ? 1 : c.loops[r];
                    if (last > 0 && c.phase_loops[r] >= last) {
                        const float val = eval_float_end(c.from[r], c.to[r], c.loops[r], c.loop_mode[r], c.flags[r]);
                        c.value[r] = val;
                        const double dv[4] = {static_cast<double>(val), 0, 0, 0};
                        (void)apply_write(static_cast<Writer>(c.writer[r]), c.target[r], c.serial[r], c.meta[r], dv, world_frame_writes_refused(world));
                        if (c.rate[r] >= 0) {
                            events.push_back(StageEvent{c.target[r], c.serial[r], 0, TweenEventKind::Completed});
                            release_row(ref);
                        } else { c.phase_loops[r] = last; c.phase_frac[r] = 0; }
                    } else if (c.phase_loops[r] >= 0) {
                        const float val = eval_float_at(tables, c.from[r], c.to[r], c.ease[r], c.loop_mode[r], c.flags[r], c.phase_loops[r], c.phase_frac[r]);
                        c.value[r] = val;
                        const double dv[4] = {static_cast<double>(val), 0, 0, 0};
                        (void)apply_write(static_cast<Writer>(c.writer[r]), c.target[r], c.serial[r], c.meta[r], dv, world_frame_writes_refused(world));
                    }
                    return true;
                }
                case Control::TimeScale: {
                    if (!std::isfinite(arg)) { fail_stage("stage rate is not finite"); return false; }
                    c.own_rate[r] = to_scale(arg);
                    c.rate[r] = combine_scales(c.own_rate[r], group_rate_raw(c.group[r]));
                    c.scaled_inv_dur_ns[r] = stage_inv_dur_ns(c.rate[r], static_cast<double>(c.duration[r]));
                    c.step_per_ns_2p64[r] = c.scaled_inv_dur_ns[r] * kTwoPow64;
                    return true;
                }
            }
            return false;
        }

        WideChunk& c = *wchunks[ref.chunk()];
        const std::uint32_t r = ref.row();
        const std::uint64_t bit = std::uint64_t{1} << (r & 63u);
        if ((c.active[r >> 6] & bit) == 0) return false;
        const std::uint32_t mid = c.meta[r];
        const schema::Kind kind = mid != ~0u ? metas[mid].value_kind : schema::Kind::F32;
        const std::uint8_t comps = mid != ~0u ? metas[mid].components : 1;
        switch (ctrl) {
            case Control::Pause: c.paused[r >> 6] |= bit; return true;
            case Control::Resume: c.paused[r >> 6] &= ~bit; return true;
            case Control::Rewind: {
                c.phase_loops[r] = 0; c.phase_frac[r] = 0;
                if (c.delay[r] > 0.0f) {
                    const core::LoopTime stp = core::loop_time(-static_cast<double>(c.delay[r]) / static_cast<double>(c.duration[r]));
                    c.phase_loops[r] = stp.loops; c.phase_frac[r] = stp.fraction;
                }
                for (int k = 0; k < 4; ++k) c.value[r][k] = c.from[r][k];
                (void)apply_write(static_cast<Writer>(c.writer[r]), c.target[r], c.serial[r], mid, c.value[r], world_frame_writes_refused(world));
                c.paused[r >> 6] |= bit;
                return true;
            }
            case Control::Restart: {
                if (c.rate[r] < 0 && c.loops[r] > 0) { c.phase_loops[r] = c.loops[r]; c.phase_frac[r] = 0; }
                else if (c.delay[r] > 0.0f) {
                    const core::LoopTime stp = core::loop_time(-static_cast<double>(c.delay[r]) / static_cast<double>(c.duration[r]));
                    c.phase_loops[r] = stp.loops; c.phase_frac[r] = stp.fraction;
                } else { c.phase_loops[r] = 0; c.phase_frac[r] = 0; }
                if (c.rate[r] < 0) eval_wide_end(c.from[r], c.to[r], comps, c.loops[r], c.loop_mode[r], c.flags[r], c.value[r]);
                else for (int k = 0; k < 4; ++k) c.value[r][k] = c.from[r][k];
                (void)apply_write(static_cast<Writer>(c.writer[r]), c.target[r], c.serial[r], mid, c.value[r], world_frame_writes_refused(world));
                c.paused[r >> 6] &= ~bit;
                return true;
            }
            case Control::Complete: {
                eval_wide_end(c.from[r], c.to[r], comps, c.loops[r], c.loop_mode[r], c.flags[r], c.value[r]);
                (void)apply_write(static_cast<Writer>(c.writer[r]), c.target[r], c.serial[r], mid, c.value[r], world_frame_writes_refused(world));
                events.push_back(StageEvent{c.target[r], c.serial[r], 0, TweenEventKind::Completed});
                release_row(ref);
                return true;
            }
            case Control::Kill: {
                events.push_back(StageEvent{c.target[r], c.serial[r], 0, TweenEventKind::Killed});
                release_row(ref);
                return true;
            }
            case Control::Seek: {
                if (!std::isfinite(arg)) { fail_stage("stage seek to a non-finite time"); return false; }
                const core::LoopTime played = core::loop_time((arg - static_cast<double>(c.delay[r])) / static_cast<double>(c.duration[r]));
                c.phase_loops[r] = played.loops; c.phase_frac[r] = played.fraction;
                const std::int64_t last = (c.flags[r] & kStageInstant) != 0 ? 1 : c.loops[r];
                if (last > 0 && c.phase_loops[r] >= last) {
                    eval_wide_end(c.from[r], c.to[r], comps, c.loops[r], c.loop_mode[r], c.flags[r], c.value[r]);
                    (void)apply_write(static_cast<Writer>(c.writer[r]), c.target[r], c.serial[r], mid, c.value[r], world_frame_writes_refused(world));
                    if (c.rate[r] >= 0) {
                        events.push_back(StageEvent{c.target[r], c.serial[r], 0, TweenEventKind::Completed});
                        release_row(ref);
                    } else { c.phase_loops[r] = last; c.phase_frac[r] = 0; }
                } else if (c.phase_loops[r] >= 0) {
                    eval_wide_at(tables, c.from[r], c.to[r], comps, kind, c.ease[r], c.loop_mode[r], c.flags[r], c.phase_loops[r], c.phase_frac[r], c.value[r]);
                    (void)apply_write(static_cast<Writer>(c.writer[r]), c.target[r], c.serial[r], mid, c.value[r], world_frame_writes_refused(world));
                }
                return true;
            }
            case Control::TimeScale: {
                if (!std::isfinite(arg)) { fail_stage("stage rate is not finite"); return false; }
                c.own_rate[r] = to_scale(arg);
                c.rate[r] = combine_scales(c.own_rate[r], group_rate_raw(c.group[r]));
                c.scaled_inv_dur_ns[r] = stage_inv_dur_ns(c.rate[r], static_cast<double>(c.duration[r]));
                return true;
            }
        }
        return false;
    }
};

void register_present_writers(const PresentWriters& writers) noexcept {
    g_present_writers = writers;
    g_present_ready.store(true, std::memory_order_release);
}

bool present_available() noexcept { return g_present_ready.load(std::memory_order_acquire); }

bool is_stage_handle(Handle h) noexcept { return h.valid() && static_cast<std::uint8_t>(h.lane) == kStageLane; }

Stage::Stage(ecs::World* world) : impl_(std::make_unique<Impl>(world)) {}
Stage::~Stage() = default;

Stage& Stage::of(ecs::World& world) {
    const std::uint64_t id = world.id();
    Stage* found = nullptr;
    {
        std::lock_guard<std::mutex> lock(stage_registry().mu);
        for (const auto& kv : stage_registry().stages) if (kv.first == id) { found = kv.second.get(); break; }
        if (found == nullptr) {
            stage_registry().stages.emplace_back(id, std::make_unique<Stage>(&world));
            found = stage_registry().stages.back().second.get();
        }
    }
    if (State* st = state_of(world)) st->stage = found;
    return *found;
}

Stage* Stage::find(ecs::World& world) noexcept {
    if (State* st = state_of(world); st != nullptr && st->stage != nullptr) return st->stage;
    std::lock_guard<std::mutex> lock(stage_registry().mu);
    for (const auto& kv : stage_registry().stages) if (kv.first == world.id()) return kv.second.get();
    return nullptr;
}

Handle Stage::start_float(Writer writer, std::uint64_t target, float from, float to, const StageSpec& s, std::uint32_t serial) {
    return impl_->add_float_row(writer, target, from, to, s, ~0u, serial);
}

Handle Stage::start_value(Writer writer, std::uint64_t target, schema::Kind kind, Value from, Value to, const StageSpec& s, std::uint32_t serial) {
    if (kind == schema::Kind::F32) return impl_->add_float_row(writer, target, static_cast<float>(from.v[0]), static_cast<float>(to.v[0]), s, ~0u, serial);
    return impl_->add_wide_row(writer, target, kind, from, to, s, ~0u, serial);
}

Handle Stage::start_field(ecs::Entity e, const FieldBinding& binding, Value to, const StageSpec& s, std::uint32_t serial) {
    if (impl_->world == nullptr) { fail_stage("stage field tween requires a world"); return {}; }
    if (world_frame_writes_refused(impl_->world)) {
        fail_stage("frame write on entity field refused while a recorder or replication session is active (decision D2)");
        return {};
    }
    const schema::Type* type = schema::find_type(binding.type);
    const std::string label = type != nullptr ? std::string(type->name) : std::to_string(binding.type);
    if (!impl_->world->alive(e)) { fail_stage("stage field " + label + ": the entity is not alive"); return {}; }
    if (type == nullptr || !type->is_component) { fail_stage("stage field " + label + ": not a registered component"); return {}; }
    if (!field_kind_tweenable(binding.kind)) { fail_stage("stage field " + label + ": field kind cannot be tweened"); return {}; }
    if (!impl_->world->has(e, binding.type)) { fail_stage("stage field " + label + ": the entity has no " + label); return {}; }
    const std::uint8_t comps = field_components(binding.kind);
    Value cur{};
    field_read(impl_->world->get_read(e, binding.type), binding.offset, binding.kind, comps, cur.v);
    const std::uint32_t mid = impl_->alloc_meta();
    impl_->metas[mid].field = binding;
    impl_->metas[mid].field.components = comps;
    impl_->metas[mid].value_kind = binding.kind;
    impl_->metas[mid].components = comps;
    if (binding.kind == schema::Kind::F32)
        return impl_->add_float_row(Writer::EntityField, e.id(), static_cast<float>(cur.v[0]), static_cast<float>(to.v[0]), s, mid, serial);
    return impl_->add_wide_row(Writer::EntityField, e.id(), binding.kind, cur, to, s, mid, serial);
}

Handle Stage::start_property_block(std::uint64_t target, PropertyKind kind, std::string_view property, Value from, Value to, bool has_from, const StageSpec& s, std::uint32_t serial) {
    if (!present_available()) {
        warn_stage("presentation property-block tween is unavailable in the server profile");
        return {};
    }
    if (property.empty()) { fail_stage("stage property-block tween requires a property name"); return {}; }
    if (!has_from) {
        float cur[4] = {};
        if (g_present_writers.read_property_block == nullptr || !g_present_writers.read_property_block(impl_->world, target, kind, property, cur)) {
            fail_stage("stage property-block tween could not read current value; pass an explicit from value or set the property first");
            return {};
        }
        for (int k = 0; k < 4; ++k) from.v[k] = static_cast<double>(cur[k]);
    }
    const std::uint32_t mid = impl_->alloc_meta();
    impl_->metas[mid].prop_name.assign(property.data(), property.size());
    impl_->metas[mid].prop_kind = kind;
    if (kind == PropertyKind::Float) {
        impl_->metas[mid].value_kind = schema::Kind::F32;
        impl_->metas[mid].components = 1;
        return impl_->add_float_row(Writer::PropertyBlock, target, static_cast<float>(from.v[0]), static_cast<float>(to.v[0]), s, mid, serial);
    }
    const schema::Kind sk = kind == PropertyKind::Color ? schema::Kind::Color : schema::Kind::Vec4;
    return impl_->add_wide_row(Writer::PropertyBlock, target, sk, from, to, s, mid, serial);
}

Handle Stage::start_material(std::uint64_t target, PropertyKind kind, std::string_view property, Value from, Value to, bool has_from, const StageSpec& s, std::uint32_t serial) {
    if (!present_available()) {
        warn_stage("presentation material tween is unavailable in the server profile");
        return {};
    }
    if (property.empty()) { fail_stage("stage material tween requires a property name"); return {}; }
    if (!has_from) {
        float cur[4] = {};
        if (g_present_writers.read_material == nullptr || !g_present_writers.read_material(target, kind, property, cur)) {
            fail_stage("stage material tween could not read current value; pass an explicit from value or set the property first");
            return {};
        }
        for (int k = 0; k < 4; ++k) from.v[k] = static_cast<double>(cur[k]);
    }
    const std::uint32_t mid = impl_->alloc_meta();
    impl_->metas[mid].prop_name.assign(property.data(), property.size());
    impl_->metas[mid].prop_kind = kind;
    if (kind == PropertyKind::Float) {
        impl_->metas[mid].value_kind = schema::Kind::F32;
        impl_->metas[mid].components = 1;
        return impl_->add_float_row(Writer::RuntimeMaterial, target, static_cast<float>(from.v[0]), static_cast<float>(to.v[0]), s, mid, serial);
    }
    const schema::Kind sk = kind == PropertyKind::Color ? schema::Kind::Color : schema::Kind::Vec4;
    return impl_->add_wide_row(Writer::RuntimeMaterial, target, sk, from, to, s, mid, serial);
}

Handle Stage::start_audio_bus(std::uint32_t bus_id, float from, float to, bool has_from, const StageSpec& s, std::uint32_t serial) {
    if (!present_available()) {
        warn_stage("presentation audio bus tween is unavailable in the server profile");
        return {};
    }
    if (!has_from) {
        if (g_present_writers.read_audio_bus == nullptr || !g_present_writers.read_audio_bus(bus_id, &from)) {
            fail_stage("stage audio bus tween could not read current bus volume; pass an explicit from value or define the bus first");
            return {};
        }
    }
    return impl_->add_float_row(Writer::AudioBus, bus_id, from, to, s, ~0u, serial);
}

Handle Stage::start_audio_parameter(std::string_view name, float from, float to, bool has_from, const StageSpec& s, std::uint32_t serial) {
    if (!present_available()) {
        warn_stage("presentation audio parameter tween is unavailable in the server profile");
        return {};
    }
    if (name.empty()) { fail_stage("stage audio parameter tween requires a name"); return {}; }
    if (!has_from) {
        if (g_present_writers.read_audio_param == nullptr || !g_present_writers.read_audio_param(name, &from)) {
            fail_stage("stage audio parameter tween could not read current value; pass an explicit from value or define the parameter first");
            return {};
        }
    }
    const std::uint32_t mid = impl_->alloc_meta();
    impl_->metas[mid].prop_name.assign(name.data(), name.size());
    const std::uint64_t target = core::fnv1a64(name);
    return impl_->add_float_row(Writer::AudioParameter, target, from, to, s, mid, serial);
}

bool Stage::control(Handle h, Control c, double argument) {
    const RowRef ref = impl_->find_handle_row(h);
    return impl_->control_row(ref, c, argument);
}

std::uint32_t Stage::control_all(Filter filter, Control c, double argument) {
    std::uint32_t touched = 0;
    if (filter.by == Filter::By::Entity) {
        impl_->to_free.clear();
        for (RowRef cur = impl_->by_target.find(TargetKey{filter.value, TargetKind::Entity}); cur.valid(); cur = impl_->target_next_of(cur))
            impl_->to_free.push_back(cur);
        for (const RowRef ref : impl_->to_free) if (impl_->control_row(ref, c, argument)) ++touched;
        return touched;
    }
    impl_->to_free.clear();
    for (std::uint32_t ch = 0; ch < impl_->fchunks.size(); ++ch) {
        const FloatChunk& fc = *impl_->fchunks[ch];
        if (fc.active_count == 0) continue;
        for (std::uint32_t w = 0; w < FloatChunk::kWords; ++w) {
            std::uint64_t bits = fc.active[w];
            while (bits != 0) {
                const auto b = static_cast<std::uint32_t>(std::countr_zero(bits));
                bits &= bits - 1;
                const std::uint32_t r = (w << 6) | b;
                const bool match = filter.by == Filter::By::All ||
                                   (filter.by == Filter::By::Tag && fc.tag[r] == filter.value) ||
                                   (filter.by == Filter::By::Group && fc.group[r] == filter.value);
                if (match) impl_->to_free.push_back(RowRef::make(false, ch, r));
            }
        }
    }
    for (std::uint32_t ch = 0; ch < impl_->wchunks.size(); ++ch) {
        const WideChunk& wc = *impl_->wchunks[ch];
        if (wc.active_count == 0) continue;
        for (std::uint32_t w = 0; w < WideChunk::kWords; ++w) {
            std::uint64_t bits = wc.active[w];
            while (bits != 0) {
                const auto b = static_cast<std::uint32_t>(std::countr_zero(bits));
                bits &= bits - 1;
                const std::uint32_t r = (w << 6) | b;
                const bool match = filter.by == Filter::By::All ||
                                   (filter.by == Filter::By::Tag && wc.tag[r] == filter.value) ||
                                   (filter.by == Filter::By::Group && wc.group[r] == filter.value);
                if (match) impl_->to_free.push_back(RowRef::make(true, ch, r));
            }
        }
    }
    for (const RowRef ref : impl_->to_free) if (impl_->control_row(ref, c, argument)) ++touched;
    return touched;
}

std::uint32_t Stage::kill_target(std::uint64_t target) {
    static constexpr TargetKind kAllKinds[] = {
        TargetKind::Entity, TargetKind::Material, TargetKind::AudioBus, TargetKind::AudioParameter, TargetKind::Other,
    };
    impl_->to_free.clear();
    for (const TargetKind k : kAllKinds) {
        for (RowRef cur = impl_->by_target.find(TargetKey{target, k}); cur.valid(); cur = impl_->target_next_of(cur))
            impl_->to_free.push_back(cur);
    }
    std::uint32_t touched = 0;
    for (const RowRef ref : impl_->to_free) if (impl_->control_row(ref, Control::Kill, 0)) ++touched;
    return touched;
}

std::uint32_t Stage::kill_target(Writer writer, std::uint64_t target) {
    impl_->to_free.clear();
    for (RowRef cur = impl_->by_target.find(TargetKey{target, target_kind_of(writer)}); cur.valid(); cur = impl_->target_next_of(cur))
        impl_->to_free.push_back(cur);
    std::uint32_t touched = 0;
    for (const RowRef ref : impl_->to_free) if (impl_->control_row(ref, Control::Kill, 0)) ++touched;
    return touched;
}

bool Stage::alive(Handle h) const noexcept {
    return impl_->find_handle_row(h).valid();
}

bool Stage::phase(Handle h, core::LoopTime& out) const noexcept {
    const RowRef ref = impl_->find_handle_row(h);
    if (!ref.valid()) return false;
    if (!ref.is_wide()) {
        const FloatChunk& c = *impl_->fchunks[ref.chunk()];
        out = core::LoopTime{c.phase_loops[ref.row()], c.phase_frac[ref.row()]};
    } else {
        const WideChunk& c = *impl_->wchunks[ref.chunk()];
        out = core::LoopTime{c.phase_loops[ref.row()], c.phase_frac[ref.row()]};
    }
    return true;
}

bool Stage::set_group_rate(std::uint16_t group, double rate) {
    if (!std::isfinite(rate)) { fail_stage("stage group rate is not finite"); return false; }
    const std::int64_t r = to_scale(rate);
    auto it = std::find_if(impl_->groups.begin(), impl_->groups.end(), [&](const TweenGroupTimeScale& g) { return g.group >= group; });
    const std::size_t at = static_cast<std::size_t>(it - impl_->groups.begin());
    if (at < impl_->groups.size() && impl_->groups[at].group == group) {
        if (r == kTimeScaleOne) impl_->groups.erase(impl_->groups.begin() + static_cast<std::ptrdiff_t>(at));
        else impl_->groups[at].time_scale = r;
    } else if (r != kTimeScaleOne) {
        impl_->groups.insert(impl_->groups.begin() + static_cast<std::ptrdiff_t>(at), TweenGroupTimeScale{r, group});
    }
    for (const auto& fc : impl_->fchunks) {
        if (fc->active_count == 0) continue;
        for (std::uint32_t w = 0; w < FloatChunk::kWords; ++w) {
            std::uint64_t bits = fc->active[w];
            while (bits != 0) {
                const auto b = static_cast<std::uint32_t>(std::countr_zero(bits));
                bits &= bits - 1;
                const std::uint32_t i = (w << 6) | b;
                if (fc->group[i] != group) continue;
                fc->rate[i] = combine_scales(fc->own_rate[i], r);
                fc->scaled_inv_dur_ns[i] = stage_inv_dur_ns(fc->rate[i], static_cast<double>(fc->duration[i]));
                fc->step_per_ns_2p64[i] = fc->scaled_inv_dur_ns[i] * kTwoPow64;
            }
        }
    }
    for (const auto& wc : impl_->wchunks) {
        if (wc->active_count == 0) continue;
        for (std::uint32_t w = 0; w < WideChunk::kWords; ++w) {
            std::uint64_t bits = wc->active[w];
            while (bits != 0) {
                const auto b = static_cast<std::uint32_t>(std::countr_zero(bits));
                bits &= bits - 1;
                const std::uint32_t i = (w << 6) | b;
                if (wc->group[i] != group) continue;
                wc->rate[i] = combine_scales(wc->own_rate[i], r);
                wc->scaled_inv_dur_ns[i] = stage_inv_dur_ns(wc->rate[i], static_cast<double>(wc->duration[i]));
            }
        }
    }
    return true;
}

double Stage::group_rate(std::uint16_t group) const noexcept { return from_scale(impl_->group_rate_raw(group)); }

std::uint32_t Stage::step(Point point, std::int64_t scaled_ns, std::int64_t unscaled_ns, bool parallel) {
    const bool want_late = point == Point::Late;
    if (impl_->prev_step_events != 0) {
        const std::size_t n = std::min(impl_->prev_step_events, impl_->events.size());
        impl_->events.erase(impl_->events.begin(), impl_->events.begin() + static_cast<std::ptrdiff_t>(n));
        impl_->prev_step_events = 0;
    }
    if (impl_->prev_step_managed != 0) {
        const std::size_t n = std::min(impl_->prev_step_managed, impl_->managed_values.size());
        impl_->managed_values.erase(impl_->managed_values.begin(), impl_->managed_values.begin() + static_cast<std::ptrdiff_t>(n));
        impl_->prev_step_managed = 0;
    }
    if ((want_late ? impl_->late_total : impl_->frame_total) == 0) {
        impl_->prev_step_events = impl_->events.size();
        impl_->prev_step_managed = impl_->managed_values.size();
        return 0;
    }

    std::uint32_t total_stepped = 0;
    const std::uint64_t writes_before = impl_->frame_writes;
    const bool writes_refused = world_frame_writes_refused(impl_->world);

    // 1. Float chunks (SoA, parallel_for across chunks for large counts like Load A)
    const std::size_t nfc = impl_->fchunks.size();
    if (impl_->active_float != 0) {
        const bool use_pool = parallel && impl_->active_float >= kParallelThreshold && nfc > 1 && jobs::started() && jobs::worker_count() > 1;
        if (use_pool) {
            std::atomic<std::uint32_t> par_stepped{0};
            jobs::Counter done;
            jobs::ParallelForDesc desc;
            desc.name = "tween.stage";
            desc.subsystem = "tween";
            desc.count = nfc;
            desc.batch = 0;
            desc.signal = &done;
            desc.fn = [&](std::size_t begin, std::size_t end) {
                std::uint32_t local = 0;
                for (std::size_t i = begin; i < end; ++i)
                    local += impl_->step_float_chunk(static_cast<std::uint32_t>(i), want_late, scaled_ns, unscaled_ns);
                par_stepped.fetch_add(local, std::memory_order_relaxed);
            };
            jobs::parallel_for(std::move(desc));
            jobs::wait(done);
            total_stepped += par_stepped.load(std::memory_order_relaxed);
        } else {
            for (std::size_t i = 0; i < nfc; ++i)
                total_stepped += impl_->step_float_chunk(static_cast<std::uint32_t>(i), want_late, scaled_ns, unscaled_ns);
        }

        // Main-thread writer apply + event merge + ended row release in deterministic chunk/row order
        for (std::size_t ch = 0; ch < nfc; ++ch) {
            FloatChunk& c = *impl_->fchunks[ch];
            if (!c.local_writes.empty()) {
                for (const PendingWrite& pw : c.local_writes) {
                    if (!impl_->apply_write(pw.writer, pw.target, pw.serial, pw.meta, pw.v, writes_refused) && !pw.completed) {
                        impl_->events.push_back(StageEvent{pw.target, pw.serial, 0, TweenEventKind::Killed});
                        impl_->release_row(pw.ref);
                    }
                }
            }
            if (!c.local_events.empty())
                impl_->events.insert(impl_->events.end(), c.local_events.begin(), c.local_events.end());
            if (!c.local_ended.empty()) {
                for (const std::uint32_t r : c.local_ended)
                    impl_->release_row(RowRef::make(false, static_cast<std::uint32_t>(ch), r));
            }
        }
    }

    // 2. Wide chunks (multi-component values: Color, Vec2/3/4, Quat, double, ints, bool)
    if (impl_->active_wide != 0) {
        impl_->pending_writes.clear();
        impl_->to_free.clear();
        for (std::size_t ch = 0; ch < impl_->wchunks.size(); ++ch) {
            WideChunk& c = *impl_->wchunks[ch];
            if (c.active_count == 0 || (want_late ? c.late_count == 0 : c.frame_count == 0)) continue;
            for (std::uint32_t w = 0; w < WideChunk::kWords; ++w) {
                std::uint64_t bits = c.active[w] & ~c.paused[w];
                while (bits != 0) {
                    const auto b = static_cast<std::uint32_t>(std::countr_zero(bits));
                    bits &= bits - 1;
                    const std::uint32_t r = (w << 6) | b;
                    const std::uint8_t fl = c.flags[r];
                    if (((fl & kStageLate) != 0) != want_late) continue;
                    const std::int64_t dt = (fl & kStageUnscaled) != 0 ? unscaled_ns : scaled_ns;
                    if (dt <= 0) continue;
                    ++total_stepped;
                    const std::uint32_t mid = c.meta[r];
                    const schema::Kind kind = mid != ~0u ? impl_->metas[mid].value_kind : schema::Kind::F32;
                    const std::uint8_t comps = mid != ~0u ? impl_->metas[mid].components : 1;
                    const StepOutcome ad = advance_stage_clock(c.phase_loops[r], c.phase_frac[r], c.loops[r], c.rate[r], fl, dt, c.scaled_inv_dur_ns[r]);
                    if (ad.started) impl_->events.push_back(StageEvent{c.target[r], c.serial[r], 0, TweenEventKind::Started});
                    if (ad.loop_done) impl_->events.push_back(StageEvent{c.target[r], c.serial[r], ad.loop, TweenEventKind::LoopDone});
                    if (ad.completed) {
                        eval_wide_end(c.from[r], c.to[r], comps, c.loops[r], c.loop_mode[r], fl, c.value[r]);
                        const RowRef ref = RowRef::make(true, static_cast<std::uint32_t>(ch), r);
                        if (c.writer[r] != static_cast<std::uint8_t>(Writer::None))
                            impl_->pending_writes.push_back(PendingWrite{ref, c.target[r], c.serial[r], mid, static_cast<Writer>(c.writer[r]),
                                                                         {c.value[r][0], c.value[r][1], c.value[r][2], c.value[r][3]}, true, false});
                        impl_->events.push_back(StageEvent{c.target[r], c.serial[r], 0, TweenEventKind::Completed});
                        impl_->to_free.push_back(ref);
                        continue;
                    }
                    if (ad.write) {
                        eval_wide_at(impl_->tables, c.from[r], c.to[r], comps, kind, c.ease[r], c.loop_mode[r], fl, c.phase_loops[r], c.phase_frac[r], c.value[r]);
                        if (c.writer[r] != static_cast<std::uint8_t>(Writer::None))
                            impl_->pending_writes.push_back(PendingWrite{RowRef::make(true, static_cast<std::uint32_t>(ch), r), c.target[r], c.serial[r], mid,
                                                                         static_cast<Writer>(c.writer[r]),
                                                                         {c.value[r][0], c.value[r][1], c.value[r][2], c.value[r][3]}, false, ad.rewound});
                    }
                    if (ad.rewound) {
                        c.paused[w] |= (std::uint64_t{1} << b);
                        impl_->events.push_back(StageEvent{c.target[r], c.serial[r], 0, TweenEventKind::Rewound});
                    }
                }
            }
        }
        for (const PendingWrite& pw : impl_->pending_writes) {
            if (!impl_->apply_write(pw.writer, pw.target, pw.serial, pw.meta, pw.v, writes_refused) && !pw.completed) {
                impl_->events.push_back(StageEvent{pw.target, pw.serial, 0, TweenEventKind::Killed});
                impl_->release_row(pw.ref);
            }
        }
        for (const RowRef ref : impl_->to_free) impl_->release_row(ref);
    }

    if (impl_->frame_writes > writes_before)
        core::counter("tween-frame-writes", "tween", static_cast<std::int64_t>(impl_->frame_writes - writes_before));

    impl_->prev_step_events = impl_->events.size();
    impl_->prev_step_managed = impl_->managed_values.size();
    return total_stepped;
}

std::uint32_t Stage::active_count() const noexcept { return impl_->active_float + impl_->active_wide; }
bool Stage::has_work(Point point) const noexcept { return (point == Point::Late ? impl_->late_total : impl_->frame_total) != 0; }
Value read_field(const void* component, const FieldBinding& binding) noexcept {
    Value value{};
    detail::field_read(component, binding.offset, binding.kind, binding.components, value.v);
    return value;
}

void write_field(void* component, const FieldBinding& binding, Value value) noexcept {
    write_entity_field_value(component, binding, value.v);
}

void Stage::count_frame_write() noexcept { ++impl_->frame_writes; }

std::uint64_t Stage::frame_writes() const noexcept { return impl_->frame_writes; }
std::span<const StageEvent> Stage::events() const noexcept { return impl_->events; }
std::span<const ManagedValue> Stage::managed_values() const noexcept { return impl_->managed_values; }

void Stage::take_events(std::vector<StageEvent>& out) {
    out.clear();
    out.swap(impl_->events);
    impl_->prev_step_events = 0;
}

void Stage::take_managed_values(std::vector<ManagedValue>& out) {
    out.clear();
    out.swap(impl_->managed_values);
    impl_->prev_step_managed = 0;
}

void Stage::push_event(const StageEvent& ev) {
    impl_->events.push_back(ev);
}
std::uint64_t Stage::last_frame_cycle() const noexcept { return impl_->last_frame_cycle; }
void Stage::set_last_frame_cycle(std::uint64_t cycle) noexcept { impl_->last_frame_cycle = cycle; }
bool Stage::frame_writes_refused() const noexcept { return world_frame_writes_refused(impl_->world); }

}  // namespace jage::tween
