// Motion warping (manual chapter 32, "Motion warping"): inside a clip's warp windows the root motion is scaled per axis
// and turned so the root lands on the window's target at the window's end; outside them it is the clip's own.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

#include "jage/animation/animator.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/hash.hpp"
#include "jage/scene/origin.hpp"

namespace jage::animation {
namespace {

constexpr float kTravel = 0.1f;      // metres: an axis the clip covers less along is offset, not scaled
constexpr float kPi = 3.14159265f;

RootDelta compose(const RootDelta& a, const RootDelta& b) { return {add(a.position, qrotate(a.rotation, b.position)), qnormalize(qmul(a.rotation, b.rotation))}; }
// the turn of q about the vertical, -pi..pi
float yaw_of(Quat q) {
    const Vec3 f = qrotate(q, Vec3{0, 0, 1});
    return static_cast<float>(core::detmath::atan2(static_cast<double>(f.x), static_cast<double>(f.z)));
}
float wrap_pi(float a) { return a > kPi ? a - 2 * kPi : a < -kPi ? a + 2 * kPi : a; }
float axis_of(Vec3 v, int i) { return i == 0 ? v.x : i == 1 ? v.y : v.z; }
void set_axis(Vec3& v, int i, float x) { (i == 0 ? v.x : i == 1 ? v.y : v.z) = x; }

// The warped path from the start of the warp to `t` in the frame where it began, and its turn.
Vec3 warped_at(const Clip& clip, const WarpTarget& w, float begin, float end, float t, Quat& turn) {
    const RootDelta c = root_motion(clip, begin, t);
    const float f = end > begin ? std::clamp((t - begin) / (end - begin), 0.0f, 1.0f) : 1.0f;
    turn = qnormalize(qmul(c.rotation, qaxis_angle(Vec3{0, 1, 0}, w.turn * f)));
    return add(mul(c.position, w.scale), mul(w.offset, f));
}

Vec3 divided(Vec3 v, Vec3 s) { return {s.x != 0 ? v.x / s.x : v.x, s.y != 0 ? v.y / s.y : v.y, s.z != 0 ? v.z / s.z : v.z}; }

// Takes the target at `x` for the window ending at `end`: the scales, offsets and turn that land the root on `goal`, or a refusal.
void enter(const Clip& clip, const WarpWindow& win, int clip_index, int window, float x, float end, float base, const Vec3& p0, const Quat& r0, const Vec3& scale, const scene::Transform& goal, WarpTarget& t) {
    t.clip = static_cast<std::int16_t>(clip_index);
    t.window = static_cast<std::int16_t>(window);
    t.start = x - base;
    t.reached = x - base;
    t.axis = 0;
    t.asked = 0;
    t.scale = {1, 1, 1};
    t.offset = {};
    t.turn = 0;
    // the target in the frame at x, in the clip's units
    const Vec3 want = divided(qrotate(qconj(r0), sub(goal.position, p0)), scale);
    const RootDelta rest = root_motion(clip, x, end);
    for (int i = 0; i < 3; ++i) {
        const float c = axis_of(rest.position, i), need = axis_of(want, i);
        if (std::abs(c) >= kTravel) {
            const float s = need / c;
            if (!(s >= win.min_scale[i] - 1e-4f && s <= win.max_scale[i] + 1e-4f)) { t.result = WarpResult::RefusedScale; t.axis = static_cast<std::uint8_t>(i); t.asked = s; return; }
            set_axis(t.scale, i, s);
        } else {
            const float o = need - c;
            if (!(std::abs(o) <= win.max_offset + 1e-5f)) { t.result = WarpResult::RefusedOffset; t.axis = static_cast<std::uint8_t>(i); t.asked = o; return; }
            set_axis(t.offset, i, o);
        }
    }
    const float turn = wrap_pi(yaw_of(qmul(qconj(r0), goal.rotation)) - yaw_of(rest.rotation));
    if (!(std::abs(turn) <= win.max_turn * kPi / 180.0f + 1e-5f)) { t.result = WarpResult::RefusedTurn; t.asked = turn * 180.0f / kPi; return; }
    t.turn = turn;
    t.result = WarpResult::Warping;
}

// The piece from x to y of a window warping since `begin`, the mover at (px, rx): the plan's piece plus the share of y in
// what is left of the window of where the plan would land from here against the target, so the window's end is on it.
RootDelta warped_piece(const Clip& clip, const WarpTarget& t, const scene::Transform& goal, float begin, float end, float x, float y, const Vec3& px, const Quat& rx, const Vec3& scale) {
    Quat qx, qy, qe;
    const Vec3 wx = warped_at(clip, t, begin, end, x, qx), wy = warped_at(clip, t, begin, end, y, qy), we = warped_at(clip, t, begin, end, end, qe);
    const Quat back = qconj(qx);
    const Vec3 land = add(px, qrotate(rx, mul(scale, qrotate(back, sub(we, wx)))));
    const Quat facing = qnormalize(qmul(rx, qmul(back, qe)));
    const float f = end > x ? std::clamp((y - x) / (end - x), 0.0f, 1.0f) : 1.0f;
    const Vec3 miss = divided(qrotate(qconj(rx), sub(goal.position, land)), scale);
    const Quat correct = qnormalize(qmul(qconj(facing), goal.rotation));
    const Quat share = f >= 1.0f ? correct : qnlerp(Quat{}, correct, f);
    return {add(qrotate(back, sub(wy, wx)), mul(miss, f)), qnormalize(qmul(qmul(back, qy), share))};
}

int target_of(const MotionWarp& mw, std::uint64_t name) {
    for (std::size_t i = 0; i < mw.targets.size(); ++i) if (mw.targets[i].name.hash == name) return static_cast<int>(i);
    return -1;
}

// A clip that does not advance (paused) inside a window it warps keeps the target warping.
void hold(const Clip& clip, int clip_index, float time, WarpInput& in) {
    const float d = clip.duration;
    const float at = clip.settings.loop ? time - std::floor(time / d) * d : std::clamp(time, 0.0f, d);
    for (std::size_t i = 0; i < clip.warp.size(); ++i) {
        const WarpWindow& win = clip.warp[i];
        if (at < win.start || at >= std::min(win.end, d)) continue;
        const int k = target_of(*in.warp, core::fnv1a64(win.target));
        if (k < 0) continue;
        const WarpTarget& t = in.warp->targets[static_cast<std::size_t>(k)];
        if (t.result == WarpResult::Warping && t.clip == clip_index && t.window == static_cast<std::int16_t>(i) && k < 64) in.touched |= std::uint64_t{1} << k;
    }
}

struct Span { float start, end, base; int window; };

}  // namespace

RootDelta warped_root_motion(const Clip& clip, int clip_index, float from, float to, WarpInput& in) {
    in.landed = false;
    if (clip.warp.empty() || in.warp == nullptr || !in.warp->enabled || clip.duration <= 0) return root_motion(clip, from, to);
    if (!(to > from)) { hold(clip, clip_index, from, in); return root_motion(clip, from, to); }
    const bool loop = clip.settings.loop;
    const float d = clip.duration;
    const float a = loop ? from : std::clamp(from, 0.0f, d), b = loop ? to : std::clamp(to, 0.0f, d);
    if (!(b > a)) { hold(clip, clip_index, from, in); return root_motion(clip, from, to); }
    // the windows' times in the span, in the clip's unwrapped time
    thread_local std::vector<Span> spans;
    spans.clear();
    float base = loop ? std::floor(a / d) * d : 0.0f;
    for (int guard = 0; base < b && guard < 64; ++guard, base += d) {
        for (std::size_t i = 0; i < clip.warp.size(); ++i) {
            const float s = base + clip.warp[i].start, e = base + std::min(clip.warp[i].end, d);
            if (s < b && e > a) spans.push_back(Span{s, e, base, static_cast<int>(i)});
        }
        if (!loop) break;
    }
    if (spans.empty()) return root_motion(clip, from, to);
    std::stable_sort(spans.begin(), spans.end(), [](const Span& x, const Span& y) { return x.start < y.start; });
    RootDelta out;
    float t = a;
    bool warped = false;
    for (const Span& sp : spans) {
        if (sp.end <= t) continue;
        if (sp.start > t) { out = compose(out, root_motion(clip, t, sp.start)); t = sp.start; }
        const WarpWindow& win = clip.warp[static_cast<std::size_t>(sp.window)];
        const float x = t, y = std::min(b, sp.end);
        const int index = target_of(*in.warp, core::fnv1a64(win.target));
        WarpTarget* target = index >= 0 ? &in.warp->targets[static_cast<std::size_t>(index)] : nullptr;
        RootDelta piece;
        if (target != nullptr && target->active) {
            if (index < 64) in.touched |= std::uint64_t{1} << index;
            // the mover where this piece begins: its placement at the tick's start moved by this tick's root motion before x
            const Quat rx = qnormalize(qmul(in.rotation, out.rotation));
            const Vec3 px = add(in.position, qrotate(in.rotation, mul(in.scale, out.position)));
            const scene::Transform goal = scene::to_local(in.origin, {target->position, target->rotation});
            const bool continues = target->clip == clip_index && target->window == sp.window && x > sp.start && std::abs(x - sp.base - target->reached) < 1e-3f;
            if (!continues) enter(clip, win, clip_index, sp.window, x, sp.end, sp.base, px, rx, in.scale, goal, *target);
            if (target->result == WarpResult::Warping) {
                piece = warped_piece(clip, *target, goal, sp.base + target->start, sp.end, x, y, px, rx, in.scale);
                if (y >= sp.end) {
                    target->result = in.leaving ? WarpResult::Interrupted : WarpResult::Landed;
                    in.landed = !in.leaving;
                }
                warped = true;
            } else piece = root_motion(clip, x, y);
            target->reached = y - sp.base;
        } else piece = root_motion(clip, x, y);
        out = compose(out, piece);
        t = y;
    }
    if (t < b) out = compose(out, root_motion(clip, t, b));
    // a tick no window warped is the clip's own root motion, bit for bit
    return warped ? out : root_motion(clip, from, to);
}

}  // namespace jage::animation
