#include "jage/animation/reaction.hpp"

#include <algorithm>
#include <cmath>

#include "jage/core/detmath.hpp"
#include "jage/core/fp_strict.hpp"
#include "movement_run.hpp"

JAGE_FP_STRICT_BEGIN

using jage::animation::AfterPart, jage::animation::FallPart, jage::animation::FlinchPart, jage::animation::StaggerPart;

JAGE_STRUCT_IMPL(FlinchPart, 1) {
    JAGE_FIELD(seconds).range(0.05, 5).doc("how long it takes, there and back");
    JAGE_FIELD(trunk).doc("degrees the trunk bends the way the force goes");
    JAGE_FIELD(head).doc("degrees neck and head bend that way, beside the trunk");
    JAGE_FIELD(sink).doc("how far the hips go down, of the leg's length: what a landing does");
}
JAGE_STRUCT_IMPL(StaggerPart, 1) {
    JAGE_FIELD(way).doc("metres the figure is moved, fast first; a wall stops it, past an edge it falls");
    JAGE_FIELD(seconds).doc("how long it is under way, and the player does not steer it");
    JAGE_FIELD(back).doc("seconds after that in which control comes back");
    JAGE_FIELD(dodge_from).range(0, 1).doc("from when a dodge may break it off, of its seconds: 1 is not before its end");
    JAGE_FIELD(lean).doc("degrees the trunk leans the way it goes");
}
JAGE_STRUCT_IMPL(FallPart, 1) {
    JAGE_FIELD(after).range(0, 5).doc("seconds from the start to the fall: it takes a step first");
    JAGE_FIELD(brace).range(0, 1).doc("how strongly it protects itself as it goes down");
    JAGE_FIELD(down).range(0, 600).doc("seconds it lies before it gets up");
}
JAGE_STRUCT_IMPL(AfterPart, 1) {
    JAGE_FIELD(modifier).doc("the modifier that stays behind when this one has run its time");
    JAGE_FIELD(strength).doc("the strength it is put on with");
}

namespace jage::animation {
namespace {
constexpr float kDegree = 3.14159265f / 180.0f;
constexpr std::uint32_t kSteered = 0xFu;  // sprint, jump, climb and crouch
constexpr std::uint32_t kDodge = 1u << static_cast<std::uint32_t>(MoveAbility::Dodge);

float smooth(float s) noexcept { return s * s * (3 - 2 * s); }
float positive(const StrengthValue& v, float strength) noexcept { return std::max(0.0f, v.at(strength)); }
// Both angles of a bend towards `way`: forward, and to the figure's right.
Vec3 towards(Vec3 way, Vec3 front, float radians) noexcept { return {dot(way, front) * radians, -dot(way, cross(Vec3{0, 1, 0}, front)) * radians, 0}; }
bool reached(float seconds, float moment, float dt) noexcept { return seconds + dt * 0.5f >= moment; }

void stagger_tick(const PartTick& at, MoveEffect& out) {
    if (at.leaving || at.lies) return;
    const StaggerNow now = stagger_at(*static_cast<const StaggerPart*>(at.fields), at.strength, static_cast<float>(at.age) * at.dt, at.dt);
    const Vec3 way = way_of(at.direction);
    out.pace.push = add(out.pace.push, mul(way, now.speed * at.weight));
    out.pace.way = add(out.pace.way, mul(way, now.left * at.weight));
    out.pace.control *= 1 - (1 - now.control) * at.weight;
    if (at.weight < 0.5f) return;
    if (now.control < 1) out.pace.not_possible |= kSteered;
    if (!now.dodge) out.pace.not_possible |= kDodge;
}
float stagger_seconds(const void* fields, float strength) {
    const auto& p = *static_cast<const StaggerPart*>(fields);
    return positive(p.seconds, strength) + positive(p.back, strength);
}
void fall_tick(const PartTick& at, MoveEffect& out) {
    if (at.leaving || at.weight < 0.5f) return;
    const auto& p = *static_cast<const FallPart*>(at.fields);
    const float seconds = static_cast<float>(at.age) * at.dt;
    if (!reached(seconds, p.after, at.dt)) return;
    if (!at.falls) {
        if (!out.fall.drops && !out.fall.no_body) out.fall.no_body = true, out.fall.serial = at.serial;
        return;
    }
    // one that lies already was thrown down by somebody else, who raises it
    const bool drops = !at.lies && (at.age <= 1 || !reached(seconds - at.dt, p.after, at.dt)), rises = reached(seconds, p.after + p.down, at.dt);
    if (!drops && !(at.fell && at.lies)) return;
    if (drops) out.fall.drops = true, out.fall.serial = at.serial;
    out.fall.lies = true;
    out.fall.rises = out.fall.rises || rises;
    out.fall.brace = std::max(out.fall.brace, std::clamp(p.brace, 0.0f, 1.0f));
    out.pace.control = 0;
    out.pace.not_possible |= kSteered | kDodge;
}
float fall_seconds(const void* fields, float) {
    const auto& p = *static_cast<const FallPart*>(fields);
    return p.after + p.down;
}
void after_over(const PartTurn& at, MoveEffect& out) {
    const auto& p = *static_cast<const AfterPart*>(at.fields);
    if (p.modifier.id != 0) out.puts.push_back({p.modifier.id, std::clamp(p.strength.at(at.strength), 0.0f, 1.0f), at.direction, at.seed});
}

JAGE_MOVE_PART({.name = "flinch", .title = "Flinch", .fields = "FlinchPart", .doc = "Trunk and head bend the way of the force and come back, the legs go on", .on_state = false, .place = PosePlace::Posture, .seconds = [](const void* f, float) { return static_cast<const FlinchPart*>(f)->seconds; }});
JAGE_MOVE_PART({.name = "stagger", .title = "Stagger", .fields = "StaggerPart", .doc = "The figure is moved the way of the force, catches itself with steps and does not follow its player meanwhile", .tick = &stagger_tick, .on_state = false, .place = PosePlace::Posture, .seconds = &stagger_seconds});
JAGE_MOVE_PART({.name = "fall", .title = "Fall", .fields = "FallPart", .doc = "The figure goes limp, lies and gets up; it needs a physical assembly", .tick = &fall_tick, .on_state = false, .seconds = &fall_seconds});
JAGE_MOVE_PART({.name = "after", .title = "After", .fields = "AfterPart", .doc = "Another modifier stays behind when this one has run its time", .on_state = false, .over = &after_over});
}  // namespace

namespace detail {
void hold_down(MovePace& pace) noexcept {
    pace.push = pace.way = {};
    pace.control = 0;
    pace.not_possible |= kSteered | kDodge;
}
}  // namespace detail

Vec3 way_of(float degrees) noexcept { return {core::detmath::sinf(degrees * kDegree), 0, core::detmath::cosf(degrees * kDegree)}; }

StaggerNow stagger_at(const StaggerPart& p, float strength, float seconds, float dt) noexcept {
    const float whole = positive(p.seconds, strength), way = p.way.at(strength), back = positive(p.back, strength);
    // at twice the mean speed first and evenly slower to a stand
    const auto left = [&](float at) { const float u = whole > 0 ? std::clamp(at / whole, 0.0f, 1.0f) : 1.0f; return way * (1 - u) * (1 - u); };
    StaggerNow now;
    now.left = left(seconds);
    now.speed = dt > 0 ? ((seconds - dt < dt * 0.5f ? way : left(seconds - dt)) - now.left) / dt : 0.0f;
    if (!reached(seconds, whole + back, dt)) now.control = reached(seconds, whole, dt) && back > 0 ? smooth(std::clamp((seconds - whole) / back, 0.0f, 1.0f)) : 0.0f;
    now.dodge = reached(seconds, whole * std::clamp(p.dodge_from, 0.0f, 1.0f), dt);
    return now;
}

void add_flinch(PostureDrawn& out, const FlinchPart& p, float s, float w, float seconds, Vec3 way, Vec3 front) noexcept {
    constexpr float kThere = 0.25f;  // of its time
    const float u = p.seconds > 0 ? std::clamp(seconds / p.seconds, 0.0f, 1.0f) : 1.0f, bend = w * (u < kThere ? smooth(u / kThere) : 1 - smooth((u - kThere) / (1 - kThere)));
    out.trunk = add(out.trunk, towards(way, front, p.trunk.at(s) * bend * kDegree));
    out.head = add(out.head, towards(way, front, p.head.at(s) * bend * kDegree));
    out.lower += p.sink.at(s) * bend;
}
void add_stagger(PostureDrawn& out, const StaggerPart& p, float s, float w, float seconds, Vec3 way, Vec3 front) noexcept {
    constexpr float kLeans = 0.12f;  // seconds until it leans
    const float whole = positive(p.seconds, s), u = whole > 0 ? std::clamp(seconds / whole, 0.0f, 1.0f) : 1.0f;
    out.trunk = add(out.trunk, towards(way, front, p.lean.at(s) * w * (1 - smooth(u)) * smooth(std::clamp(seconds / kLeans, 0.0f, 1.0f)) * kDegree));
}

}  // namespace jage::animation

JAGE_FP_STRICT_END
