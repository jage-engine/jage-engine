#include "jage/animation/gait.hpp"

#include <algorithm>
#include <cmath>
#include <string>

#include "jage/core/detmath.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

using jage::animation::GaitPart;

JAGE_STRUCT_IMPL(GaitPart, 1) {
    JAGE_FIELD(leg).doc("left, right or the name of a foot's bone; none: every leg");
    JAGE_FIELD(ground_time).doc("how long the foot stays on the ground, of its usual time: 0.6 is a short, careful step");
    JAGE_FIELD(step).doc("how far the leg steps past the other foot, of its usual step: 0 sets it down beside it");
    JAGE_FIELD(lift).doc("how high the foot comes off the ground, of its usual height: 0 drags it");
    JAGE_FIELD(stiff).doc("0 to 1: how straight the knee stays while the leg swings, which takes the leg round outside");
    JAGE_FIELD(turned_out).doc("degrees the foot is turned out");
    JAGE_FIELD(sink).doc("how far the body goes down onto this leg, of the leg's length: 0.04 is a clear limp");
    JAGE_FIELD(hips_drop).doc("degrees the hips tip down to the other side while this leg carries the weight");
    JAGE_FIELD(trunk_over).doc("degrees the trunk leans over this leg while it carries the weight, below zero away from it");
}

namespace jage::animation {
namespace {
constexpr double kTurn = 6.283185307179586;
constexpr float kDegree = 3.14159265f / 180.0f;
constexpr double kMostSwing = 0.8;      // the clock never comes nearer to a stop than a fifth of its pace
constexpr float kMostShift = 0.45f;     // of a leg's length a foot sets down nearer or farther
constexpr float kMostDrop = 0.15f;      // of a leg's length the hips go down so the feet reach their places
constexpr float kRound = 0.14f;         // of a leg's length a stiff one goes round outside
constexpr double kMostLead = 0.15;      // of a leg's length the body goes ahead of the character

double part_of(double v) noexcept { return v - std::floor(v); }
float smooth(float s) noexcept { return s * s * (3 - 2 * s); }
float mix(float a, float b, float s) noexcept { return a + (b - a) * s; }
void stronger(float& kept, float value, float usual) noexcept { if (std::abs(value - usual) > std::abs(kept - usual)) kept = value; }
std::string marker_name(std::string_view what, std::size_t foot, std::string_view bone) {
    return std::string(what) + "." + (foot == 0 ? std::string("L") : foot == 1 ? std::string("R") : std::string(bone));
}

// The stands of a foot by the way it moves: back under the hips while it carries, forward while it swings.
void stands_of(std::span<const Vec3> foot, bool loop, float seconds, float leg, std::vector<FootStand>& out) {
    const std::size_t n = foot.size();
    float low = foot[0].y, high = foot[0].y;
    for (const Vec3& f : foot) { low = std::min(low, f.y); high = std::max(high, f.y); }
    Vec3 back{};
    for (std::size_t i = 0; i + (loop ? 0 : 1) < n; ++i) {
        const Vec3 way = sub(foot[(i + 1) % n], foot[i]);
        const float near = high > low ? (high - foot[i].y) / (high - low) : 1.0f;
        back = add(back, mul(Vec3{way.x, 0, way.z}, near * near));
    }
    const float strength = length(back);
    if (!(strength > 1e-6f)) return;
    std::vector<float> ahead(n);
    float front = -1e30f, rear = 1e30f;
    std::size_t first = 0;
    for (std::size_t i = 0; i < n; ++i) {
        ahead[i] = -(foot[i].x * back.x + foot[i].z * back.z) / strength;
        if (ahead[i] > front) { front = ahead[i]; first = i; }
        rear = std::min(rear, ahead[i]);
    }
    if (front - rear < 0.1f * leg) return;
    const float band = 0.4f * (front - rear), touch = low + 0.2f * (high - low);
    const std::size_t begin = loop ? first : 0;
    bool goes_back = loop;
    std::size_t top = begin, bottom = begin;
    float extreme = ahead[begin];
    const auto keep = [&](std::size_t from, std::size_t to) {
        while (from < to && foot[from % n].y > touch) ++from;
        if (to <= from) return;
        float a = static_cast<float>(from) * seconds, b = static_cast<float>(to) * seconds;
        const float whole = static_cast<float>(n) * seconds;
        if (loop && a >= whole) { a -= whole; b -= whole; }
        out.push_back({a, b});
    };
    for (std::size_t k = 1; k < (loop ? n + 1 : n); ++k) {
        const std::size_t i = begin + k;
        const float v = ahead[i % n];
        if (goes_back) {
            if (v < extreme) { extreme = v; bottom = i; }
            else if (v > extreme + band || (loop && k == n)) { keep(top, bottom); goes_back = false; extreme = v; top = i; }
        } else if (v > extreme) { extreme = v; top = i; }
        else if (v < extreme - band) { goes_back = true; extreme = v; bottom = i; }
    }
    if (!loop && goes_back) {
        const bool stays = std::ranges::all_of(foot.subspan(bottom), [&](const Vec3& f) { return f.y <= touch; });  // to the end
        keep(top, stays ? n - 1 : bottom);
    }
    std::ranges::sort(out, {}, &FootStand::from);
}
}  // namespace

namespace {
JAGE_MOVE_PART({.name = "gait", .title = "Gait", .fields = "GaitPart", .doc = "One leg steps shorter, carries the weight for less time, drags or stays stiff; the feet on the ground stay where they stand", .place = PosePlace::Gait});
}  // namespace

void add_gait(LegGait& leg, const GaitPart& part, float strength, float weight) noexcept {
    const auto at = [&](const StrengthValue& v, float usual) { return mix(usual, v.at(strength), weight); };
    stronger(leg.ground_time, at(part.ground_time, 1), 1);
    stronger(leg.step, at(part.step, 1), 1);
    stronger(leg.lift, at(part.lift, 1), 1);
    stronger(leg.stiff, at(part.stiff, 0), 0);
    stronger(leg.turned_out, at(part.turned_out, 0), 0);
    stronger(leg.sink, at(part.sink, 0), 0);
    stronger(leg.hips_drop, at(part.hips_drop, 0), 0);
    stronger(leg.trunk_over, at(part.trunk_over, 0), 0);
}

ClipSteps find_steps(const Clip& clip, const ClipBinding& binding, const Skeleton& skeleton, std::span<const int> feet) {
    ClipSteps out;
    out.count = std::min(feet.size(), kMostLegs);
    out.duration = clip.duration;
    out.loop = clip.settings.loop;
    if (!(clip.duration > 0)) return out;
    bool search = false;
    std::array<bool, kMostLegs> marked{};
    for (std::size_t f = 0; f < out.count; ++f) {
        if (feet[f] < 0) continue;
        const std::string bone = skeleton.names[static_cast<std::size_t>(feet[f])], plant = marker_name("plant", f, bone), lift = marker_name("lift", f, bone);
        std::vector<float> down, up;
        for (const ClipMarker& m : clip.markers) if (m.name == plant) down.push_back(m.time); else if (m.name == lift) up.push_back(m.time);
        marked[f] = !down.empty();
        search = search || !marked[f] || (up.empty() && (out.loop || down.size() > 1));
        std::ranges::sort(down);
        std::ranges::sort(up);
        if (!out.loop && !up.empty() && !down.empty() && up[0] > 0 && up[0] < down[0]) out.feet[f].push_back({0, up[0], false});
        for (std::size_t i = 0; i < down.size(); ++i) {
            const float next = i + 1 < down.size() ? down[i + 1] : out.loop ? down[0] + clip.duration : clip.duration;
            float to = -1;
            for (const float u : up) for (const float at : {u, u + clip.duration}) if (to < 0 && at > down[i] && at < next && (at <= clip.duration || out.loop)) to = at;
            if (to < 0 && !out.loop && i + 1 == down.size()) to = std::max(clip.duration, down[i]);  // no lift follows: it stands to the end
            out.feet[f].push_back({down[i], to});
        }
    }
    Pose local, model;
    const auto posed = [&](float at) {
        local = skeleton.rest;
        sample(clip, binding, at, local);
        skeleton.to_model(local, model);
    };
    // the bone the leg hangs from: against it a clip that travels reads as one that does not
    const auto thigh_of = [&](int foot) {
        for (int up = 0; up < 2 && skeleton.parents[static_cast<std::size_t>(foot)] >= 0; ++up) foot = skeleton.parents[static_cast<std::size_t>(foot)];
        return static_cast<std::size_t>(foot);
    };
    const auto measure_travel = [&] {
        Vec3 way{};
        float time = 0;
        for (std::size_t f = 0; f < out.count; ++f) {
            if (out.feet[f].empty()) continue;
            const FootStand& s = out.feet[f][0];
            const auto foot = static_cast<std::size_t>(feet[f]), thigh = thigh_of(feet[f]);
            float leg = 0;
            for (std::size_t b = foot; b != thigh; b = static_cast<std::size_t>(skeleton.parents[b])) leg += length(skeleton.rest[b].t);
            const float to = out.loop && s.to > clip.duration ? s.to - clip.duration : s.to;
            if (!(leg > 0) || !(s.to > s.from)) continue;
            posed(s.from);
            const Vec3 a = sub(model[foot].t, model[thigh].t);
            posed(to);
            const Vec3 went = mul(sub(a, sub(model[foot].t, model[thigh].t)), 1 / leg);
            way = add(way, {went.x, 0, went.z});
            time += s.to - s.from;
        }
        if (time > 0) out.travel = mul(way, 1 / time);
    };
    if (!search) { measure_travel(); return out; }
    const auto n = static_cast<std::size_t>(std::clamp(clip.duration * 30.0f, 24.0f, 240.0f));
    const float seconds = clip.duration / static_cast<float>(out.loop ? n : n - 1);
    std::array<std::vector<Vec3>, kMostLegs> ways;
    std::array<float, kMostLegs> lengths{};
    for (std::size_t i = 0; i < n; ++i) {
        posed(static_cast<float>(i) * seconds);
        for (std::size_t f = 0; f < out.count; ++f) {
            if (feet[f] < 0) continue;
            const Vec3 foot = model[static_cast<std::size_t>(feet[f])].t;
            const Vec3 hip = model[thigh_of(feet[f])].t;
            lengths[f] = std::max(lengths[f], length(sub(foot, hip)));
            ways[f].push_back({foot.x - hip.x, foot.y, foot.z - hip.z});
        }
    }
    for (std::size_t f = 0; f < out.count; ++f) {
        if (ways[f].empty()) continue;
        std::vector<FootStand> seen;
        stands_of(ways[f], out.loop, seconds, lengths[f], seen);
        if (!marked[f]) { out.feet[f] = std::move(seen); continue; }
        const bool lifts = std::ranges::any_of(out.feet[f], [](const FootStand& s) { return s.to >= 0; });
        if (seen.empty() && !lifts) { out.feet[f].clear(); continue; }  // it stands all the time
        // marked where it comes down, but not where it lifts: the way it moves tells the rest
        const float usual = seen.empty() ? 0.6f * clip.duration / static_cast<float>(out.feet[f].size()) : seen[0].to - seen[0].from;
        for (FootStand& s : out.feet[f]) if (s.to < 0) s.to = s.from + usual;
    }
    measure_travel();
    return out;
}

namespace {
// A foot of a clip that ends: its fall and its stand so that `at` finds it on the ground or on its way through the air as it is.
FootFall fall_at(const std::vector<FootStand>& stands, double time, double begin, double length, double at) noexcept {
    const auto seconds = [](float v) { return static_cast<double>(v); };
    const FootStand* before = nullptr;
    const FootStand* next = nullptr;
    for (const FootStand& s : stands) if (seconds(s.from) <= time) before = &s; else if (next == nullptr) next = &s;
    if (before != nullptr && time <= seconds(before->to)) {
        const double whole = std::max(1e-3, seconds(before->to) - seconds(before->from)), stays = std::min(1.0, whole / length);
        return {static_cast<float>(part_of(at - stays * std::min((time - seconds(before->from)) / whole, 0.999999))), static_cast<float>(stays)};
    }
    if (next == nullptr) return {static_cast<float>(part_of((seconds(before->from) - begin) / length)), static_cast<float>(std::clamp((seconds(before->to) - seconds(before->from)) / length, 0.05, 0.95))};
    const double air = before != nullptr ? (seconds(next->from) - seconds(before->to)) / length : 1 - std::min(0.65, (seconds(next->to) - seconds(next->from)) / length);
    return {static_cast<float>(part_of((seconds(next->from) - begin) / length)), static_cast<float>(std::clamp(1 - air, 0.05, 0.95))};
}
// Of a clip that ends: the last fall before that time, of the foot that falls most often, and how long a cycle lasts there.
bool cycle_at(const ClipSteps& steps, double time, double& begin, double& length) noexcept {
    std::array<double, kMostLegs> first{};
    std::size_t lead = steps.count, most = 0;
    for (std::size_t f = 0; f < steps.count; ++f) {
        std::size_t falls = 0;
        for (const FootStand& s : steps.feet[f]) if (s.fell && falls++ == 0) first[f] = static_cast<double>(s.from);
        if (falls == 0) first[f] = -1;
        if (falls > most) { most = falls; lead = f; }
    }
    if (lead == steps.count) return false;
    double before = -1, next = -1, last = -1;
    for (const FootStand& s : steps.feet[lead]) if (const double at = static_cast<double>(s.from); s.fell) {
        if (at <= time || before < 0) { last = before; before = at; } else if (next < 0) next = at;
    }
    begin = before;
    length = next >= 0 ? next - before : last >= 0 ? before - last : 0;
    for (std::size_t f = 0; f < steps.count && !(length > 1e-3); ++f) if (f != lead && first[f] >= 0) length = 2 * std::abs(first[f] - first[lead]);
    return true;
}
}  // namespace

bool step_cycle(const ClipSteps& steps, float seconds, StepCycle& out) noexcept {
    std::size_t lead = 0;
    while (lead < steps.count && steps.feet[lead].empty()) ++lead;
    if (lead >= steps.count || !(steps.duration > 0)) return false;
    const std::vector<FootStand>& falls = steps.feet[lead];
    const double duration = static_cast<double>(steps.duration);
    double at = static_cast<double>(seconds), begin = static_cast<double>(falls[0].from), length = 0;
    if (steps.loop) {
        at -= duration * std::floor(at / duration);
        std::size_t i = falls.size();
        while (i > 0 && static_cast<double>(falls[i - 1].from) > at) --i;
        begin = i > 0 ? static_cast<double>(falls[i - 1].from) : static_cast<double>(falls.back().from) - duration;
        length = (i < falls.size() ? static_cast<double>(falls[i].from) : static_cast<double>(falls[0].from) + duration) - begin;
    } else if (!cycle_at(steps, at, begin, length)) return false;
    if (!(length > 1e-3)) return false;
    out = StepCycle{};
    out.at = steps.loop || at < begin ? part_of((at - begin) / length) : std::min((at - begin) / length, 0.999999);  // past the last fall it does not go round
    out.seconds = static_cast<float>(length);
    out.count = steps.count;
    for (std::size_t f = 0; f < steps.count; ++f) {
        if (!steps.loop && !steps.feet[f].empty()) { out.feet[f] = fall_at(steps.feet[f], at, begin, length, out.at); continue; }
        double nearest = 1e30;
        for (const FootStand& s : steps.feet[f]) for (const double turn : {-1.0, 0.0, 1.0}) {
            const double place = (static_cast<double>(s.from) + turn * duration - begin) / length;
            if (std::abs(place - 0.5) >= nearest) continue;
            nearest = std::abs(place - 0.5);
            out.feet[f] = {static_cast<float>(part_of(place)), static_cast<float>(std::clamp((static_cast<double>(s.to) - static_cast<double>(s.from)) / length, 0.05, 0.95))};
        }
    }
    return true;
}

float carries(const FootFall& foot, double at) noexcept {
    if (!(foot.stays > 0)) return 0;
    const double x = part_of(at - static_cast<double>(foot.down)) / static_cast<double>(foot.stays);
    if (x >= 1) return 0;
    const double s = core::detmath::sin(0.5 * kTurn * x);
    return static_cast<float>(s * s);
}
float aloft(const FootFall& foot, double at) noexcept {
    if (!(foot.stays > 0) || foot.stays >= 1) return 0;
    return static_cast<float>(std::clamp((part_of(at - static_cast<double>(foot.down)) - static_cast<double>(foot.stays)) / (1 - static_cast<double>(foot.stays)), 0.0, 1.0));
}
float swings(const FootFall& foot, double at) noexcept {
    const float x = aloft(foot, at);
    return smooth(std::min(1.0f, 4 * std::min(x, 1 - x)));
}

GaitClock gait_clock(std::span<const LegGait> legs, const StepCycle& cycle, float stride) noexcept {
    double x = 0, y = 0;
    for (std::size_t f = 0; f < std::min(legs.size(), cycle.count); ++f) {
        const FootFall& foot = cycle.feet[f];
        if (legs[f].ground_time == 1 || !(foot.stays > 0)) continue;
        // half its stand takes the wanted share of the time, on both sides of the middle
        const double stays = static_cast<double>(foot.stays), wanted = std::clamp(static_cast<double>(legs[f].ground_time), 0.05, 0.9 / stays);
        const double swing = 0.5 * kTurn * stays * (1 - wanted) / core::detmath::sin(0.5 * kTurn * stays * wanted);
        const double middle = kTurn * (static_cast<double>(foot.down) + 0.5 * stays);
        x += swing * core::detmath::cos(middle);
        y += swing * core::detmath::sin(middle);
    }
    const double swing = std::sqrt(x * x + y * y);
    if (!(swing > 0)) return {};
    const double most = stride > 0 ? std::min(kMostSwing, kMostLead * kTurn / static_cast<double>(stride)) : kMostSwing;
    return {std::min(swing, most), part_of(core::detmath::atan2(y, x) / kTurn)};
}
double place_at(const GaitClock& clock, double even) noexcept {
    return clock.swing == 0 ? even : even + clock.swing / kTurn * core::detmath::sin(kTurn * (even - clock.middle));
}
double even_at(const GaitClock& clock, double place) noexcept {
    if (clock.swing == 0) return place;
    double low = place - clock.swing / kTurn, high = place + clock.swing / kTurn, even = place;
    for (int pass = 0; pass < 24; ++pass) {
        const double off = place_at(clock, even) - place;
        if (std::abs(off) < 1e-9) break;
        (off > 0 ? high : low) = even;
        const double next = even - off / (1 + clock.swing * core::detmath::cos(kTurn * (even - clock.middle)));
        even = next > low && next < high ? next : 0.5 * (low + high);
    }
    return even;
}

bool GaitDrawn::nothing() const noexcept {
    return sink == 0 && hips == 0 && trunk == 0 &&
           std::ranges::all_of(legs, [](const Leg& l) { return l.ahead == 0 && l.low == 0 && l.out == 0 && l.turned == 0; });
}

void GaitDrawn::add(const GaitDrawn& o, float w) noexcept {
    sink += o.sink * w;
    hips += o.hips * w;
    trunk += o.trunk * w;
    for (std::size_t f = 0; f < legs.size(); ++f) {
        legs[f].ahead += o.legs[f].ahead * w;
        legs[f].low += o.legs[f].low * w;
        legs[f].out += o.legs[f].out * w;
        legs[f].turned += o.legs[f].turned * w;
        legs[f].air += o.legs[f].air * w;
    }
}

GaitLeg gait_leg(const Skeleton& skeleton, int hips, int foot, std::span<const int> chain) {
    GaitLeg leg;
    if (foot < 0 || hips < 0) return leg;
    Pose model;
    skeleton.to_model(skeleton.rest, model);
    const auto at = [&](int bone) -> const Bone& { return model[static_cast<std::size_t>(bone)]; };
    const int knee = skeleton.parents[static_cast<std::size_t>(foot)];
    leg.thigh = !chain.empty() ? chain.front() : knee >= 0 ? skeleton.parents[static_cast<std::size_t>(knee)] : -1;
    if (leg.thigh < 0) return leg;
    leg.foot = foot;
    for (int b = foot; b >= 0 && b != leg.thigh; b = skeleton.parents[static_cast<std::size_t>(b)])
        if (const int up = skeleton.parents[static_cast<std::size_t>(b)]; up >= 0) leg.length += length(sub(at(b).t, at(up).t));
    leg.flat = at(foot).t.y;
    leg.side = at(foot).t.x >= at(hips).t.x ? 1.0f : -1.0f;
    leg.rest = at(foot).r;
    return leg;
}

GaitDrawn gait_of(const GaitRig& rig, std::span<const LegGait> legs, const StepCycle* cycle, float stride) {
    GaitDrawn out;
    const std::size_t n = std::min({legs.size(), rig.legs.size(), kMostLegs});
    for (std::size_t f = 0; f < n; ++f) if (rig.legs[f].foot >= 0) out.legs[f].turned = legs[f].turned_out * kDegree * rig.legs[f].side;
    if (cycle == nullptr) return out;
    const double at = cycle->at;
    float mean = 0, count = 0;
    for (std::size_t f = 0; f < std::min(n, cycle->count); ++f) {
        const GaitLeg& leg = rig.legs[f];
        if (leg.foot < 0) continue;
        const float load = carries(cycle->feet[f], at), air = swings(cycle->feet[f], at);
        GaitDrawn::Leg& d = out.legs[f];
        d.ahead = std::clamp((legs[f].step - 1) * 0.5f * stride, -kMostShift * leg.length, kMostShift * leg.length);
        d.low = (1 - legs[f].lift) * air;
        const float way = aloft(cycle->feet[f], at);
        d.out = std::min(1.0f, 2 * legs[f].stiff) * smooth(2 * std::min(way, 1 - way));
        d.air = air;
        out.sink += legs[f].sink * leg.length * load;
        out.hips += legs[f].hips_drop * kDegree * leg.side * load;
        out.trunk -= legs[f].trunk_over * kDegree * leg.side * load;
        mean += d.ahead;
        count += 1;
    }
    // the body stays in the middle of its feet
    if (mean != 0) for (std::size_t f = 0; f < std::min(n, cycle->count); ++f) if (rig.legs[f].foot >= 0) out.legs[f].ahead -= mean / count;
    return out;
}

void draw_gait(PoseSpace& p, const GaitRig& rig, const GaitDrawn& gait, std::span<const Vec3> beside, Vec3 ahead, Vec3 front) {
    const bool moves = dot(ahead, ahead) > 0;
    if ((gait.nothing() && !moves && std::ranges::all_of(beside, [](Vec3 b) { return dot(b, b) == 0; })) || rig.hips < 0) return;
    const Skeleton& sk = *p.skeleton;
    const auto at = [&](int bone) -> const Bone& { return p.model[static_cast<std::size_t>(bone)]; };
    struct Foot { std::size_t leg = 0; Bone target; Vec3 pole{}; };
    std::array<Foot, kMostLegs> feet;
    std::size_t count = 0;
    for (std::size_t f = 0; f < std::min(rig.legs.size(), kMostLegs); ++f) {
        const GaitLeg& leg = rig.legs[f];
        if (leg.foot < 0) continue;
        const GaitDrawn::Leg& d = gait.legs[f];
        Foot& to = feet[count++];
        to = {f, at(leg.foot), knee_pole(p, leg.foot)};
        if (f < beside.size()) to.target.t = add(to.target.t, beside[f]);
        const Vec3 up{0, 1, 0};
        if (d.turned != 0) {
            const Quat turn = qaxis_angle(up, d.turned);
            to.target.r = qnormalize(qmul(turn, to.target.r));
            to.pole = qrotate(turn, to.pole);
        }
        if (d.low != 0) {
            to.target.t.y += (leg.flat - to.target.t.y) * d.low;
            const Quat level = qmul(qtwist(qmul(to.target.r, qconj(leg.rest)), up), leg.rest);
            to.target.r = qnlerp(to.target.r, level, std::clamp(d.low, 0.0f, 1.0f));
        }
    }
    if (moves) for (std::size_t b = 0; b < sk.size(); ++b) {
        if (sk.parents[b] >= 0) continue;
        Bone root = p.model[b];
        root.t = add(root.t, ahead);
        p.set_model(static_cast<int>(b), root);
    }
    const Vec3 left{front.z, 0, -front.x};
    if (gait.sink != 0 || gait.hips != 0) {
        Bone hips = at(rig.hips);
        if (gait.hips != 0) {
            // about the hip of the leg that carries, so its knee keeps its bend
            Vec3 pivot{};
            float legs = 0;
            for (const GaitLeg& leg : rig.legs) if (leg.foot >= 0 && leg.side * gait.hips > 0) { pivot = add(pivot, at(leg.thigh).t); legs += 1; }
            pivot = legs > 0 ? mul(pivot, 1 / legs) : hips.t;
            const Quat tip = qaxis_angle(front, gait.hips);
            hips.t = add(pivot, qrotate(tip, sub(hips.t, pivot)));
            hips.r = qnormalize(qmul(tip, hips.r));
        }
        hips.t.y -= gait.sink;
        p.set_model(rig.hips, hips);
        if (gait.hips != 0 && !rig.spine.empty()) p.set_model_rotation(rig.spine[0], qmul(qaxis_angle(front, -gait.hips), at(rig.spine[0]).r));
    }
    if (gait.trunk != 0 && !rig.spine.empty()) {
        constexpr float kLevel = 0.6f;  // of the lean the head takes back
        const Quat share = qaxis_angle(front, gait.trunk / static_cast<float>(rig.spine.size()));
        for (const int b : rig.spine) p.set_model_rotation(b, qmul(share, at(b).r));
        if (rig.head >= 0) p.set_model_rotation(rig.head, qmul(qaxis_angle(front, -kLevel * gait.trunk), at(rig.head).r));
    }
    float drop = 0, most = 0;
    const std::span<Foot> set = std::span(feet).first(count);
    for (const Foot& to : set) {
        const GaitLeg& leg = rig.legs[to.leg];
        const Vec3 off = sub(to.target.t, at(leg.thigh).t);
        const float reach = 0.998f * leg.length, level = off.x * off.x + off.z * off.z;
        if (off.y < 0 && level < reach * reach) drop = std::max(drop, (-off.y - std::sqrt(reach * reach - level)) * (1 - gait.legs[to.leg].air));
        most = std::max(most, kMostDrop * leg.length);
    }
    drop = std::min(drop, most);
    if (drop > 0) {
        Bone hips = at(rig.hips);
        hips.t.y -= drop;
        p.set_model(rig.hips, hips);
    }
    for (Foot& to : set) {
        const GaitLeg& leg = rig.legs[to.leg];
        if (const float out = gait.legs[to.leg].out; out != 0) to.target.t = add(to.target.t, mul(left, leg.side * out * kRound * leg.length));
        const ChainGoal goal{to.target.t, to.target.r, 1, 1, to.pole};
        const std::span<const int> chain = to.leg < rig.chains.size() ? std::span<const int>(rig.chains[to.leg]) : std::span<const int>{};
        if (chain.empty()) (void)limb_ik(p, leg.foot, goal, rig.limits);
        else (void)fabrik_ik(p, chain, goal, rig.limits);
    }
}

}  // namespace jage::animation

JAGE_FP_STRICT_END
