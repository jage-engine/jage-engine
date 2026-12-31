#include "gait_run.hpp"

#include <algorithm>
#include <cmath>

#include "jage/core/detmath.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::animation::detail {
namespace {
constexpr float kMoving = 0.05f;        // metres a second
constexpr float kFade = 0.25f;          // seconds from one take's steps to another's
constexpr float kSettle = 0.3f;         // seconds the body takes to where the steps want it, and a foot of a figure that stopped to its place
constexpr float kQuick = 3.0f;          // lengths of its leg a second a foot in the air goes to its new place at most
constexpr float kGone = 2e-4f;          // metres nobody sees

// The cycle a clip of the figure is in; false for one that has no steps.
bool cycle_of(const FigureGait& g, const BaseClip& c, StepCycle& cycle, const ClipSteps*& steps) {
    const auto found = g.steps.find(c.clip);
    if (found == g.steps.end() || found->second.steps == nullptr) return false;
    steps = found->second.steps.get();
    return step_cycle(*steps, c.time, cycle);
}
bool runs(const BaseClip& c) { return !c.driven && std::abs(c.rate) > 1e-3f; }
Vec3 level(Vec3 v) { return {v.x, 0, v.z}; }
}  // namespace

bool legs_at_work(const FigureGait& g, std::span<const WorkingPart> parts, std::array<LegGait, kMostLegs>& legs, float share) {
    static const MovePartKind* const kind = find_move_part("gait");
    legs = {};
    if (g.legs.empty() || share <= 0) return false;
    for (const WorkingPart& p : parts) {
        if (p.part->kind != kind || p.weight <= 0) continue;
        const auto& part = *static_cast<const GaitPart*>(p.part->fields.get());
        for (const auto& [name, leg] : g.names)
            if ((part.leg.hash == 0 || part.leg == name) && g.legs[static_cast<std::size_t>(leg)].foot >= 0) add_gait(legs[static_cast<std::size_t>(leg)], part, p.strength, p.weight * share);
    }
    return std::ranges::any_of(legs, [](const LegGait& l) { return !l.even(); });
}

void step_clock(MoveModifiers& m, FigureGait& g, std::span<const WorkingPart> parts, std::span<const BaseClip> base, const GaitTick& t) {
    if (FigureGait::Passed& last = g.passed[(m.clock - 1) % g.passed.size()]; last.clock == m.clock - 1) {  // its velocity is known now
        last.beside = m.beside - m.beside_before;
        last.way = mul(add(mul(level(t.velocity), last.known), last.clips), last.beside);
        last.whole = true;
    }
    FigureGait::Passed& now = g.passed[m.clock % g.passed.size()];
    now = {.clock = m.clock};
    StepCycle cycle, c;
    const BaseClip* most = nullptr;
    const ClipSteps* steps = nullptr;
    const ClipSteps* own = nullptr;
    for (const BaseClip& b : base) {
        if (!(b.weight > 0) || !cycle_of(g, b, c, own)) continue;
        if (runs(b) && t.moved == Moved::Known) now.known += b.weight;
        else if (runs(b) && t.moved == Moved::AsClip) now.clips = add(now.clips, mul(level(qrotate(t.facing, own->travel)), t.leg * b.rate * b.weight));
        if (most == nullptr || b.weight > most->weight) { most = &b; cycle = c; steps = own; }
    }
    m.beside_before = m.beside;
    if (t.dt > 0 && t.moved != Moved::Acts && most != nullptr && runs(*most)) m.beside += (m.step_rate - 1) * t.dt;  // a clip that stood went no further
    m.step_rate = 1;
    m.lead = 0;
    std::array<LegGait, kMostLegs> legs;
    if (!(t.dt > 0) || t.moved == Moved::Acts || most == nullptr || !runs(*most) || !legs_at_work(g, parts, legs, t.share)) return;  // a clip that is not driven by the clock keeps its time
    const float seconds = cycle.seconds / std::abs(most->rate);
    const float stride = t.moved == Moved::Known && t.leg > 0 ? t.speed * seconds / t.leg : length(steps->travel) * cycle.seconds;
    const GaitClock clock = gait_clock(std::span(legs).first(std::min(g.legs.size(), kMostLegs)), cycle, stride);
    const double way = most->rate < 0 ? -1 : 1, even = even_at(clock, cycle.at), step = way * static_cast<double>(t.dt) / static_cast<double>(seconds);
    m.step_rate = static_cast<float>((place_at(clock, even + step) - cycle.at) / step);
    m.lead = static_cast<float>(way * (cycle.at - even) * static_cast<double>(seconds));
}

void gait_frame(FigureGait& g, const MoveModifiers& m, std::span<const WorkingPart> parts, std::span<const BaseClip> base, const GaitFrame& f) {
    std::array<LegGait, kMostLegs> legs;
    FigureGait::Drawn& d = g.drawn;
    constexpr float kLetGo = 0.15f;  // seconds the legs of another clip take over in, however it came
    const float wide = f.seconds / kLetGo, share = f.fresh || !g.live ? f.share : std::clamp(f.share, d.share - wide, d.share + wide);
    const bool uneven = legs_at_work(g, parts, legs, share), acts = f.moved == Moved::Acts, begins = !g.live;
    if (!uneven && (f.fresh || !g.settles())) {
        g.live = false;
        d = {};
        return;
    }
    if (begins) d = {};
    d.share = share;
    if (acts) legs = {};
    const GaitRig rig = g.rig(-1, {}, {});
    const std::span<const LegGait> own = std::span(legs).first(std::min(g.legs.size(), kMostLegs));
    const float scale = std::max(1e-4f, std::abs(f.to_world.s.y)), speed = length(level(f.velocity));
    float reach = 0;
    for (const GaitLeg& l : g.legs) reach = std::max(reach, l.length);
    GaitDrawn want;
    float walks = 0;
    Vec3 went{};
    StepCycle cycle, steps;
    const ClipSteps* found = nullptr;
    const BaseClip* most = nullptr;
    d.travel = {};
    if (!acts) for (const BaseClip& b : base) {
        if (!(b.weight > 0) || !cycle_of(g, b, cycle, found)) continue;
        const bool known = f.moved == Moved::Known && runs(b);
        want.add(gait_of(rig, own, &cycle, known ? speed / scale * cycle.seconds / std::abs(b.rate) : length(found->travel) * reach * cycle.seconds), b.weight);
        walks += b.weight;
        if (runs(b)) d.travel = add(d.travel, mul(level(found->travel), reach * b.rate * b.weight));
        if (known) went = add(went, mul(level(f.velocity), b.weight));
        else if (runs(b) && f.moved == Moved::AsClip) went = add(went, mul(level(qrotate(f.to_world.r, found->travel)), reach * scale * b.rate * b.weight));
        if (most == nullptr || b.weight > most->weight) { most = &b; steps = cycle; }
    }
    const GaitDrawn still = gait_of(rig, own, nullptr, 0);
    for (std::size_t l = 0; l < want.legs.size(); ++l) want.legs[l].turned = still.legs[l].turned;
    const Clip* const source = most != nullptr ? most->clip : nullptr;
    const bool changed = f.jump != d.jump || source != d.source || acts != d.acts, frozen = most != nullptr && !most->driven && !runs(*most);
    if (f.fresh || begins) d.fade = 0;
    else if (changed) {
        d.off = d.shown;
        d.off.add(want, -1);
        d.fade = 1;
    } else d.fade = std::max(0.0f, d.fade - f.seconds / kFade);
    d.jump = f.jump, d.source = source, d.acts = acts;
    g.live = true;
    d.shown = want;
    if (d.fade > 0) d.shown.add(d.off, d.fade * d.fade * (3 - 2 * d.fade));

    // the steps went another way than the character: so far the body and every foot go with them, and a foot on the ground stands
    const float beside = m.beside_before + (m.beside - m.beside_before) * f.alpha, moving = length(went);
    Vec3 slip{};
    if (!f.fresh && !begins && m.clock == d.clock) slip = mul(went, beside - d.beside);
    else if (!f.fresh && !begins) {
        float rest = m.beside_before - d.beside;  // of the tick the last frame fell into
        for (std::uint32_t c = d.clock + 1; m.clock - d.clock <= g.passed.size() && c != m.clock; ++c) {
            const FigureGait::Passed& p = g.passed[c % g.passed.size()];
            if (p.clock == c && p.whole) { slip = add(slip, p.way); rest -= p.beside; }
        }
        slip = add(slip, add(mul(d.went, rest), mul(went, beside - m.beside_before)));
    }
    d.beside = beside, d.clock = m.clock, d.went = went;
    if (moving > kMoving) d.way = mul(went, 1 / moving);
    else if (const float way = length(level(f.velocity)); f.moved == Moved::Known && way > kMoving) d.way = mul(level(f.velocity), 1 / way);
    else if (found != nullptr && f.moved != Moved::Known && length(found->travel) > 0) d.way = normalize(level(qrotate(f.to_world.r, found->travel)));
    const Vec3 wanted = mul(went, m.lead);
    const float settle = 1 - core::detmath::expf(-std::max(0.0f, f.seconds) / kSettle);
    d.lead = f.fresh ? wanted : add(d.lead, slip);
    if (!frozen && !f.fresh) d.lead = add(d.lead, mul(sub(wanted, d.lead), settle));
    for (std::size_t l = 0; l < d.set.size(); ++l) {
        const bool known = walks > 0 && l < steps.count && steps.feet[l].stays > 0;
        float through = known ? aloft(steps.feet[l], steps.at) : 0;
        if (through > 0 && most->rate < 0) through = 1 - through;
        const Vec3 to = add(d.lead, mul(d.way, known ? want.legs[l].ahead / walks * scale : 0.0f));
        Vec3& set = d.set[l];
        float& flown = d.aloft[l];
        if (f.fresh) { set = to; flown = through; continue; }
        set = add(set, slip);
        if (begins || changed) flown = through;
        if (!known) set = add(set, mul(sub(to, set), settle));  // it stopped
        const auto go = [&](float part) {
            const Vec3 off = mul(sub(to, set), part);
            const float far = length(off), most_far = kQuick * reach * scale * f.seconds;
            set = add(set, far > most_far ? mul(off, most_far / far) : off);
        };
        if (through < flown) { go(1); flown = 0; }  // it came down since: there it stands
        if (through > flown) go((through - flown) / (1 - flown));
        flown = through;
    }
    if (!uneven || acts) {
        const auto gone = [](Vec3& v) { if (dot(v, v) < kGone * kGone) v = {}; };
        gone(d.lead);
        for (Vec3& set : d.set) gone(set);
    }
    const Quat back = qconj(f.to_world.r);
    const auto into_model = [&](Vec3 v) { return level(mul(qrotate(back, v), std::clamp(share, 0.0f, 1.0f) / scale)); };  // of a leg other clips move in part, that part of its place
    d.ahead = into_model(d.lead);
    for (std::size_t l = 0; l < d.set.size(); ++l) d.beside_clip[l] = into_model(d.set[l]);
}

}  // namespace jage::animation::detail

JAGE_FP_STRICT_END
