#include "jage/animation/contacts.hpp"

#include <algorithm>
#include <cmath>

#include "body.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/saturate.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::animation {
namespace detail {

const Limb* Body::limb(std::string_view id, bool hand) const noexcept {
    for (const Limb& l : limbs) if (l.hand == hand && l.id == id) return &l;
    return nullptr;
}

namespace {
std::string limb_id(const ProfileSlot& s) {
    const std::string side = s.side == Side::Left ? "L" : s.side == Side::Right ? "R" : "";
    if (s.name.starts_with("Front")) return "F" + side;
    return s.name.starts_with("Back") ? "B" + side : side;
}
Vec3 local_point(const Pose& model, int bone, Vec3 at) {
    const Bone& b = model[static_cast<std::size_t>(bone)];
    return qrotate(qconj(b.r), sub(at, b.t));
}
}  // namespace

Body make_body(const Avatar& a) {
    Body out;
    const Profile* p = builtin_profile(a.profile);
    if (p == nullptr) return out;
    Pose rest;
    a.skeleton.to_model(a.skeleton.rest, rest);
    const auto at = [&](int bone) { return rest[static_cast<std::size_t>(bone)].t; };
    out.forward = facing(a);
    out.size = std::max(a.height, 1e-3f);
    std::vector<std::pair<int, const ProfileSlot*>> found;
    float lowest = 1e30f;
    for (const ProfileSlot& s : p->slots) {
        const int b = a.bone_of(s.name);
        if (b < 0) continue;
        if (s.kind == "hips") out.hips = b;
        if (s.kind == "chest" || s.kind == "upper_chest" || (s.kind == "spine" && out.chest < 0)) out.chest = b;
        if (s.kind == "foot" || s.kind == "toes") lowest = std::min(lowest, at(b).y);
        for (const char* kind : {"hips", "spine", "chest", "upper_chest", "shoulder", "upper_arm", "lower_arm", "hand", "upper_leg", "lower_leg", "foot", "toes"})
            if (s.kind == kind) { found.emplace_back(b, &s); break; }
    }
    // a rig stands on the model's origin; one whose origin lies elsewhere stands on its lowest foot bone
    out.floor = lowest < 1e29f && (lowest < 0 || lowest > 0.35f * out.size) ? lowest : 0.0f;
    std::stable_sort(found.begin(), found.end(), [](const auto& x, const auto& y) { return x.first < y.first; });
    for (const auto& [b, s] : found) { out.joints.emplace_back(s->name, b); out.kinds.push_back(s->kind); }
    for (const auto& [b, s] : found) {
        if (s->kind != "foot" && s->kind != "hand") continue;
        Limb l;
        l.id = limb_id(*s);
        l.end = b;
        l.hand = s->kind == "hand";
        if (l.hand) {
            const int lower = a.bone_of(s->parent), middle = a.bone_of(s->side == Side::Left ? "LeftMiddleProximal" : "RightMiddleProximal");
            Vec3 along{};
            if (middle >= 0) along = mul(sub(at(middle), at(b)), 0.7f);
            else if (lower >= 0) along = mul(normalize(sub(at(b), at(lower))), 0.08f * out.size);
            l.palm = qrotate(qconj(rest[static_cast<std::size_t>(b)].r), along);
        } else {
            for (const auto& [tb, ts] : found) if (ts->kind == "toes" && ts->parent == s->name) l.toes = tb;
            const Vec3 ankle = at(b);
            Vec3 toe = l.toes >= 0 ? sub(at(l.toes), ankle) : mul(out.forward, 1.1f * std::max(ankle.y - out.floor, 0.05f * out.size));
            toe.y = 0;
            const Vec3 under{ankle.x, out.floor, ankle.z};
            l.heel = local_point(rest, b, sub(under, mul(toe, 0.3f)));
            l.ball = local_point(rest, b, add(under, toe));
            const Vec3 tip = add(under, mul(toe, 1.45f));
            l.tip = local_point(rest, l.toes >= 0 ? l.toes : b, tip);
        }
        out.limbs.push_back(std::move(l));
    }
    return out;
}

}  // namespace detail

namespace {
using detail::Body;
using detail::Limb;
using detail::point_of;
using core::json::Array;
using core::json::Object;
using core::json::Value;

constexpr float kDegrees = 57.29577951308232f;
constexpr float kTurnTime = 1.0f / 60;  // what a joint's turn is measured over

// the clip on the avatar's rig in model space, `steps` samples per frame of the clip
struct Played {
    std::vector<Pose> model;
    std::vector<float> time;
    float step = 0;
    bool loop = false;
    int per_lap = 0;   // samples of a lap; the one after it is the first of the next
    Bone lap;          // what a lap of a travelling loop adds
};
Played play(const Clip& clip, const Avatar& avatar, int steps) {
    Played out;
    out.loop = clip.settings.loop;
    const ClipBinding bind = bind_clip(clip, avatar.skeleton);
    const int frames = std::max(1, static_cast<int>(clip.frames) - 1) * steps;
    out.step = clip.duration > 0 ? clip.duration / static_cast<float>(frames) : 0;
    out.per_lap = frames;
    out.model.resize(static_cast<std::size_t>(frames) + 1);
    Pose local;
    for (int f = 0; f <= frames; ++f) {
        const float t = clip.duration * static_cast<float>(f) / static_cast<float>(frames);
        local = avatar.skeleton.rest;
        sample_to_end(clip, bind, t, local);
        avatar.skeleton.to_model(local, out.model[static_cast<std::size_t>(f)]);
        out.time.push_back(t);
    }
    if (clip.settings.loop && !clip.motion.empty()) {
        const MotionFrame &a = clip.motion.front(), &b = clip.motion.back();
        out.lap.r = qmul(b.yaw, qconj(a.yaw));
        out.lap.t = sub(b.position, qrotate(out.lap.r, a.position));
        out.lap.t.y = 0;
        // an in-place loop's root only sways: its lap adds nothing
        if (length(out.lap.t) < 1e-3f && qangle(out.lap.r) < 1e-3f) out.lap = Bone{};
    }
    return out;
}

Vec3 part_point(const Limb& l, ContactPart part, const Pose& m) {
    return part == ContactPart::Palm ? point_of(m, l.end, l.palm) : part == ContactPart::Heel ? point_of(m, l.end, l.heel) : point_of(m, l.end, l.ball);
}
Vec3 on_lap(const Played& p, Vec3 v, int lap) { return lap == 0 ? v : add(qrotate(p.lap.r, v), p.lap.t); }

std::vector<Vec3> velocities(const Played& p, const std::vector<Vec3>& at, bool loop) {
    const int n = static_cast<int>(at.size());
    std::vector<Vec3> v(at.size());
    if (n < 2 || p.step <= 0) return v;
    const auto i = [](int k) { return static_cast<std::size_t>(k); };
    for (int f = 0; f < n; ++f) {
        const int a = std::max(0, f - 1), b = std::min(n - 1, f + 1);
        v[i(f)] = mul(sub(at[i(b)], at[i(a)]), 1.0f / (p.step * static_cast<float>(b - a)));
    }
    if (loop) {
        const Vec3 seam = mul(add(v.back(), qrotate(p.lap.r, v.front())), 0.5f);
        v.back() = seam;
        v.front() = qrotate(qconj(p.lap.r), seam);
    }
    return v;
}

float median(std::vector<float>& v) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end(), [](float a, float b) { return std::isnan(b) ? !std::isnan(a) : a < b; });
    return v.size() % 2 == 1 ? v[v.size() / 2] : 0.5f * (v[v.size() / 2 - 1] + v[v.size() / 2]);
}

struct FootPart { const Limb* limb; ContactPart part; std::vector<Vec3> at, v; };
std::vector<FootPart> foot_parts(const Played& p, const Body& body, bool loop) {
    std::vector<FootPart> out;
    for (const Limb& l : body.limbs) if (!l.hand) for (const ContactPart part : {ContactPart::Heel, ContactPart::Ball}) {
        FootPart f{&l, part, {}, {}};
        for (const Pose& m : p.model) f.at.push_back(part_point(l, part, m));
        f.v = velocities(p, f.at, loop);
        out.push_back(std::move(f));
    }
    return out;
}

// the middle speed of whatever part of the feet is lowest, turned round
Vec3 speed_over_ground(const std::vector<FootPart>& feet, float size) {
    if (feet.empty()) return {};
    float floor = 1e30f;
    for (const FootPart& f : feet) for (const Vec3& a : f.at) floor = std::min(floor, a.y);
    std::vector<float> x, z;
    for (std::size_t k = 0; k < feet.front().at.size(); ++k) {
        const FootPart* low = &feet.front();
        for (const FootPart& f : feet) if (f.at[k].y < low->at[k].y) low = &f;
        if (low->at[k].y > floor + 0.05f * size) continue;
        x.push_back(low->v[k].x);
        z.push_back(low->v[k].z);
    }
    const Vec3 v{-median(x), 0, -median(z)};
    return length(v) < 0.05f * size ? Vec3{} : v;
}

// runs of samples that hold `in` and began where `start` held, short breaks closed and short runs dropped
std::vector<std::pair<int, int>> runs(const Played& p, bool loop, float shortest, const std::vector<char>& start, const std::vector<char>& in) {
    const int lap = p.per_lap, n = loop ? lap : lap + 1;
    std::vector<char> on(static_cast<std::size_t>(n), 0);
    const auto i = [&](int k) { return static_cast<std::size_t>(((k % n) + n) % n); };
    for (int f = 0; f < n; ++f) if (start[i(f)] != 0) {
        for (int k = f; (loop ? k < f + n : k < n) && in[i(k)] != 0; ++k) on[i(k)] = 1;
        for (int k = f; (loop ? k > f - n : k >= 0) && in[i(k)] != 0; --k) on[i(k)] = 1;
    }
    std::vector<std::pair<int, int>> out;
    if (std::find(on.begin(), on.end(), 0) == on.end()) return {{0, lap}};
    int first = 0;
    if (loop) while (on[i(first)] != 0) ++first;
    const int gap = static_cast<int>(0.05f / std::max(p.step, 1e-6f));
    for (int k = first; k < first + n; ++k) {
        if (on[i(k)] == 0) continue;
        int e = k;
        while (e + 1 < first + n && on[i(e + 1)] != 0) ++e;
        if (!out.empty() && k - out.back().second - 1 <= gap) out.back().second = e; else out.emplace_back(k, e);
        k = e;
    }
    std::erase_if(out, [&](const auto& r) { return static_cast<float>(r.second - r.first) * p.step < shortest; });
    return out;
}
void add_runs(std::vector<Contact>& out, const Played& p, const Contact& like, const std::vector<std::pair<int, int>>& found) {
    for (auto [a, b] : found) {
        if (a >= p.per_lap) { a -= p.per_lap; b -= p.per_lap; }
        Contact c = like;
        c.from = p.time[static_cast<std::size_t>(a)];
        c.to = p.time[static_cast<std::size_t>(b > p.per_lap ? b - p.per_lap : b)];
        out.push_back(std::move(c));
    }
}

bool bent(const Pose& m, int upper, int lower, int hand) {
    const auto at = [&](int b) { return m[static_cast<std::size_t>(b)].t; };
    return dot(normalize(sub(at(lower), at(upper))), normalize(sub(at(hand), at(lower)))) < 0.94f;
}
}  // namespace

bool contact_at(const Contact& c, float time, int* lap) noexcept {
    constexpr float eps = 1e-4f;
    if (lap != nullptr) *lap = 0;
    if (c.from <= c.to) return time >= c.from - eps && time <= c.to + eps;
    if (time >= c.from - eps) return true;
    if (lap != nullptr) *lap = 1;
    return time <= c.to + eps;
}

std::string contact_name(const Contact& c) {
    if (c.part != ContactPart::Palm) return "foot." + c.limb + (c.part == ContactPart::Heel ? " heel" : " ball");
    return "hand." + c.limb + (c.on.empty() ? std::string() : " on " + c.on);
}

Vec3 ground_speed(const Clip& clip, const Avatar& avatar) {
    const Body body = detail::make_body(avatar);
    const Played p = play(clip, avatar, 1);
    return speed_over_ground(foot_parts(p, body, clip.settings.loop), body.size);
}

std::vector<Contact> find_contacts(const Clip& clip, const Avatar& avatar) {
    std::vector<Contact> out;
    const Body body = detail::make_body(avatar);
    if (body.limbs.empty() || clip.duration <= 0 || clip.frames < 3) return out;
    const Played p = play(clip, avatar, 1);
    const bool loop = clip.settings.loop;
    const std::size_t n = p.model.size();
    const std::vector<FootPart> feet = foot_parts(p, body, loop);
    const Vec3 ground = speed_over_ground(feet, body.size);
    float floor = 1e30f;
    std::vector<float> lowest(n, 1e30f);
    for (const FootPart& f : feet) for (std::size_t k = 0; k < n; ++k) { floor = std::min(floor, f.at[k].y); lowest[k] = std::min(lowest[k], f.at[k].y); }
    for (const FootPart& f : feet) {
        float peak = 0;
        for (const Vec3& v : f.v) peak = std::max(peak, length(add(v, ground)));
        const float slow = std::max(0.12f * body.size, 0.08f * peak);
        std::vector<char> start(n), in(n), step(n), stays(n);
        for (std::size_t k = 0; k < n; ++k) {
            const float v = length(add(f.v[k], ground)), h = f.at[k].y - floor;
            start[k] = v < slow && h < 0.045f * body.size;
            in[k] = v < 1.6f * slow && h < 0.06f * body.size;
            // off the floor, on a step: longer still, and the lowest part at some time
            step[k] = v < 0.05f * body.size && h >= 0.06f * body.size && f.at[k].y <= lowest[k] + 0.01f * body.size;
            stays[k] = v < 0.08f * body.size && h >= 0.06f * body.size;
        }
        Contact c;
        c.limb = f.limb->id;
        c.part = f.part;
        // a run ends where the part has left its place, not where it has become fast
        std::vector<std::pair<int, int>> found = runs(p, loop, 0.06f, start, in);
        const int least = core::saturate_cast<int>(std::ceil(0.06f / std::max(p.step, 1e-6f)));
        for (auto& [a, b] : found) {
            const auto wrapped = [&](int k) { return static_cast<std::size_t>(k > p.per_lap ? k - p.per_lap : k); };
            const auto place = [&](int k) { return add(on_lap(p, f.at[wrapped(k)], k > p.per_lap ? 1 : 0), mul(ground, static_cast<float>(k) * p.step)); };
            std::vector<float> x, y, z;
            for (int k = a; k <= b; ++k) { const Vec3 v = place(k); x.push_back(v.x); y.push_back(v.y); z.push_back(v.z); }
            const Vec3 middle{median(x), median(y), median(z)};
            const auto gone = [&](int k) { return length(sub(place(k), middle)) > 0.006f * body.size && length(add(f.v[wrapped(k)], ground)) > 0.04f * body.size; };
            while (b - a > least && gone(b)) --b;
            while (b - a > least && gone(a)) ++a;
        }
        add_runs(out, p, c, found);
        add_runs(out, p, c, runs(p, loop, 0.25f, step, stays));
    }
    const Limb *left = body.limb("L", true), *right = body.limb("R", true);
    const auto slot_bone = [&](std::string_view kind, int hand) {  // the arm's bone of a kind above a hand
        for (int b = hand; b >= 0; b = avatar.skeleton.parents[static_cast<std::size_t>(b)])
            for (std::size_t j = 0; j < body.joints.size(); ++j) if (body.joints[j].second == b && body.kinds[j] == kind) return b;
        return -1;
    };
    std::vector<std::pair<int, int>> together;
    if (left != nullptr && right != nullptr && body.chest >= 0) {
        const int lu = slot_bone("upper_arm", left->end), ll = slot_bone("lower_arm", left->end), ru = slot_bone("upper_arm", right->end), rl = slot_bone("lower_arm", right->end);
        const int last = static_cast<int>(n) - 1, least = std::max(2, core::saturate_cast<int>(std::ceil(0.25f / std::max(p.step, 1e-6f))));
        const bool arms = lu >= 0 && ll >= 0 && ru >= 0 && rl >= 0;
        // the left palm in the right hand's frame, still while both hold one load; the right hand in the chest's; and the next sample that holds nothing before the body
        std::vector<Bone> between(arms ? n : 0);
        std::vector<Vec3> in_chest(between.size());
        std::vector<int> behind(between.size() + 1, last + 1);
        for (std::size_t k = between.size(); k-- > 0;) {
            const Pose& m = p.model[k];
            const Bone &r = m[static_cast<std::size_t>(right->end)], &c = m[static_cast<std::size_t>(body.chest)], &l = m[static_cast<std::size_t>(left->end)];
            between[k] = Bone{qrotate(qconj(r.r), sub(part_point(*left, ContactPart::Palm, m), r.t)), qmul(qconj(r.r), l.r), {1, 1, 1}};
            in_chest[k] = qrotate(qconj(c.r), sub(r.t, c.t));
            const bool front = dot(sub(mul(add(l.t, r.t), 0.5f), c.t), body.forward) > 0.08f * body.size && (bent(m, lu, ll, left->end) || bent(m, ru, rl, right->end));
            behind[k] = front ? behind[k + 1] : static_cast<int>(k);
        }
        for (int a = 0; a + least <= last && arms;) {
            const Bone& first = between[static_cast<std::size_t>(a)];
            int e = a;
            float moved = 0;
            for (; e + 1 <= last; ++e) {
                const Bone& now = between[static_cast<std::size_t>(e) + 1];
                if (length(sub(now.t, first.t)) > 0.012f * body.size || qangle(qmul(qconj(first.r), now.r)) * kDegrees > 5) break;
            }
            for (int k = a; k <= e; ++k) moved = std::max(moved, length(sub(in_chest[static_cast<std::size_t>(k)], in_chest[static_cast<std::size_t>(a)])));
            const bool front = behind[static_cast<std::size_t>(a)] > e;
            const float apart = length(sub(part_point(*left, ContactPart::Palm, p.model[static_cast<std::size_t>(a)]), part_point(*right, ContactPart::Palm, p.model[static_cast<std::size_t>(a)])));
            if (e - a >= least && apart < 1.0f * body.size && (moved > 0.02f * body.size ? apart < 0.8f * body.size && (front || moved > 0.1f * body.size) : front && apart < 0.6f * body.size)) {
                together.emplace_back(a, e);
                a = e + 1;
            } else ++a;
        }
        if (loop && together.size() > 1 && together.front().first == 0 && together.back().second == last) {
            const Bone &x = between.front(), &y = between[static_cast<std::size_t>(together.back().first)];
            if (length(sub(x.t, y.t)) < 0.012f * body.size) { together.back().second = p.per_lap + together.front().second; together.erase(together.begin()); }
        }
        Contact c;
        c.limb = "L";
        c.part = ContactPart::Palm;
        for (const auto& [slot, bone] : body.joints) if (bone == right->end) c.on = slot;
        add_runs(out, p, c, together);
    }
    // a palm still over the ground while the body passes holds a thing in the world
    for (const Limb& l : body.limbs) {
        if (!l.hand || body.chest < 0) continue;
        std::vector<Vec3> at;
        for (const Pose& m : p.model) at.push_back(part_point(l, ContactPart::Palm, m));
        const std::vector<Vec3> v = velocities(p, at, loop);
        std::vector<char> still(n);
        for (std::size_t k = 0; k < n; ++k) still[k] = length(add(v[k], ground)) < 0.04f * body.size;
        std::vector<std::pair<int, int>> found = runs(p, loop, 0.25f, still, still);
        std::erase_if(found, [&](const std::pair<int, int>& r) {
            Vec3 lo{1e30f, 1e30f, 1e30f}, hi{-1e30f, -1e30f, -1e30f};
            for (int k = r.first; k <= r.second; ++k) {
                const int w = k > p.per_lap ? k - p.per_lap : k;
                const Vec3 c = add(on_lap(p, p.model[static_cast<std::size_t>(w)][static_cast<std::size_t>(body.chest)].t, w == k ? 0 : 1), mul(ground, static_cast<float>(k) * p.step));
                lo = {std::min(lo.x, c.x), std::min(lo.y, c.y), std::min(lo.z, c.z)};
                hi = {std::max(hi.x, c.x), std::max(hi.y, c.y), std::max(hi.z, c.z)};
            }
            return length(sub(hi, lo)) < 0.06f * body.size;
        });
        Contact c;
        c.limb = l.id;
        c.part = ContactPart::Palm;
        add_runs(out, p, c, found);
    }
    return out;
}

namespace {
// a contact marker's name taken apart; false for any other name
struct MarkerName { bool begins = false, hand = false, whole = true; ContactPart part = ContactPart::Heel; std::string limb, on; };
bool read_marker(std::string_view name, MarkerName& out) {
    out = MarkerName{};
    const std::size_t dot_at = name.find('.');
    if (dot_at == std::string_view::npos) return false;
    const std::string_view verb = name.substr(0, dot_at);
    name.remove_prefix(dot_at + 1);
    out.begins = verb == "plant" || verb == "hold";
    out.hand = verb == "hold" || verb == "free";
    if (!out.begins && verb != "lift" && verb != "free") return false;
    if (out.hand) {
        out.part = ContactPart::Palm;
        out.whole = false;
        if (const std::size_t colon = name.find(':'); colon != std::string_view::npos) { out.on = std::string(name.substr(colon + 1)); name = name.substr(0, colon); }
    } else if (name.starts_with("heel.") || name.starts_with("ball.")) {
        out.part = name.starts_with("heel.") ? ContactPart::Heel : ContactPart::Ball;
        out.whole = false;
        name.remove_prefix(5);
    }
    out.limb = std::string(name);
    for (const char* id : {"L", "R", "FL", "FR", "BL", "BR"}) if (name == id) return true;
    return false;
}
}  // namespace

bool is_contact_marker(std::string_view name) noexcept {
    MarkerName m;
    return read_marker(name, m);
}
bool has_contact_markers(const std::vector<ClipMarker>& markers) noexcept {
    return std::any_of(markers.begin(), markers.end(), [](const ClipMarker& m) { return is_contact_marker(m.name); });
}

std::vector<Contact> contacts_of(const std::vector<ClipMarker>& markers, float duration, bool loop) {
    struct Mark { float time; MarkerName name; };
    std::vector<Mark> marks;
    for (const ClipMarker& m : markers) if (MarkerName n; read_marker(m.name, n)) marks.push_back(Mark{std::clamp(m.time, 0.0f, duration), std::move(n)});
    std::stable_sort(marks.begin(), marks.end(), [](const Mark& a, const Mark& b) { return a.time < b.time; });
    std::vector<Contact> out;
    for (const char* id : {"L", "R", "FL", "FR", "BL", "BR"}) for (const ContactPart part : {ContactPart::Heel, ContactPart::Ball, ContactPart::Palm}) {
        const bool own = std::any_of(marks.begin(), marks.end(), [&](const Mark& m) { return m.name.limb == id && !m.name.whole && m.name.part != ContactPart::Palm; });
        std::vector<const Mark*> mine;
        for (const Mark& m : marks) if (m.name.limb == id && (part == ContactPart::Palm ? m.name.hand : !m.name.hand && (own ? !m.name.whole && m.name.part == part : m.name.whole))) mine.push_back(&m);
        const Mark* open = nullptr;
        const auto close = [&](float to) { if (open != nullptr) out.push_back(Contact{id, part, open->time, to, open->name.on}); open = nullptr; };
        for (const Mark* m : mine) { close(m->time); if (m->name.begins) open = m; }
        if (open == nullptr) continue;
        // the last one runs on: to the clip's end, or in a loop to the first marker of the next lap
        const float next = mine.front()->time;
        if (!loop) close(duration);
        else if (mine.size() == 1) out.push_back(Contact{id, part, 0, duration, open->name.on});
        else if (next <= 0) close(duration);
        else close(next);
    }
    return out;
}

void set_contacts(std::vector<ClipMarker>& markers, const std::vector<Contact>& contacts, float duration, bool loop) {
    std::erase_if(markers, [](const ClipMarker& m) { return is_contact_marker(m.name); });
    const auto whole = [&](const Contact& c) { return c.from <= 1e-4f && c.to >= duration - 1e-4f; };
    const auto mark = [&](const Contact& c, const std::string& begins, const std::string& ends) {
        markers.push_back(ClipMarker{c.from, begins});
        if (!whole(c) && (loop || c.to < duration - 1e-4f)) markers.push_back(ClipMarker{c.to, ends});
    };
    std::vector<std::string> ids;
    for (const Contact& c : contacts) if (c.part != ContactPart::Palm && std::find(ids.begin(), ids.end(), c.limb) == ids.end()) ids.push_back(c.limb);
    for (const std::string& id : ids) {
        std::vector<Contact> parts;
        for (const Contact& c : contacts) if (c.limb == id && c.part != ContactPart::Palm) parts.push_back(c);
        std::stable_sort(parts.begin(), parts.end(), [](const Contact& a, const Contact& b) { return a.from < b.from; });
        // the parts that stand together are one stance: down with the first, up with the heel
        std::vector<char> used(parts.size(), 0);
        bool same = true;
        std::vector<Contact> stances;
        for (std::size_t i = 0; i < parts.size(); ++i) {
            if (used[i] != 0) continue;
            const Contact* mate = nullptr;
            for (std::size_t k = 0; k < parts.size() && mate == nullptr; ++k) {
                if (k == i || used[k] != 0 || parts[k].part == parts[i].part) continue;
                if (contact_at(parts[i], parts[k].from) || contact_at(parts[k], parts[i].from)) { mate = &parts[k]; used[k] = 1; }
            }
            used[i] = 1;
            Contact s = parts[i];
            if (mate != nullptr) {
                const Contact &heel = parts[i].part == ContactPart::Heel ? parts[i] : *mate, &ball = parts[i].part == ContactPart::Heel ? *mate : parts[i];
                same = same && std::fabs(heel.from - ball.from) < 1e-4f && std::fabs(heel.to - ball.to) < 1e-4f;
                const bool ball_first = !contact_at(heel, ball.from) && contact_at(ball, heel.from) && !whole(heel);
                s.from = ball_first ? ball.from : heel.from;
                s.to = heel.to;
            } else same = false;
            stances.push_back(s);
        }
        for (const Contact& s : stances) mark(s, "plant." + id, "lift." + id);
        if (!same) for (const Contact& c : parts) { const std::string part = c.part == ContactPart::Heel ? "heel." : "ball."; mark(c, "plant." + part + id, "lift." + part + id); }
    }
    for (const Contact& c : contacts) if (c.part == ContactPart::Palm) mark(c, "hold." + c.limb + (c.on.empty() ? std::string() : ":" + c.on), "free." + c.limb);
    std::stable_sort(markers.begin(), markers.end(), [](const ClipMarker& a, const ClipMarker& b) { return a.time < b.time; });
}

std::vector<Contact> clip_contacts(const Clip& clip, const Avatar& avatar) {
    return has_contact_markers(clip.markers) ? contacts_of(clip.markers, clip.duration, clip.settings.loop) : find_contacts(clip, avatar);
}

std::vector<std::size_t> contacts_named(const std::vector<Contact>& contacts, std::string_view limb, float time) {
    std::vector<std::size_t> out;
    for (std::size_t i = 0; i < contacts.size(); ++i) {
        const Contact& c = contacts[i];
        if ((c.part == ContactPart::Palm ? "hand." : "foot.") + c.limb == limb && contact_at(c, time)) out.push_back(i);
    }
    return out;
}

ClipCheck check_clip(ClipSide side, const std::vector<Contact>& contacts, ClipSide source) {
    ClipCheck out;
    if (side.clip == nullptr || side.avatar == nullptr) return out;
    const Clip& clip = *side.clip;
    const Body body = detail::make_body(*side.avatar);
    const Played p = play(clip, *side.avatar, 2);
    const std::vector<FootPart> feet = foot_parts(play(clip, *side.avatar, 1), body, clip.settings.loop);
    const auto bone_named = [](const Avatar& a, const std::string& name) { const int s = a.bone_of(name); return s >= 0 ? s : a.skeleton.find(name); };
    // the ground's speed that fits every planted part best
    out.ground = speed_over_ground(feet, body.size);
    const auto place = [&](const Contact& c, const Limb& l, std::size_t k, int lap) {
        const Vec3 at = on_lap(p, part_point(l, c.part, p.model[k]), lap);
        return add(at, mul(out.ground, p.time[k] + (lap == 0 ? 0.0f : clip.duration)));
    };
    if (length(out.ground) > 0) {
        double xt = 0, zt = 0, tt = 0;
        for (const Contact& c : contacts) {
            const Limb* l = c.part == ContactPart::Palm ? nullptr : body.limb(c.limb, false);
            if (l == nullptr) continue;
            double n = 0, t0 = 0, x0 = 0, z0 = 0;
            for (int pass = 0; pass < 2; ++pass) {
                for (std::size_t k = 0; k < p.model.size(); ++k) {
                    int lap = 0;
                    if (!contact_at(c, p.time[k], &lap)) continue;
                    const Vec3 at = place(c, *l, k, lap);
                    const double t = static_cast<double>(p.time[k]) + (lap == 0 ? 0.0 : static_cast<double>(clip.duration));
                    if (pass == 0) { n += 1; t0 += t; x0 += static_cast<double>(at.x); z0 += static_cast<double>(at.z); }
                    else { xt += (t - t0) * (static_cast<double>(at.x) - x0); zt += (t - t0) * (static_cast<double>(at.z) - z0); tt += (t - t0) * (t - t0); }
                }
                if (pass == 0 && n > 0) { t0 /= n; x0 /= n; z0 /= n; }
            }
        }
        if (tt > 0) { out.ground.x -= static_cast<float>(xt / tt); out.ground.z -= static_cast<float>(zt / tt); }
    }
    Retarget map;
    Body source_body;
    Played from;
    const bool compared = source.clip != nullptr && source.avatar != nullptr;
    if (compared) {
        map = make_retarget(*source.avatar, *side.avatar);
        source_body = detail::make_body(*source.avatar);
        from = play(*source.clip, *source.avatar, 2);
    }
    for (const Contact& c : contacts) {
        const Limb* l = body.limb(c.limb, c.part == ContactPart::Palm);
        if (l == nullptr) continue;
        ContactCheck r;
        r.contact = c;
        r.low = 1e30f;
        r.high = -1e30f;
        const int on = c.on.empty() ? -1 : bone_named(*side.avatar, c.on);
        std::vector<Vec3> at;
        for (std::size_t k = 0; k < p.model.size(); ++k) {
            int lap = 0;
            if (!contact_at(c, p.time[k], &lap)) continue;
            const Vec3 model = part_point(*l, c.part, p.model[k]);
            r.low = std::min(r.low, model.y - body.floor);
            r.high = std::max(r.high, model.y - body.floor);
            if (on >= 0) { const Bone& b = p.model[k][static_cast<std::size_t>(on)]; at.push_back(qrotate(qconj(b.r), sub(model, b.t))); }
            else at.push_back(place(c, *l, k, lap));
        }
        for (std::size_t a = 0; a < at.size(); ++a) for (std::size_t b = a + 1; b < at.size(); ++b) r.slip = std::max(r.slip, length(sub(at[a], at[b])));
        if (at.empty()) r.low = r.high = 0;
        // a load keeps its size: the source's offset in the carrying bone's frame, turned into this rig's
        if (compared && on >= 0 && !at.empty()) {
            const Limb* sl = source_body.limb(c.limb, true);
            std::size_t pair = map.pairs.size();
            for (std::size_t i = 0; i < map.pairs.size(); ++i) if (map.pairs[i].second == on) pair = i;
            if (sl != nullptr && pair < map.pairs.size()) {
                Vec3 mean{};
                float n = 0;
                for (std::size_t k = 0; k < from.model.size(); ++k) {
                    if (!contact_at(c, from.time[k])) continue;
                    const Bone& b = from.model[k][static_cast<std::size_t>(map.pairs[pair].first)];
                    mean = add(mean, qrotate(qconj(b.r), sub(part_point(*sl, c.part, from.model[k]), b.t)));
                    n += 1;
                }
                const Vec3 want = qrotate(qconj(map.target_rest[pair]), qrotate(map.align, qrotate(map.source_rest[pair], mul(mean, n > 0 ? 1.0f / n : 0))));
                for (const Vec3& a : at) r.off = std::max(r.off, length(sub(a, want)));
                out.off = std::max(out.off, r.off);
            }
        }
        if (c.part != ContactPart::Palm) {
            out.slip = std::max(out.slip, r.slip);
            if (r.low < 0.1f * body.size) out.above = std::max(out.above, r.high);
        }
        out.contacts.push_back(std::move(r));
    }
    for (const Limb& l : body.limbs) {
        if (l.hand || p.model.empty()) continue;
        FootCheck foot{l.id, 1e30f, 1e30f, l.toes >= 0};
        for (std::size_t k = 0; k < p.model.size(); ++k) {
            const Pose& pose = p.model[k];
            const float ankle = pose[static_cast<std::size_t>(l.end)].t.y;
            const float sole = point_of(pose, l.end, l.ball).y;
            const float ball = l.toes >= 0 ? pose[static_cast<std::size_t>(l.toes)].t.y : sole;
            foot.ankle_low = std::min(foot.ankle_low, ankle - body.floor);
            foot.ball_low = std::min(foot.ball_low, ball - body.floor);
            const float low = std::min({ankle, ball, sole, point_of(pose, l.end, l.heel).y, point_of(pose, l.toes >= 0 ? l.toes : l.end, l.tip).y});
            if (body.floor - low > out.below) { out.below = body.floor - low; out.below_at = p.time[k]; }
        }
        out.feet.push_back(foot);
    }
    // each joint's turn against the joint above it that both rigs have, over the same time in both clips and round a loop's end
    const auto fastest = [](const Played& q, int bone, int above, float& when) {
        float best = 0;
        const auto rel = [&](std::size_t k) { const Pose& m = q.model[k]; return above >= 0 ? qmul(qconj(m[static_cast<std::size_t>(above)].r), m[static_cast<std::size_t>(bone)].r) : m[static_cast<std::size_t>(bone)].r; };
        const std::size_t last = q.model.size() - 1, over = std::clamp<std::size_t>(static_cast<std::size_t>(kTurnTime / std::max(q.step, 1e-6f) + 0.5f), 1, std::max<std::size_t>(last, 1));
        for (std::size_t k = 0; k < last && (q.loop || k + over <= last); ++k) {
            Quat then = rel(k + over <= last ? k + over : k + over - last);
            if (k + over > last && above < 0) then = qmul(q.lap.r, then);
            const float v = q.step > 0 ? qangle(qmul(qconj(rel(k)), then)) * kDegrees / (static_cast<float>(over) * q.step) : 0;
            if (v > best) { best = v; when = q.time[k]; }
        }
        return best;
    };
    const auto partner = [&](int bone) { for (const auto& [s, t] : map.pairs) if (t == bone) return s; return -1; };
    for (const auto& [slot, bone] : body.joints) {
        int above = -1;
        for (int b = side.avatar->skeleton.parents[static_cast<std::size_t>(bone)]; b >= 0 && above < 0; b = side.avatar->skeleton.parents[static_cast<std::size_t>(b)])
            for (const auto& [other, o] : body.joints) if (o == b && (!compared || partner(b) >= 0)) above = b;
        JointCheck j;
        j.slot = slot;
        j.turn = fastest(p, bone, above, j.at);
        if (compared && partner(bone) >= 0) {
            float when = 0;
            j.source = fastest(from, partner(bone), above >= 0 ? partner(above) : -1, when);
            const float share = j.turn / std::max(j.source, 30.0f);
            if (share > out.turn) { out.turn = share; out.turn_slot = slot; }
        }
        out.joints.push_back(std::move(j));
    }
    return out;
}

bool limb_from_name(std::string_view name, Contact& out) {
    const bool hand = name.starts_with("hand.");
    if (!hand && !name.starts_with("foot.")) return false;
    name.remove_prefix(5);
    for (const char* id : {"L", "R", "FL", "FR", "BL", "BR"}) if (name == id) { out.limb = id; out.part = hand ? ContactPart::Palm : ContactPart::Heel; return true; }
    return false;
}

Value contacts_to_json(const std::vector<Contact>& contacts) {
    Array out;
    for (const Contact& c : contacts) {
        Object o;
        o.emplace_back("limb", Value((c.part == ContactPart::Palm ? "hand." : "foot.") + c.limb));
        if (c.part != ContactPart::Palm) o.emplace_back("part", Value(c.part == ContactPart::Heel ? "heel" : "ball"));
        o.emplace_back("from", Value(static_cast<double>(c.from)));
        o.emplace_back("to", Value(static_cast<double>(c.to)));
        if (!c.on.empty()) o.emplace_back("on", Value(c.on));
        out.emplace_back(std::move(o));
    }
    return Value(std::move(out));
}

Value check_to_json(const ClipCheck& c) {
    const auto mm = [](float metres) { return Value(static_cast<double>(metres) * 1000.0); };
    const auto number = [](float v) { return Value(static_cast<double>(v)); };
    Array contacts, joints, feet;
    for (const FootCheck& f : c.feet)
        feet.emplace_back(Object{{"limb", Value(f.limb)}, {"ankle_low_mm", mm(f.ankle_low)}, {"ball_low_mm", mm(f.ball_low)}, {"mapped_ball", Value(f.mapped_ball)}});
    for (const ContactCheck& r : c.contacts) {
        Object o;
        o.emplace_back("contact", Value(contact_name(r.contact)));
        o.emplace_back("from", number(r.contact.from));
        o.emplace_back("to", number(r.contact.to));
        o.emplace_back("slip_mm", mm(r.slip));
        o.emplace_back("low_mm", mm(r.low));
        o.emplace_back("high_mm", mm(r.high));
        if (!r.contact.on.empty()) o.emplace_back("off_mm", mm(r.off));
        contacts.emplace_back(std::move(o));
    }
    for (const JointCheck& j : c.joints) {
        Object o;
        o.emplace_back("joint", Value(j.slot));
        o.emplace_back("degrees_per_second", number(j.turn));
        o.emplace_back("at", number(j.at));
        if (j.source > 0) o.emplace_back("source_degrees_per_second", number(j.source));
        joints.emplace_back(std::move(o));
    }
    Object o;
    o.emplace_back("slip_mm", mm(c.slip));
    o.emplace_back("below_floor_mm", mm(c.below));
    o.emplace_back("above_floor_mm", mm(c.above));
    o.emplace_back("grip_off_mm", mm(c.off));
    if (!c.turn_slot.empty()) { o.emplace_back("fastest_against_source", number(c.turn)); o.emplace_back("fastest_joint", Value(c.turn_slot)); }
    o.emplace_back("ground_speed", Value(Array{number(c.ground.x), number(c.ground.y), number(c.ground.z)}));
    o.emplace_back("contacts", Value(std::move(contacts)));
    o.emplace_back("joints", Value(std::move(joints)));
    o.emplace_back("feet", Value(std::move(feet)));
    return Value(std::move(o));
}

}  // namespace jage::animation

JAGE_FP_STRICT_END
