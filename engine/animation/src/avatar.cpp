#include "jage/animation/avatar.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <functional>
#include <map>

#include "limb.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/file_format.hpp"

namespace jage::animation {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;

std::string text(const Value* v) { return v != nullptr && v->type() == Type::String ? v->as_string() : std::string(); }
float num(const Value* v, float d) { return v != nullptr && v->is_number() ? static_cast<float>(v->as_double()) : d; }
Vec3 vec3(const Value* v, Vec3 d) { if (v == nullptr || v->type() != Type::Array || v->as_array().size() < 3) return d; const Array& a = v->as_array(); return {static_cast<float>(a[0].as_double()), static_cast<float>(a[1].as_double()), static_cast<float>(a[2].as_double())}; }
Quat quat(const Value* v) { if (v == nullptr || v->type() != Type::Array || v->as_array().size() < 4) return {}; const Array& a = v->as_array(); return qnormalize({static_cast<float>(a[0].as_double()), static_cast<float>(a[1].as_double()), static_cast<float>(a[2].as_double()), static_cast<float>(a[3].as_double())}); }
Value vjson(Vec3 v) { return Value(Array{Value(static_cast<double>(v.x)), Value(static_cast<double>(v.y)), Value(static_cast<double>(v.z))}); }
Value qjson(Quat q) { return Value(Array{Value(static_cast<double>(q.x)), Value(static_cast<double>(q.y)), Value(static_cast<double>(q.z)), Value(static_cast<double>(q.w))}); }

std::string lower(std::string_view s) { std::string o(s); for (char& c : o) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c))); return o; }

ProfileSlot slot(std::string n, std::string parent, std::string kind, Side side, Vec3 dir, bool required, std::vector<std::string> hints) {
    return ProfileSlot{std::move(n), std::move(parent), std::move(kind), side, dir, required, std::move(hints)};
}

std::vector<Profile> make_profiles() {
    std::vector<Profile> out;
    {
        Profile h;
        h.name = "humanoid";
        auto& s = h.slots;
        s.push_back(slot("Hips", "", "hips", Side::Centre, {0, 1, 0}, true, {"hip", "pelvis"}));
        s.push_back(slot("Spine", "Hips", "spine", Side::Centre, {0, 1, 0}, true, {"spine"}));
        s.push_back(slot("Chest", "Spine", "chest", Side::Centre, {0, 1, 0}, false, {"chest", "spine"}));
        s.push_back(slot("UpperChest", "Chest", "upper_chest", Side::Centre, {0, 1, 0}, false, {"chest", "spine"}));
        s.push_back(slot("Neck", "UpperChest", "neck", Side::Centre, {0, 1, 0}, false, {"neck"}));
        s.push_back(slot("Head", "Neck", "head", Side::Centre, {0, 1, 0}, true, {"head"}));
        s.push_back(slot("Jaw", "Head", "jaw", Side::Centre, {0, 0, 1}, false, {"jaw"}));
        for (const Side side : {Side::Left, Side::Right}) {
            const std::string p = side == Side::Left ? "Left" : "Right";
            const float x = side == Side::Left ? 1.0f : -1.0f;
            s.push_back(slot(p + "Eye", "Head", "eye", side, {0, 0, 1}, false, {"eye"}));
            s.push_back(slot(p + "UpperLeg", "Hips", "upper_leg", side, {0, -1, 0}, true, {"thigh", "upleg", "upperleg"}));
            s.push_back(slot(p + "LowerLeg", p + "UpperLeg", "lower_leg", side, {0, -1, 0}, true, {"shin", "calf", "knee", "leg"}));
            s.push_back(slot(p + "Foot", p + "LowerLeg", "foot", side, {0, 0, 1}, true, {"foot", "ankle"}));
            s.push_back(slot(p + "Toes", p + "Foot", "toes", side, {0, 0, 1}, false, {"toe", "ball"}));
            s.push_back(slot(p + "Shoulder", "UpperChest", "shoulder", side, {x, 0, 0}, false, {"clavicle", "shoulder", "collar"}));
            s.push_back(slot(p + "UpperArm", p + "Shoulder", "upper_arm", side, {x, 0, 0}, true, {"upperarm", "upper_arm", "arm", "shoulder"}));
            s.push_back(slot(p + "LowerArm", p + "UpperArm", "lower_arm", side, {x, 0, 0}, true, {"forearm", "lowerarm", "elbow"}));
            s.push_back(slot(p + "Hand", p + "LowerArm", "hand", side, {x, 0, 0}, true, {"hand", "wrist"}));
            for (const char* f : {"Thumb", "Index", "Middle", "Ring", "Little"}) {
                const std::string base = p + f;
                const std::string hint = lower(f);
                s.push_back(slot(base + "Proximal", p + "Hand", "finger", side, {x, 0, 0}, false, {hint}));
                s.push_back(slot(base + "Intermediate", base + "Proximal", "finger", side, {x, 0, 0}, false, {hint}));
                s.push_back(slot(base + "Distal", base + "Intermediate", "finger", side, {x, 0, 0}, false, {hint}));
            }
        }
        out.push_back(std::move(h));
    }
    {
        Profile r;
        r.name = "humanoid-24";
        auto& s = r.slots;
        s.push_back(slot("root", "", "root", Side::Centre, {0, 1, 0}, true, {"root"}));
        s.push_back(slot("pelvis", "root", "hips", Side::Centre, {0, 1, 0}, true, {"pelvis", "hip"}));
        s.push_back(slot("spine", "pelvis", "spine", Side::Centre, {0, 1, 0}, true, {"spine"}));
        s.push_back(slot("chest", "spine", "chest", Side::Centre, {0, 1, 0}, true, {"chest"}));
        s.push_back(slot("neck", "chest", "neck", Side::Centre, {0, 1, 0}, true, {"neck"}));
        s.push_back(slot("head", "neck", "head", Side::Centre, {0, 1, 0}, true, {"head"}));
        for (const Side side : {Side::Left, Side::Right}) {
            const std::string x = side == Side::Left ? ".L" : ".R";
            const float dx = side == Side::Left ? 1.0f : -1.0f;
            s.push_back(slot("upper_arm" + x, "chest", "upper_arm", side, {dx, 0, 0}, true, {"upper_arm", "arm"}));
            s.push_back(slot("forearm" + x, "upper_arm" + x, "lower_arm", side, {dx, 0, 0}, true, {"forearm"}));
            s.push_back(slot("hand" + x, "forearm" + x, "hand", side, {dx, 0, 0}, true, {"hand"}));
            s.push_back(slot("socket_hand" + x, "hand" + x, "socket", side, {0, 1, 0}, false, {"socket"}));
            s.push_back(slot("thigh" + x, "pelvis", "upper_leg", side, {0, -1, 0}, true, {"thigh"}));
            s.push_back(slot("shin" + x, "thigh" + x, "lower_leg", side, {0, -1, 0}, true, {"shin"}));
            s.push_back(slot("foot" + x, "shin" + x, "foot", side, {0, 0, 1}, true, {"foot"}));
            s.push_back(slot("CTRL_foot" + x, "root", "control", side, {0, 0, 1}, false, {"ctrl_foot"}));
            s.push_back(slot("CTRL_knee" + x, "root", "control", side, {0, 1, 0}, false, {"ctrl_knee"}));
        }
        out.push_back(std::move(r));
    }
    {
        Profile q;
        q.name = "quadruped";
        auto& s = q.slots;
        s.push_back(slot("Hips", "", "hips", Side::Centre, {0, 0, 1}, true, {"hip", "pelvis"}));
        s.push_back(slot("Spine", "Hips", "spine", Side::Centre, {0, 0, 1}, true, {"spine"}));
        s.push_back(slot("Chest", "Spine", "chest", Side::Centre, {0, 0, 1}, false, {"chest", "spine"}));
        s.push_back(slot("Neck", "Chest", "neck", Side::Centre, {0, 1, 1}, false, {"neck"}));
        s.push_back(slot("Head", "Neck", "head", Side::Centre, {0, 0, 1}, true, {"head"}));
        s.push_back(slot("Tail", "Hips", "tail", Side::Centre, {0, 0, -1}, false, {"tail"}));
        for (const Side side : {Side::Left, Side::Right}) {
            const std::string p = side == Side::Left ? "Left" : "Right";
            for (const char* end : {"Front", "Back"}) {
                const std::string base = std::string(end) + p;
                const std::string parent = std::string(end) == "Front" ? "Chest" : "Hips";
                s.push_back(slot(base + "UpperLeg", parent, "upper_leg", side, {0, -1, 0}, true, {"upper", "thigh", "leg"}));
                s.push_back(slot(base + "LowerLeg", base + "UpperLeg", "lower_leg", side, {0, -1, 0}, true, {"lower", "shin", "leg"}));
                s.push_back(slot(base + "Foot", base + "LowerLeg", "foot", side, {0, 0, 1}, true, {"foot", "paw", "hoof"}));
            }
        }
        out.push_back(std::move(q));
    }
    return out;
}

const std::vector<Profile>& profiles() { static const std::vector<Profile> p = make_profiles(); return p; }

// name tokens that say a side: ".L", "_l", "Left", " L", "L_" and the like
Side side_by_name(std::string_view name) {
    const std::string n = lower(name);
    auto has = [&](std::string_view t) { return n.find(t) != std::string::npos; };
    if (has("left")) return Side::Left;
    if (has("right")) return Side::Right;
    auto token = [&](char c) {
        for (std::size_t i = 0; i < n.size(); ++i) {
            if (n[i] != c) continue;
            const bool before = i == 0 || !std::isalpha(static_cast<unsigned char>(n[i - 1]));
            const bool after = i + 1 == n.size() || !std::isalpha(static_cast<unsigned char>(n[i + 1]));
            if (before && after) return true;
        }
        return false;
    };
    if (token('l')) return Side::Left;
    if (token('r')) return Side::Right;
    return Side::Centre;
}

using detail::limb_child;
using detail::roll_about;

struct Topology {
    const Skeleton& rig;
    Pose model;
    std::vector<std::vector<int>> children;
    std::vector<int> size;  // bones in the subtree
    explicit Topology(const Skeleton& s) : rig(s) {
        s.to_model(s.rest, model);
        children.resize(s.size());
        size.assign(s.size(), 1);
        for (std::size_t i = 0; i < s.size(); ++i) if (s.parents[i] >= 0) children[static_cast<std::size_t>(s.parents[i])].push_back(static_cast<int>(i));
        for (std::size_t i = s.size(); i-- > 0;) if (s.parents[i] >= 0) size[static_cast<std::size_t>(s.parents[i])] += size[i];
    }
    [[nodiscard]] Vec3 pos(int b) const { return model[static_cast<std::size_t>(b)].t; }
    // the farthest any bone of b's subtree lies from `from`, and the farthest it reaches along from -> to (1 at to)
    [[nodiscard]] float reach(int b, int from) const {
        float r = 0;
        std::vector<int> stack{b};
        while (!stack.empty()) { const int k = stack.back(); stack.pop_back(); r = std::max(r, length(sub(pos(k), pos(from)))); for (const int c : children[static_cast<std::size_t>(k)]) stack.push_back(c); }
        return r;
    }
    [[nodiscard]] float along(int b, int from, int to) const {
        const Vec3 axis = sub(pos(to), pos(from));
        const float len2 = dot(axis, axis);
        if (len2 < 1e-10f) return 1e30f;
        float f = -1e30f;
        std::vector<int> stack{b};
        while (!stack.empty()) { const int k = stack.back(); stack.pop_back(); f = std::max(f, dot(sub(pos(k), pos(from)), axis) / len2); for (const int c : children[static_cast<std::size_t>(k)]) stack.push_back(c); }
        return f;
    }
    // the limb's continuation: the child whose subtree reaches farthest, the bigger one on a tie
    [[nodiscard]] int next(int b) const {
        int best = -1;
        float far = -1;
        for (const int k : children[static_cast<std::size_t>(b)]) {
            const float r = reach(k, b);
            if (best < 0 || r > far + 1e-5f || (r > far - 1e-5f && size[static_cast<std::size_t>(k)] > size[static_cast<std::size_t>(best)])) { best = k; far = r; }
        }
        return best;
    }
    // a twist or roll helper: named twist, or a leaf (or leaf and end bone) on the segment from its parent to the limb's next bone
    [[nodiscard]] bool helper(int b) const {
        if (lower(rig.names[static_cast<std::size_t>(b)]).find("twist") != std::string::npos) return true;
        const int p = rig.parents[static_cast<std::size_t>(b)];
        if (p < 0 || size[static_cast<std::size_t>(b)] > 2) return false;
        const int n = next(p);
        if (n < 0 || n == b) return false;
        const Vec3 axis = sub(pos(n), pos(p)), off = sub(pos(b), pos(p));
        const float len2 = dot(axis, axis);
        if (len2 < 1e-10f) return false;
        const float f = dot(off, axis) / len2;
        return f > 0.02f && f < 0.98f && length(sub(off, mul(axis, f))) < 0.1f * std::sqrt(len2);
    }
    // a limb branching at b: a child other than b's continuation counts only when it reaches past the continuation's joint
    [[nodiscard]] bool branches_beyond(int d, int b) const {
        const int n = next(b);
        return d == n || (n >= 0 && along(d, b, n) > 1.02f);
    }
    // the chain down the limb's continuation from its first bone
    [[nodiscard]] std::vector<int> chain(int b) const {
        std::vector<int> c;
        while (b >= 0) { c.push_back(b); b = next(b); }
        return c;
    }
};

std::vector<std::string> name_words(std::string_view name, Side& side);
std::size_t hint_match(const std::vector<std::string>& words, std::string_view hint);

// Resolve names only within a limb already identified by its place on the body.
struct MainChain {
    const Topology& topo;
    const Profile& profile;
    std::map<int, int> alternate;
    std::vector<std::vector<std::string>> words;
    explicit MainChain(const Topology& t, const Profile& p) : topo(t), profile(p) {
        for (const auto& name : t.rig.names) {
            Side side{};
            words.push_back(name_words(name, side));
        }
    }
    bool helper(int b) const {
        const auto& w = words[static_cast<std::size_t>(b)];
        for (const auto& part : w)
            if (part.ends_with("twist") || part == "roll" || part == "helper" || part == "corrective" || part == "socket" || part == "ik") return true;
        return false;
    }
    bool matches(int b, std::string_view kind) const {
        const auto& w = words[static_cast<std::size_t>(b)];
        if (helper(b)) return false;
        for (const auto& part : w)
            if (part == "end" || part == "tip" || part == "top" || part == "nub" || part == "point" || part == "inner" || part == "outer" || part == "fwd" || part == "bck") return false;
        for (const auto& slot : profile.slots) if (slot.kind == kind) {
            for (const auto& hint : slot.hints) if (hint_match(w, hint) != 0) return true;
            break;
        }
        return false;
    }
    // A named joint may be on a shorter branch than a cuff or other attachment.
    int named(int root, std::string_view kind) {
        int best = -1, second = -1;
        std::vector<int> stack{root};
        while (!stack.empty()) {
            const int b = stack.back();
            stack.pop_back();
            const Vec3 offset = sub(topo.pos(b), topo.pos(root));
            const bool at_ankle = kind == "toes" && offset.x * offset.x + offset.z * offset.z < 1e-10f;
            if (!at_ankle && matches(b, kind)) {
                if (best < 0 || topo.size[static_cast<std::size_t>(b)] > topo.size[static_cast<std::size_t>(best)]) {
                    second = best;
                    best = b;
                } else if (second < 0 || topo.size[static_cast<std::size_t>(b)] > topo.size[static_cast<std::size_t>(second)]) second = b;
                continue;
            }
            const auto& children = topo.children[static_cast<std::size_t>(b)];
            stack.insert(stack.end(), children.rbegin(), children.rend());
        }
        if (second >= 0 && topo.size[static_cast<std::size_t>(best)] == topo.size[static_cast<std::size_t>(second)]) alternate[best] = second;
        return best;
    }
    std::vector<int> path(int root, int end) const {
        std::vector<int> chain;
        if (end < 0) chain = topo.chain(root);
        else {
            for (int b = end; b >= 0; b = topo.rig.parents[static_cast<std::size_t>(b)]) {
                chain.push_back(b);
                if (b == root) break;
            }
            std::reverse(chain.begin(), chain.end());
        }
        std::erase_if(chain, [&](int b) { return helper(b); });
        return chain;
    }
    bool on_line(int a, int b, int c) const {
        const Vec3 ab = sub(topo.pos(b), topo.pos(a)), bc = sub(topo.pos(c), topo.pos(b));
        return dot(ab, bc) > 0 && length(cross(ab, bc)) < 0.05f * dot(ab, bc);
    }
    // The knee or elbow splits the span into two bones of similar length.
    int middle(const std::vector<int>& chain, std::size_t first, std::size_t last, std::string_view kind) {
        int best = -1, second = -1;
        float cost = 2, next = 2;
        for (std::size_t i = first + 1; i < last; ++i) {
            const int b = chain[i];
            if (matches(b, kind)) return b;
            const float a = length(sub(topo.pos(b), topo.pos(chain[first]))), c = length(sub(topo.pos(b), topo.pos(chain[last])));
            const float diff = std::abs(a - c) / std::max(a + c, 1e-6f);
            if (diff < cost) { second = best; next = cost; best = b; cost = diff; }
            else if (diff < next) { second = b; next = diff; }
        }
        if (second >= 0 && next - cost < 0.05f) alternate[best] = second;
        return best;
    }
};

}  // namespace

int Profile::slot(std::string_view n) const noexcept {
    for (std::size_t i = 0; i < slots.size(); ++i) if (slots[i].name == n) return static_cast<int>(i);
    return -1;
}

const Profile* builtin_profile(std::string_view name) noexcept {
    for (const Profile& p : profiles()) if (p.name == name) return &p;
    return nullptr;
}
std::span<const Profile> builtin_profiles() noexcept { return profiles(); }

bool profile_from_json(const Value& v, Profile& out, std::string& error) {
    if (v.type() != Type::Object || text(v.find("format")) != "jage-skeleton-profile") { error = "not a jage-skeleton-profile document"; return false; }
    if (core::newer_format(v, "jage-skeleton-profile", error)) return false;
    out = Profile{};
    out.name = text(v.find("name"));
    if (const Value* ss = v.find("slots"); ss != nullptr && ss->type() == Type::Array) for (const Value& s : ss->as_array()) {
        ProfileSlot ps;
        ps.name = text(s.find("name"));
        ps.parent = text(s.find("parent"));
        ps.kind = text(s.find("kind"));
        const std::string side = text(s.find("side"));
        ps.side = side == "Left" ? Side::Left : side == "Right" ? Side::Right : Side::Centre;
        ps.direction = vec3(s.find("direction"), {0, 1, 0});
        ps.required = s.find("required") != nullptr && s.find("required")->type() == Type::Bool && s.find("required")->as_bool();
        if (const Value* hs = s.find("hints"); hs != nullptr && hs->type() == Type::Array) for (const Value& h : hs->as_array()) ps.hints.push_back(text(&h));
        out.slots.push_back(std::move(ps));
    }
    return true;
}

Value profile_to_json(const Profile& p) {
    Object o;
    o.emplace_back("format", Value("jage-skeleton-profile"));
    o.emplace_back("version", Value(1));
    o.emplace_back("name", Value(p.name));
    Array ss;
    for (const ProfileSlot& s : p.slots) {
        Object so;
        so.emplace_back("name", Value(s.name));
        so.emplace_back("parent", Value(s.parent));
        so.emplace_back("kind", Value(s.kind));
        so.emplace_back("side", Value(s.side == Side::Left ? "Left" : s.side == Side::Right ? "Right" : "Centre"));
        so.emplace_back("direction", vjson(s.direction));
        so.emplace_back("required", Value(s.required));
        Array hs;
        for (const std::string& h : s.hints) hs.emplace_back(h);
        so.emplace_back("hints", Value(std::move(hs)));
        ss.emplace_back(std::move(so));
    }
    o.emplace_back("slots", Value(std::move(ss)));
    return Value(std::move(o));
}

namespace {
Quat reflected(Quat q) noexcept { return {q.x, -q.y, -q.z, q.w}; }
Vec3 reflected(Vec3 v) noexcept { return {-v.x, v.y, v.z}; }
}  // namespace

Mirror make_mirror(const Avatar& avatar, const Skeleton& rig) {
    const auto n = rig.size();
    std::vector<int> partner(n);
    for (std::size_t b = 0; b < n; ++b) partner[b] = static_cast<int>(b);
    const Profile* profile = builtin_profile(avatar.profile);
    const auto side = [&](std::string_view slot) {
        const int i = profile != nullptr ? profile->slot(slot) : -1;
        if (i >= 0) return profile->slots[static_cast<std::size_t>(i)].side;
        return slot.find("Left") != std::string_view::npos ? Side::Left : slot.find("Right") != std::string_view::npos ? Side::Right : Side::Centre;
    };
    const auto bone = [&](std::string_view slot) {
        const int a = avatar.bone_of(slot);
        return a >= 0 ? rig.find(avatar.skeleton.names[static_cast<std::size_t>(a)]) : -1;
    };
    bool paired = false;
    for (const SlotBinding& sb : avatar.map) {
        const auto at = sb.slot.find("Left");
        if (at == std::string::npos || side(sb.slot) != Side::Left) continue;
        std::string other = sb.slot;
        other.replace(at, 4, "Right");
        const int l = bone(sb.slot), r = bone(other);
        if (side(other) != Side::Right || l < 0 || r < 0 || l == r) continue;
        partner[static_cast<std::size_t>(l)] = r;
        partner[static_cast<std::size_t>(r)] = l;
        paired = true;
    }
    Mirror mirror;
    if (!paired) return mirror;
    std::vector<bool> swapped(n, false);
    for (std::size_t b = 0; b < n; ++b) {
        const int p = rig.parents[b];
        const bool own = partner[b] != static_cast<int>(b);
        swapped[b] = own || (p >= 0 && swapped[static_cast<std::size_t>(p)]);
        if (!own && p >= 0 && swapped[static_cast<std::size_t>(p)]) partner[b] = -1;
    }
    Pose model;
    rig.to_model(rig.rest, model);
    mirror.correction.assign(n, Quat{});
    for (std::size_t b = 0; b < n; ++b)
        if (partner[b] >= 0) mirror.correction[b] = qmul(qconj(reflected(model[static_cast<std::size_t>(partner[b])].r)), model[b].r);
    mirror.partner = std::move(partner);
    return mirror;
}

void mirror_pose(const Mirror& mirror, const Skeleton& rig, const Pose& pose, Pose& out) {
    out.resize(pose.size());
    for (std::size_t b = 0; b < pose.size() && b < mirror.partner.size(); ++b) {
        const int q = mirror.partner[b];
        if (q < 0) { out[b] = pose[b]; continue; }
        const int p = rig.parents[b];
        const Quat undo = p >= 0 ? qconj(mirror.correction[static_cast<std::size_t>(p)]) : Quat{};
        const Bone& from = pose[static_cast<std::size_t>(q)];
        out[b].t = qrotate(undo, reflected(from.t));
        out[b].r = qnormalize(qmul(qmul(undo, reflected(from.r)), mirror.correction[b]));
        out[b].s = from.s;
    }
}

std::span<const std::string_view> body_parts() noexcept {
    static constexpr std::string_view kParts[] = {"hips", "spine", "head", "left_arm", "right_arm", "left_fingers", "right_fingers", "left_leg", "right_leg"};
    return kParts;
}
std::string_view body_part(const ProfileSlot& slot) noexcept {
    const std::string_view kind = slot.kind;
    const bool left = slot.side == Side::Left;
    if (kind == "hips" || kind == "tail") return "hips";
    if (kind == "spine" || kind == "chest" || kind == "upper_chest") return "spine";
    if (kind == "neck" || kind == "head" || kind == "jaw" || kind == "eye") return "head";
    if (kind == "finger") return left ? "left_fingers" : "right_fingers";
    if (kind == "shoulder" || kind == "upper_arm" || kind == "lower_arm" || kind == "hand" || kind == "socket" || (slot.side != Side::Centre && slot.name.starts_with("Front"))) return left ? "left_arm" : "right_arm";
    if (kind == "upper_leg" || kind == "lower_leg" || kind == "foot" || kind == "toes") return left ? "left_leg" : "right_leg";
    return {};
}
std::vector<float> body_weights(const Skeleton& skeleton, const Avatar& avatar, std::span<const std::string> parts) {
    std::vector<std::string_view> part(skeleton.size());
    std::vector<bool> own(skeleton.size(), false);
    if (const Profile* profile = builtin_profile(avatar.profile)) for (const SlotBinding& bound : avatar.map) {
        const int slot = profile->slot(bound.slot), bone = skeleton.find(bound.bone);
        if (slot < 0 || bone < 0) continue;
        part[static_cast<std::size_t>(bone)] = body_part(profile->slots[static_cast<std::size_t>(slot)]);
        own[static_cast<std::size_t>(bone)] = true;
    }
    std::vector<float> weights(skeleton.size(), 0.0f);
    for (std::size_t b = 0; b < skeleton.size(); ++b) {
        if (!own[b] && skeleton.parents[b] >= 0) part[b] = part[static_cast<std::size_t>(skeleton.parents[b])];
        if (!part[b].empty() && std::ranges::find(parts, part[b]) != parts.end()) weights[b] = 1;
    }
    return weights;
}

int Avatar::bone_of(std::string_view slot) const noexcept {
    for (const SlotBinding& b : map) if (b.slot == slot) return skeleton.find(b.bone);
    return -1;
}

bool avatar_from_json(const Value& v, Avatar& out, std::string& error) {
    if (v.type() != Type::Object || text(v.find("format")) != "jage-avatar") { error = "not a jage-avatar document"; return false; }
    if (core::newer_format(v, "jage-avatar", error)) return false;
    out = Avatar{};
    out.name = text(v.find("name"));
    out.profile = text(v.find("profile"));
    if (const Profile* p = builtin_profile(out.profile); p != nullptr) out.profile = p->name;
    out.height = num(v.find("height"), 0);
    if (const Value* bs = v.find("bones"); bs != nullptr && bs->type() == Type::Array) for (const Value& b : bs->as_array()) {
        out.skeleton.names.push_back(text(b.find("name")));
        const auto* field = b.find("parent");
        const double parent = field && field->is_number() ? field->as_double() : -1;
        if ((field && !field->is_number()) || parent < -1 || parent != std::floor(parent) || parent >= static_cast<double>(out.skeleton.parents.size())) {
            error = "bone " + out.skeleton.names.back() + ": parent must be -1 or an earlier bone index";
            return false;
        }
        out.skeleton.parents.push_back(static_cast<int>(parent));
        out.skeleton.rest.push_back(Bone{vec3(b.find("t"), {}), quat(b.find("r")), vec3(b.find("s"), {1, 1, 1})});
    }
    if (const Value* ms = v.find("map"); ms != nullptr && ms->type() == Type::Array) for (const Value& m : ms->as_array())
        out.map.push_back(SlotBinding{text(m.find("slot")), text(m.find("bone")), m.find("locked") != nullptr && m.find("locked")->type() == Type::Bool && m.find("locked")->as_bool()});
    if (const Value* ts = v.find("twist"); ts != nullptr && ts->type() == Type::Array) for (const Value& t : ts->as_array())
        out.twists.push_back(TwistBinding{text(t.find("bone")), text(t.find("slot")), num(t.find("child"), 0), num(t.find("undo"), 0), t.find("locked") != nullptr && t.find("locked")->type() == Type::Bool && t.find("locked")->as_bool()});
    if (const Value* ps = v.find("skin"); ps != nullptr && ps->type() == Type::Array) for (const Value& p : ps->as_array()) out.skin.push_back(SkinPlace{text(p.find("place")), num(p.find("left"), 0), num(p.find("right"), 0), text(p.find("bone"))});
    if (const Value* is = v.find("issues"); is != nullptr && is->type() == Type::Array) for (const Value& i : is->as_array()) out.issues.push_back(text(&i));
    return true;
}

Value avatar_to_json(const Avatar& a) {
    Object o;
    o.emplace_back("format", Value("jage-avatar"));
    o.emplace_back("version", Value(1));
    o.emplace_back("name", Value(a.name));
    o.emplace_back("profile", Value(a.profile));
    o.emplace_back("height", Value(static_cast<double>(a.height)));
    Array bs;
    for (std::size_t i = 0; i < a.skeleton.size(); ++i) {
        Object b;
        b.emplace_back("name", Value(a.skeleton.names[i]));
        b.emplace_back("parent", Value(static_cast<std::int64_t>(a.skeleton.parents[i])));
        b.emplace_back("t", vjson(a.skeleton.rest[i].t));
        b.emplace_back("r", qjson(a.skeleton.rest[i].r));
        b.emplace_back("s", vjson(a.skeleton.rest[i].s));
        bs.emplace_back(std::move(b));
    }
    o.emplace_back("bones", Value(std::move(bs)));
    Array ms;
    for (const SlotBinding& b : a.map) { Object m; m.emplace_back("slot", Value(b.slot)); m.emplace_back("bone", Value(b.bone)); if (b.locked) m.emplace_back("locked", Value(true)); ms.emplace_back(std::move(m)); }
    o.emplace_back("map", Value(std::move(ms)));
    if (!a.twists.empty()) {
        Array ts;
        for (const TwistBinding& t : a.twists) {
            Object to{{"bone", Value(t.bone)}, {"slot", Value(t.slot)}, {"child", Value(static_cast<double>(t.child))}, {"undo", Value(static_cast<double>(t.undo))}};
            if (t.locked) to.emplace_back("locked", Value(true));
            ts.emplace_back(std::move(to));
        }
        o.emplace_back("twist", Value(std::move(ts)));
    }
    if (!a.skin.empty()) {
        Array ps;
        const auto metres = [](float m) { return Value(std::round(static_cast<double>(m) * 10000) / 10000); };
        for (const SkinPlace& p : a.skin) {
            Object one{{"place", Value(p.place)}, {"left", metres(p.left)}, {"right", metres(p.right)}};
            if (!p.bone.empty()) one.emplace_back("bone", Value(p.bone));
            ps.emplace_back(std::move(one));
        }
        o.emplace_back("skin", Value(std::move(ps)));
    }
    if (!a.issues.empty()) { Array is; for (const std::string& i : a.issues) is.emplace_back(i); o.emplace_back("issues", Value(std::move(is))); }
    return Value(std::move(o));
}

Avatar auto_map(const Skeleton& rig, const Profile& profile, const Avatar* keep) {
    Avatar out;
    out.profile = profile.name;
    out.skeleton = rig;
    if (rig.size() == 0) { out.issues.push_back("the rig has no bones"); return out; }
    const Topology topo(rig);
    MainChain main(topo, profile);
    std::map<std::string, int> found;  // slot -> bone
    auto put = [&](std::string_view slot_name, int bone) { if (bone >= 0 && profile.slot(slot_name) >= 0 && !found.contains(std::string(slot_name))) found[std::string(slot_name)] = bone; };
    // hips: the biggest bone with two branches reaching lowest (the legs) and one reaching above it (the spine)
    std::vector<float> sub_low(rig.size()), sub_high(rig.size());
    for (std::size_t i = 0; i < rig.size(); ++i) sub_low[i] = sub_high[i] = topo.pos(static_cast<int>(i)).y;
    for (std::size_t i = rig.size(); i-- > 0;) {
        const int p = rig.parents[i];
        if (p < 0) continue;
        sub_low[static_cast<std::size_t>(p)] = std::min(sub_low[static_cast<std::size_t>(p)], sub_low[i]);
        sub_high[static_cast<std::size_t>(p)] = std::max(sub_high[static_cast<std::size_t>(p)], sub_high[i]);
    }
    int hips = -1;
    std::vector<int> legs;
    int spine_root = -1;
    for (std::size_t i = 0; i < rig.size(); ++i) {
        std::vector<int> branches;
        for (const int c : topo.children[i]) if (topo.size[static_cast<std::size_t>(c)] >= 2) branches.push_back(c);
        if (branches.size() < 3) continue;
        std::stable_sort(branches.begin(), branches.end(), [&](int x, int y) { return sub_low[static_cast<std::size_t>(x)] < sub_low[static_cast<std::size_t>(y)]; });
        const float here = topo.pos(static_cast<int>(i)).y;
        if (sub_low[static_cast<std::size_t>(branches[1])] >= here) continue;
        int up = -1;
        for (std::size_t k = 2; k < branches.size(); ++k) if (up < 0 || sub_high[static_cast<std::size_t>(branches[k])] > sub_high[static_cast<std::size_t>(up)]) up = branches[k];
        if (up < 0 || sub_high[static_cast<std::size_t>(up)] <= here) continue;
        if (hips >= 0 && topo.size[i] <= topo.size[static_cast<std::size_t>(hips)]) continue;
        hips = static_cast<int>(i);
        legs.assign(branches.begin(), branches.begin() + 2);
        spine_root = up;
    }
    if (hips < 0) { out.issues.push_back("no hips: no bone has two limbs below it and a spine above it"); return out; }
    // the rig's facing from its feet (ankle to toe tips), so a rig stored turned or in an action pose still has a left and a right;
    // left = up x forward (+x for a rig facing +z)
    Vec3 forward{};
    for (const int l : legs) {
        const std::vector<int> c = topo.chain(l);
        if (c.size() >= 4) { const Vec3 d = sub(topo.pos(c.back()), topo.pos(c[2])); forward = add(forward, Vec3{d.x, 0, d.z}); }
    }
    if (length(forward) < 1e-4f) forward = {0, 0, 1};
    const Vec3 left_axis{forward.z, 0, -forward.x};
    // left and right by where each limb leaves the body along that axis (the hands may cross in an action pose), names
    // confirming or vetoing (both pairs voting)
    auto by_side = [&](std::vector<int> pair) {
        if (pair.size() < 2) return pair;
        auto lateral = [&](int b) { const Vec3 p = topo.pos(b); return p.x * left_axis.x + p.z * left_axis.z; };
        float a = lateral(pair[0]), b = lateral(pair[1]);
        if (std::abs(a - b) < 1e-3f) {
            // limbs that start at one point: one bone further down each
            const std::vector<int> ca = topo.chain(pair[0]), cb = topo.chain(pair[1]);
            if (ca.size() > 1 && cb.size() > 1) { a = lateral(ca[1]); b = lateral(cb[1]); }
        }
        if (a < b) std::swap(pair[0], pair[1]);
        return pair;
    };
    legs = by_side(legs);
    // the spine up to the bone where the arms branch beside the neck
    std::vector<int> spine;
    std::vector<int> arms;
    int neck_root = -1;
    for (int b = spine_root; b >= 0;) {
        spine.push_back(b);
        const std::vector<int>& kids = topo.children[static_cast<std::size_t>(b)];
        const Vec3 here = topo.pos(b), up = length(sub(here, topo.pos(hips))) > 1e-6f ? normalize(sub(here, topo.pos(hips))) : Vec3{0, 1, 0};
        // the neck continues the spine: its topmost bone lies most along the spine's direction, the higher one on a tie
        int cont = -1;
        float cont_cos = -2, cont_top = -1e30f, farthest = 0;
        for (const int c : kids) {
            farthest = std::max(farthest, topo.reach(c, b));
            int top = c;
            std::vector<int> stack{c};
            while (!stack.empty()) { const int k = stack.back(); stack.pop_back(); if (dot(sub(topo.pos(k), here), up) > dot(sub(topo.pos(top), here), up)) top = k; for (const int g : topo.children[static_cast<std::size_t>(k)]) stack.push_back(g); }
            const Vec3 d = sub(topo.pos(top), here);
            const float height = dot(d, up), aligned = length(d) > 1e-6f ? height / length(d) : -1.0f;
            if (cont < 0 || aligned > cont_cos + 0.02f || (aligned > cont_cos - 0.02f && height > cont_top)) { cont = c; cont_cos = aligned; cont_top = height; }
        }
        // the arms: two other children reaching at least half as far as the farthest one, each a chain of three bones or more
        std::vector<int> limbs;
        for (const int c : kids) if (c != cont && topo.reach(c, b) >= 0.5f * farthest && topo.chain(c).size() >= 3) limbs.push_back(c);
        if (cont >= 0 && limbs.size() >= 2) {
            neck_root = cont;
            std::stable_sort(limbs.begin(), limbs.end(), [&](int x, int y) { return topo.reach(x, b) > topo.reach(y, b); });
            limbs.resize(2);
            arms = limbs;
            break;
        }
        int next = -1;
        for (const int c : topo.children[static_cast<std::size_t>(b)]) if (next < 0 || topo.size[static_cast<std::size_t>(c)] > topo.size[static_cast<std::size_t>(next)]) next = c;
        b = next;
    }
    arms = by_side(arms);
    // a vote: when the names on the +x side say right on both pairs, the rig faces -z and the sides swap
    int veto = 0, confirm = 0;
    for (const auto* pair : {&legs, &arms}) {
        if (pair->size() < 2) continue;
        const Side a = side_by_name(rig.names[static_cast<std::size_t>((*pair)[0])]);
        if (a == Side::Right) ++veto; else if (a == Side::Left) ++confirm;
    }
    if (veto > confirm) { if (legs.size() == 2) std::swap(legs[0], legs[1]); if (arms.size() == 2) std::swap(arms[0], arms[1]); }
    // slots by kind
    auto slots_of = [&](std::string_view kind, Side side) {
        std::vector<std::string> s;
        for (const ProfileSlot& p : profile.slots) if (p.kind == kind && p.side == side) s.push_back(p.name);
        return s;
    };
    put(slots_of("hips", Side::Centre).empty() ? "" : slots_of("hips", Side::Centre).front(), hips);
    if (profile.slot("root") >= 0 && rig.parents[static_cast<std::size_t>(hips)] >= 0) put("root", rig.parents[static_cast<std::size_t>(hips)]);
    // spine bones: the profile's spine, chest and upper chest slots from the bottom, the last bone the topmost slot
    {
        std::vector<std::string> sl;
        for (const char* k : {"spine", "chest", "upper_chest"}) for (const std::string& s : slots_of(k, Side::Centre)) sl.push_back(s);
        if (!spine.empty() && !sl.empty()) {
            if (spine.size() >= sl.size()) { for (std::size_t i = 0; i + 1 < sl.size(); ++i) put(sl[i], spine[i]); put(sl.back(), spine.back()); }
            else for (std::size_t i = 0; i < spine.size(); ++i) put(sl[i], spine[i]);
        }
    }
    // neck and head
    if (neck_root >= 0) {
        const int named_head = main.named(neck_root, "head");
        const std::vector<int> nc = topo.chain(neck_root);
        const std::vector<std::string> neck = slots_of("neck", Side::Centre), head = slots_of("head", Side::Centre);
        // the head: the last bone with children of its own (eyes, jaw) or the chain's end
        int head_bone = nc.back();
        for (const int b : nc) {
            const auto& children = topo.children[static_cast<std::size_t>(b)];
            if (std::count_if(children.begin(), children.end(), [&](int d) { return !topo.helper(d) && !main.helper(d); }) >= 2) { head_bone = b; break; }
        }
        if (head_bone == nc.back() && nc.size() >= 2) {
            // a leaf end bone (a head tip, a jaw) leaves the head one above
            const std::string n = lower(rig.names[static_cast<std::size_t>(nc.back())]);
            if (n.find("end") != std::string::npos || n.find("top") != std::string::npos || n.find("nub") != std::string::npos || n.find("jaw") != std::string::npos) head_bone = nc[nc.size() - 2];
        }
        // a point helper at the head's own origin that carries the face (Biped: Bip01_Head over Point_Head) is no head: the bone above it is
        int face = head_bone;
        if (head_bone != nc.front()) {
            const int above = rig.parents[static_cast<std::size_t>(head_bone)];
            if (topo.children[static_cast<std::size_t>(above)].size() == 1 && length(sub(topo.pos(head_bone), topo.pos(above))) < 0.05f * length(sub(topo.pos(above), topo.pos(spine.back())))) head_bone = above;
        }
        if (named_head >= 0 && head_bone != named_head) face = head_bone = named_head;
        if (!head.empty()) put(head.front(), head_bone);
        if (!neck.empty() && head_bone != nc.front()) put(neck.front(), nc.front());
        for (const int c : topo.children[static_cast<std::size_t>(face)]) {
            const std::string n = lower(rig.names[static_cast<std::size_t>(c)]);
            const Side s = side_by_name(rig.names[static_cast<std::size_t>(c)]);
            if (n.find("eye") != std::string::npos && s != Side::Centre) { const auto e = slots_of("eye", s); if (!e.empty()) put(e.front(), c); }
            if (n.find("jaw") != std::string::npos) { const auto j = slots_of("jaw", Side::Centre); if (!j.empty()) put(j.front(), c); }
        }
    }
    // legs: upper, lower, foot, toes
    for (std::size_t k = 0; k < legs.size() && k < 2; ++k) {
        const Side side = k == 0 ? Side::Left : Side::Right;
        const int named_foot = main.named(legs[k], "foot");
        auto c = main.path(legs[k], named_foot);
        if (c.size() >= 3) {
            std::size_t ankle = named_foot >= 0 ? c.size() - 1 : 2;
            if (named_foot < 0 && c.size() > 4) {
                // The foot turns away from the long axis of the leg.
                float bend = 0;
                for (std::size_t i = 2; i + 1 < c.size(); ++i) {
                    const Vec3 down = sub(topo.pos(c[i]), topo.pos(c.front())), ahead = sub(topo.pos(c.back()), topo.pos(c[i]));
                    const float area = length(cross(down, ahead));
                    if (area > bend) { ankle = i; bend = area; }
                }
            }
            const int foot = c[ankle];
            const int knee = main.middle(c, 0, ankle, "lower_leg");
            c = {c.front(), knee, foot};
            const int toes = main.named(foot, "toes");
            const auto sole = main.path(foot, toes);
            for (std::size_t i = 1; i < sole.size(); ++i) {
                const int b = sole[i];
                const Vec3 offset = sub(topo.pos(b), topo.pos(foot));
                if (offset.x * offset.x + offset.z * offset.z < 1e-10f) continue;
                if (toes >= 0 && b != toes) continue;
                if (i + 2 < sole.size() && main.on_line(sole[i - 1], b, sole[i + 1])) continue;
                c.push_back(b);
                break;
            }
        }
        const char* kinds[] = {"upper_leg", "lower_leg", "foot", "toes"};
        for (std::size_t i = 0; i < 4 && i < c.size(); ++i) { const auto s = slots_of(kinds[i], side); if (!s.empty()) put(s.front(), c[i]); }
    }
    // arms: an optional shoulder, then upper arm, lower arm and the hand (the bone the fingers or sockets hang on)
    for (std::size_t k = 0; k < arms.size() && k < 2; ++k) {
        const Side side = k == 0 ? Side::Left : Side::Right;
        const int named_hand = main.named(arms[k], "hand");
        std::vector<int> c = main.path(arms[k], named_hand);
        // sockets ride on the hand, they are no arm segment
        std::erase_if(c, [&](int bone) { return lower(rig.names[static_cast<std::size_t>(bone)]).find("socket") != std::string::npos; });
        if (c.size() < 3) continue;
        // the hand: the first bone where fingers branch (two or more limbs below it), else the bone a socket rides on
        int hand_index = named_hand >= 0 ? static_cast<int>(c.size()) - 1 : -1;
        for (std::size_t i = 2; i < c.size() && hand_index < 0; ++i) {
            int digits_here = 0;
            const int next = topo.next(c[i]);
            for (const int d : topo.children[static_cast<std::size_t>(c[i])]) {
                if (main.helper(d) || topo.helper(d)) continue;
                const bool tips = next >= 0 && topo.size[static_cast<std::size_t>(next)] == 1 && topo.reach(d, c[i]) >= 0.75f * topo.reach(next, c[i]);
                if (tips || topo.branches_beyond(d, c[i])) ++digits_here;
            }
            if (digits_here >= 2) hand_index = static_cast<int>(i);
        }
        for (std::size_t i = 2; i < c.size() && hand_index < 0; ++i)
            for (const int d : topo.children[static_cast<std::size_t>(c[i])]) if (lower(rig.names[static_cast<std::size_t>(d)]).find("socket") != std::string::npos) { hand_index = static_cast<int>(i); break; }
        if (hand_index < 0) {
            // A short first segment without fingers or sockets suggests a clavicle.
            const float first = length(sub(topo.pos(c[1]), topo.pos(c[0])));
            const float second = length(sub(topo.pos(c[2]), topo.pos(c[1])));
            hand_index = c.size() > 4 ? static_cast<int>(c.size()) - 1 : c.size() == 4 && first < 0.6f * second ? 3 : 2;
        }
        const auto last = static_cast<std::size_t>(hand_index);
        const int hand = c[last];
        const bool short_first = length(sub(topo.pos(c[1]), topo.pos(c.front()))) < 0.3f * length(sub(topo.pos(hand), topo.pos(c.front())));
        std::size_t upper = last > 2 && (main.matches(c.front(), "shoulder") || short_first) ? 1 : 0;
        for (std::size_t i = 0; i + 2 <= last; ++i) {
            if (main.matches(c[i], "shoulder")) continue;
            if (main.matches(c[i], "upper_arm")) { upper = i; break; }
        }
        const auto arm_slot = [&](std::string_view kind, int bone) {
            const auto s = slots_of(kind, side);
            if (!s.empty()) put(s.front(), bone);
        };
        if (upper > 0) arm_slot("shoulder", c.front());
        arm_slot("upper_arm", c[upper]);
        arm_slot("lower_arm", main.middle(c, upper, last, "lower_arm"));
        arm_slot("hand", hand);
        // fingers and sockets below the hand: sockets by name, fingers by name hint, else by their order across the hand
        std::vector<int> digits;
        for (const int f : topo.children[static_cast<std::size_t>(hand)]) {
            const std::string n = lower(rig.names[static_cast<std::size_t>(f)]);
            if (n.find("socket") != std::string::npos) { const auto s = slots_of("socket", side); if (!s.empty()) put(s.front(), f); continue; }
            if (!topo.helper(f) && !main.helper(f)) digits.push_back(f);
        }
        // a metacarpal (UE5's index_metacarpal_l) leads its finger: the phalanges start below it
        auto phalanges = [&](int f) {
            std::vector<int> ch = topo.chain(f);
            const std::string n = lower(rig.names[static_cast<std::size_t>(f)]);
            if (ch.size() >= 2 && n.find("metacarpal") != std::string::npos) ch.erase(ch.begin());
            return ch;
        };
        std::vector<std::string> fs = slots_of("finger", side);
        if (fs.empty()) continue;
        std::vector<std::string> names{"thumb", "index", "middle", "ring", "little"};
        std::vector<int> left_over;
        for (const int f : digits) {
            const std::string n = lower(rig.names[static_cast<std::size_t>(f)]);
            bool placed = false;
            for (const std::string& fn : names) {
                if (n.find(fn) == std::string::npos && !(fn == "little" && n.find("pinky") != std::string::npos)) continue;
                const std::vector<int> ch = phalanges(f);
                const std::string base = (side == Side::Left ? "Left" : "Right") + std::string(1, static_cast<char>(std::toupper(fn[0]))) + fn.substr(1);
                const char* parts[] = {"Proximal", "Intermediate", "Distal"};
                for (std::size_t i = 0; i < 3 && i < ch.size(); ++i) put(base + parts[i], ch[i]);
                placed = true;
                break;
            }
            if (!placed) left_over.push_back(f);
        }
        for (const int f : left_over) {
            // the remaining digits fill the free finger slots in their order along the hand
            for (const std::string& fn : {std::string("middle"), std::string("ring"), std::string("little"), std::string("index")}) {
                const std::string base = (side == Side::Left ? "Left" : "Right") + std::string(1, static_cast<char>(std::toupper(fn[0]))) + fn.substr(1);
                if (found.contains(base + "Proximal") || profile.slot(base + "Proximal") < 0) continue;
                const std::vector<int> ch = phalanges(f);
                const char* parts[] = {"Proximal", "Intermediate", "Distal"};
                for (std::size_t i = 0; i < 3 && i < ch.size(); ++i) put(base + parts[i], ch[i]);
                break;
            }
        }
    }
    // controls and tails by name hints
    for (const ProfileSlot& ps : profile.slots) {
        if (found.contains(ps.name) || (ps.kind != "control" && ps.kind != "tail")) continue;
        for (std::size_t i = 0; i < rig.size(); ++i) {
            const std::string n = lower(rig.names[i]);
            bool hit = false;
            for (const std::string& h : ps.hints) hit = hit || n.find(lower(h)) != std::string::npos;
            if (hit && (ps.side == Side::Centre || side_by_name(rig.names[i]) == ps.side)) { put(ps.name, static_cast<int>(i)); break; }
        }
    }
    // locked slots of the earlier document win
    if (keep != nullptr) for (const SlotBinding& b : keep->map) if (b.locked && rig.find(b.bone) >= 0) found[b.slot] = rig.find(b.bone);
    for (const ProfileSlot& ps : profile.slots) {
        const auto it = found.find(ps.name);
        if (it == found.end()) { if (ps.required) out.issues.push_back("required slot " + ps.name + " has no bone"); continue; }
        bool locked = false;
        if (keep != nullptr) for (const SlotBinding& b : keep->map) if (b.slot == ps.name && b.locked) locked = true;
        out.map.push_back(SlotBinding{ps.name, rig.names[static_cast<std::size_t>(it->second)], locked});
        if (const auto alt = main.alternate.find(it->second); !locked && alt != main.alternate.end())
            out.issues.push_back("slot " + ps.name + ": doubtful, chose " + out.map.back().bone + ", second best " + rig.names[static_cast<std::size_t>(alt->second)] + ". Check and lock this slot.");
        // a name that contradicts the slot's side is a validation entry, never a remap
        const Side named = side_by_name(rig.names[static_cast<std::size_t>(it->second)]);
        if (ps.side != Side::Centre && named != Side::Centre && named != ps.side) out.issues.push_back("slot " + ps.name + ": bone " + rig.names[static_cast<std::size_t>(it->second)] + " is named for the other side");
    }
    // twist bones: helpers on an upper or lower limb's segment, below its bone or beside it under its parent, sharing the roll by their place along it
    struct Segment { const ProfileSlot* slot; int a, b; Vec3 axis; float len2; };
    std::vector<Segment> segments;
    std::vector<char> slot_bone(rig.size(), 0), twisted(rig.size(), 0);
    for (const auto& entry : found) slot_bone[static_cast<std::size_t>(entry.second)] = 1;
    for (const ProfileSlot& ps : profile.slots) {
        if (ps.kind != "upper_arm" && ps.kind != "lower_arm" && ps.kind != "upper_leg" && ps.kind != "lower_leg") continue;
        const int next = limb_child(profile, ps.name);
        const auto a = found.find(ps.name);
        const auto b = next >= 0 ? found.find(profile.slots[static_cast<std::size_t>(next)].name) : found.end();
        if (a == found.end() || b == found.end() || rig.parents[static_cast<std::size_t>(b->second)] != a->second) continue;
        const Vec3 axis = sub(topo.pos(b->second), topo.pos(a->second));
        segments.push_back(Segment{&ps, a->second, b->second, axis, std::max(1e-10f, dot(axis, axis))});
    }
    // a helper beside the limb bone lies on its segment (Biped: UpArmTwist under the clavicle, ForeTwist under the upper arm beside the forearm)
    std::map<int, std::size_t> beside;
    for (std::size_t s = 0; s < segments.size(); ++s) {
        const Segment& g = segments[s];
        const int up = rig.parents[static_cast<std::size_t>(g.a)];
        if (up < 0) continue;
        for (const int c : topo.children[static_cast<std::size_t>(up)]) {
            if (c == g.a || slot_bone[static_cast<std::size_t>(c)] != 0 || beside.contains(c) || !topo.helper(c)) continue;
            const Vec3 off = sub(topo.pos(c), topo.pos(g.a));
            const float f = dot(off, g.axis) / g.len2;
            if (f <= -0.02f || f >= 0.98f || length(sub(off, mul(g.axis, f))) >= 0.1f * std::sqrt(g.len2)) continue;
            // A helper at a shared endpoint can be the last one of the preceding segment.
            const auto& words = main.words[static_cast<std::size_t>(c)];
            const auto names = [&](std::string_view hint) { return hint_match(words, hint) != 0; };
            if (g.slot->kind == "lower_leg" && (names("thigh") || names("upperleg") || names("upleg"))) continue;
            if (g.slot->kind == "lower_arm" && (names("upperarm") || names("uparm"))) continue;
            beside[c] = s;
        }
    }
    auto end_bone = [](const std::string& name) { const std::string n = lower(name); return n.ends_with("_end") || n.ends_with(".end") || n.ends_with("nub"); };
    // a helper takes its place's shares, and so do the helpers chained below it
    std::function<void(int, const Segment&)> take = [&](int c, const Segment& g) {
        const float f = std::clamp(dot(sub(topo.pos(c), topo.pos(g.a)), g.axis) / g.len2, 0.0f, 1.0f);
        out.twists.push_back(TwistBinding{rig.names[static_cast<std::size_t>(c)], g.slot->name, f, 1.0f - f});
        twisted[static_cast<std::size_t>(c)] = 1;
        for (const int d : topo.children[static_cast<std::size_t>(c)]) if (slot_bone[static_cast<std::size_t>(d)] == 0 && twisted[static_cast<std::size_t>(d)] == 0 && !end_bone(rig.names[static_cast<std::size_t>(d)]) && topo.helper(d)) take(d, g);
    };
    for (std::size_t s = 0; s < segments.size(); ++s) {
        const Segment& g = segments[s];
        for (const int c : topo.children[static_cast<std::size_t>(g.a)]) if (c != g.b && slot_bone[static_cast<std::size_t>(c)] == 0 && twisted[static_cast<std::size_t>(c)] == 0 && !beside.contains(c) && topo.helper(c)) take(c, g);
        for (const auto& [c, owner] : beside) if (owner == s && twisted[static_cast<std::size_t>(c)] == 0) take(c, g);
    }
    // an earlier document's locked twist entries keep their shares, the others follow the rig
    if (keep != nullptr) for (const TwistBinding& k : keep->twists) {
        if (!k.locked || rig.find(k.bone) < 0) continue;
        bool kept = false;
        for (TwistBinding& t : out.twists) if (t.bone == k.bone) { t = k; kept = true; }
        if (!kept) out.twists.push_back(k);
    }
    // the height: hips above the lowest foot
    float lowest = topo.pos(hips).y;
    for (const int l : legs) lowest = std::min(lowest, topo.pos(topo.chain(l).back()).y);
    out.height = std::max(1e-3f, topo.pos(hips).y - lowest);
    return out;
}

Vec3 facing(const Avatar& a) {
    const Profile* p = builtin_profile(a.profile);
    int left = -1, right = -1;
    if (p != nullptr) for (const ProfileSlot& ps : p->slots) if (ps.kind == "upper_leg") (ps.side == Side::Left ? left : right) = a.bone_of(ps.name);
    if (left < 0 || right < 0) return {0, 0, 1};
    Pose model;
    a.skeleton.to_model(a.skeleton.rest, model);
    const Vec3 l = sub(model[static_cast<std::size_t>(left)].t, model[static_cast<std::size_t>(right)].t);
    const Vec3 f{-l.z, 0, l.x};  // left x up
    const float n = length(f);
    return n > 1e-6f ? mul(f, 1.0f / n) : Vec3{0, 0, 1};
}

namespace {
// a bone name's words, lower case: split at separators, case changes and digits; a side word (l, left, r, right) sets `side`
std::vector<std::string> name_words(std::string_view name, Side& side) {
    std::vector<std::string> words;
    std::string word;
    const auto flush = [&] { if (!word.empty()) words.push_back(std::move(word)); word.clear(); };
    const auto up = [](char c) { return std::isupper(static_cast<unsigned char>(c)) != 0; };
    const auto digit = [](char c) { return std::isdigit(static_cast<unsigned char>(c)) != 0; };
    for (std::size_t i = 0; i < name.size(); ++i) {
        const char c = name[i];
        if (!std::isalnum(static_cast<unsigned char>(c))) { flush(); continue; }
        if (!word.empty()) {
            const char p = name[i - 1];
            const bool camel = up(c) && !up(p) && !digit(p);
            const bool acronym = up(c) && up(p) && i + 1 < name.size() && std::islower(static_cast<unsigned char>(name[i + 1])) != 0;
            if (camel || acronym || digit(c) != digit(p)) flush();
        }
        word.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    flush();
    side = Side::Centre;
    std::erase_if(words, [&](const std::string& w) {
        if (w == "l" || w == "left") { side = Side::Left; return true; }
        if (w == "r" || w == "right") { side = Side::Right; return true; }
        return digit(w.front());
    });
    return words;
}
// a hint matches whole words in a row (a plural s allowed); "arm" and "leg" alone name no part of a limb
std::size_t hint_match(const std::vector<std::string>& words, std::string_view hint) {
    std::string h;
    for (const char c : hint) if (std::isalnum(static_cast<unsigned char>(c))) h.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    if (h.empty() || h == "arm" || h == "leg") return 0;
    for (std::size_t i = 0; i < words.size(); ++i) {
        std::string run;
        for (std::size_t k = i; k < words.size() && run.size() < h.size(); ++k) {
            run += words[k];
            if (run == h || run == h + "s") return h.size();
        }
    }
    return 0;
}
// the slot a bone's name says: of its side (a side word never names a centre slot), the one whose hint matches longest;
// -1 for none or a tie
int named_slot(const Profile& p, std::string_view bone) {
    Side side = Side::Centre;
    const std::vector<std::string> words = name_words(bone, side);
    int best = -1;
    std::size_t best_length = 0;
    bool tie = false;
    for (std::size_t i = 0; i < p.slots.size(); ++i) {
        const ProfileSlot& ps = p.slots[i];
        if (side != Side::Centre && ps.side != side) continue;
        for (const std::string& h : ps.hints) {
            const std::size_t m = hint_match(words, h);
            if (m == 0) continue;
            if (m > best_length) { best = static_cast<int>(i); best_length = m; tie = false; }
            else if (m == best_length && best != static_cast<int>(i)) tie = true;
        }
    }
    return tie ? -1 : best;
}
bool slot_above(const Profile& p, int above, int slot) {
    for (int s = p.slot(p.slots[static_cast<std::size_t>(slot)].parent); s >= 0; s = p.slot(p.slots[static_cast<std::size_t>(s)].parent)) if (s == above) return true;
    return false;
}
bool bone_below(const Skeleton& rig, int below, int bone) {
    for (int b = rig.parents[static_cast<std::size_t>(bone)]; b >= 0; b = rig.parents[static_cast<std::size_t>(b)]) if (b == below) return true;
    return false;
}
void finish(RigCheck& c, const Profile& profile) {
    c.ok = c.problems.empty();
    if (c.ok) { c.line = "Rig: " + profile.name + " ok (" + std::to_string(c.slots) + " slots)"; return; }
    c.line = "Rig: expected " + (profile.name == "humanoid" ? std::string("a humanoid skeleton such as the UE5 Mannequin") : "a " + profile.name + " skeleton");
    for (const std::string& p : c.problems) c.line += "; " + p;
}
}  // namespace

RigCheck check_rig(const Skeleton& rig, const Profile& profile, const Avatar* keep) {
    RigCheck c;
    const Avatar av = auto_map(rig, profile, keep);
    c.slots = av.map.size();
    c.hips = !av.map.empty();
    if (!c.hips) { c.problems = av.issues; finish(c, profile); return c; }
    const std::size_t n = profile.slots.size();
    std::vector<int> bound(n, -1);
    for (const SlotBinding& b : av.map) if (const int s = profile.slot(b.slot); s >= 0) bound[static_cast<std::size_t>(s)] = rig.find(b.bone);
    // a slot is held when the bone named for it sits one shift down, in a required slot below it
    std::vector<char> held(n, 0);
    for (std::size_t s = 0; s < n; ++s) {
        const int b = bound[s];
        if (b < 0 || !profile.slots[s].required) continue;
        if (const int t = named_slot(profile, rig.names[static_cast<std::size_t>(b)]); t >= 0 && t != static_cast<int>(s) && slot_above(profile, t, static_cast<int>(s))) held[static_cast<std::size_t>(t)] = 1;
    }
    std::vector<char> in_required(rig.size(), 0);
    for (std::size_t s = 0; s < n; ++s) if (bound[s] >= 0 && profile.slots[s].required) in_required[static_cast<std::size_t>(bound[s])] = 1;
    for (std::size_t s = 0; s < n; ++s) {
        const ProfileSlot& ps = profile.slots[s];
        if (!ps.required) continue;
        const int b = bound[s];
        if (b < 0) {
            int above = profile.slot(ps.parent);
            while (above >= 0 && bound[static_cast<std::size_t>(above)] < 0) above = profile.slot(profile.slots[static_cast<std::size_t>(above)].parent);
            c.problems.push_back("slot " + ps.name + " not found" + (above >= 0 ? " below " + rig.names[static_cast<std::size_t>(bound[static_cast<std::size_t>(above)])] : std::string()));
            continue;
        }
        const std::string& name = rig.names[static_cast<std::size_t>(b)];
        const int t = named_slot(profile, name);
        if (t < 0 || t == static_cast<int>(s)) continue;
        const std::string& other = profile.slots[static_cast<std::size_t>(t)].name;
        if (!slot_above(profile, t, static_cast<int>(s))) { c.problems.push_back("slot " + ps.name + ": bone " + name + " is named for " + other); continue; }
        // the chain sits one slot up: its last slot is missing, or its bone hangs below outside the required slots
        if (held[s]) continue;
        int real = -1;
        for (std::size_t i = 0; i < rig.size() && real < 0; ++i)
            if (!in_required[i] && bone_below(rig, b, static_cast<int>(i)) && named_slot(profile, rig.names[i]) == static_cast<int>(s)) real = static_cast<int>(i);
        c.problems.push_back(real < 0 ? "slot " + ps.name + " not found below " + name : "slot " + ps.name + ": the mapper took " + name + " (named for " + other + "), not " + rig.names[static_cast<std::size_t>(real)]);
    }
    // the mapper's other entries (a name for the other side); its missing slots are named above
    for (const std::string& i : av.issues) if (!i.starts_with("required slot ")) c.problems.push_back(i);
    finish(c, profile);
    return c;
}

RigCheck check_model_rig(const assets::Model& model, const Profile& profile) {
    Skeleton rig;
    std::vector<int> joints;
    std::string error;
    if (!model.skins.empty() && skeleton_from_model(model, 0, rig, joints, error)) return check_rig(rig, profile);
    RigCheck c;
    c.problems.push_back(model.skins.empty() ? "the model has no skin" : error);
    finish(c, profile);
    return c;
}

namespace {
// the import's rig line (chapter 10): the humanoid check, a body when it has hips, or the profile the import setting names
void import_rig_check(const assets::Model& model, std::string_view profile, assets::ModelRigReport& out) {
    const Profile* p = builtin_profile(profile.empty() ? std::string_view("humanoid") : profile);
    if (p == nullptr) {
        out = assets::ModelRigReport{false, true, "Rig: no skeleton profile " + std::string(profile) + "; set the import setting rig to auto, a profile of jage anim profiles or none"};
        return;
    }
    const RigCheck c = check_model_rig(model, *p);
    out.ok = c.ok;
    out.body = !profile.empty() || c.hips;
    out.line = c.line;
}
[[maybe_unused]] const bool kRigCheckRegistered = (assets::register_model_rig_check(&import_rig_check, kRigCheckVersion), true);

// Each limb bone's model rotation turned to its slot's T-pose direction, so an A-pose rig retargets like a T-pose one.
std::map<int, Quat> canonical_rest(const Avatar& a, const Pose& model) {
    std::map<int, Quat> out;
    const Profile* p = builtin_profile(a.profile);
    if (p == nullptr) return out;
    const Quat face = qfrom_to(Vec3{0, 0, 1}, facing(a));
    std::map<std::string, Quat> turn;  // slot -> correction
    // how a neck and a spine lean is the body's build: only a trunk that lies or hangs far off its direction is turned, as one piece
    const auto of_trunk = [](std::string_view kind) { return kind == "hips" || kind == "spine" || kind == "chest" || kind == "upper_chest" || kind == "neck" || kind == "head"; };
    int low = -1, high = -1;
    Vec3 along{0, 1, 0};
    for (const ProfileSlot& ps : p->slots) {
        const int b = a.bone_of(ps.name);
        if (b < 0 || !of_trunk(ps.kind)) continue;
        if (ps.kind == "hips") { low = b; along = qrotate(face, ps.direction); }
        else if (ps.kind != "head" || high < 0) high = b;
    }
    Quat stood{};
    if (low >= 0 && high >= 0) {
        const Vec3 line = sub(model[static_cast<std::size_t>(high)].t, model[static_cast<std::size_t>(low)].t);
        if (length(line) > 1e-5f && dot(normalize(line), normalize(along)) < 0.7f) stood = qfrom_to(line, along);
    }
    for (const ProfileSlot& ps : p->slots) {
        const int b = a.bone_of(ps.name);
        if (b < 0) continue;
        Vec3 d{};
        if (ps.kind == "hand") {
            if (const int lower_arm = a.bone_of(ps.parent); lower_arm >= 0) d = sub(model[static_cast<std::size_t>(b)].t, model[static_cast<std::size_t>(lower_arm)].t);
        } else if (!of_trunk(ps.kind) && ps.kind != "root" && ps.kind != "control" && ps.kind != "socket" && ps.kind != "finger" && ps.kind != "eye" && ps.kind != "jaw") {
            for (const ProfileSlot& c : p->slots) {
                if (c.parent != ps.name || c.kind == "socket" || c.kind == "control" || c.kind == "eye" || c.kind == "jaw" || c.kind == "finger") continue;
                if (const int cb = a.bone_of(c.name); cb >= 0) { d = sub(model[static_cast<std::size_t>(cb)].t, model[static_cast<std::size_t>(b)].t); break; }
            }
        }
        Quat corr{};
        if (of_trunk(ps.kind)) corr = stood;
        else if (length(d) > 1e-5f) corr = qfrom_to(d, qrotate(face, ps.direction));
        else if (const auto it = turn.find(ps.parent); it != turn.end()) corr = it->second;
        turn[ps.name] = corr;
        out[b] = qnormalize(qmul(corr, model[static_cast<std::size_t>(b)].r));
    }
    return out;
}

// Metres the feet sink when every bone turns to its canonical rest and the hips stay where they are, the mean of the legs at the hips.
bool feet_sink(const Avatar& a, const Pose& model, const std::map<int, Quat>& canon, float& sink) {
    const Profile* p = builtin_profile(a.profile);
    float sum = 0;
    int legs = 0;
    if (p != nullptr) for (const ProfileSlot& foot : p->slots) {
        if (foot.kind != "foot") continue;
        float sinks = 0;
        int below = a.bone_of(foot.name);
        const ProfileSlot* ps = &foot;
        while (below >= 0 && ps->kind != "hips") {
            const int up = p->slot(ps->parent), bone = up >= 0 ? a.bone_of(ps->parent) : -1;
            const auto it = canon.find(bone);
            if (it == canon.end()) { below = -1; break; }
            ps = &p->slots[static_cast<std::size_t>(up)];
            if (ps->kind != "hips" && ps->kind != "upper_leg" && ps->kind != "lower_leg") { below = -1; break; }
            const Bone& from = model[static_cast<std::size_t>(bone)];
            const Vec3 line = sub(model[static_cast<std::size_t>(below)].t, from.t);
            sinks += line.y - qrotate(qmul(it->second, qconj(from.r)), line).y;
            below = bone;
        }
        if (below >= 0) sum += sinks, ++legs;
    }
    sink = legs > 0 ? sum / static_cast<float>(legs) : 0;
    return legs > 0;
}
}  // namespace

using detail::segment;

Retarget make_retarget(const Avatar& source, const Avatar& target) {
    Retarget r;
    r.align = qfrom_to(facing(source), facing(target));
    Pose src_model, dst_model;
    source.skeleton.to_model(source.skeleton.rest, src_model);
    target.skeleton.to_model(target.skeleton.rest, dst_model);
    // a target slot's source bone: the slot of the same name, else (another profile) the source slot of the same kind and side
    const Profile* sp = builtin_profile(source.profile);
    const Profile* tp = builtin_profile(target.profile);
    auto source_bone = [&](const std::string& slot_name) {
        if (const int s = source.bone_of(slot_name); s >= 0) return s;
        const int ti = tp != nullptr ? tp->slot(slot_name) : -1;
        if (ti < 0 || sp == nullptr) return -1;
        const ProfileSlot& want = tp->slots[static_cast<std::size_t>(ti)];
        if (want.kind == "finger" || want.kind == "control") return -1;
        for (const ProfileSlot& ps : sp->slots) if (ps.kind == want.kind && ps.side == want.side) if (const int s = source.bone_of(ps.name); s >= 0) return s;
        return -1;
    };
    std::vector<std::pair<int, int>> pairs;
    for (const SlotBinding& b : target.map) {
        const int t = target.skeleton.find(b.bone);
        const int s = source_bone(b.slot);
        if (t < 0) continue;
        if (s < 0) { r.issues.push_back("slot " + b.slot + ": the source has no bone, " + b.bone + " follows its parent"); continue; }
        pairs.emplace_back(s, t);
    }
    std::stable_sort(pairs.begin(), pairs.end(), [](const auto& a, const auto& b) { return a.second < b.second; });
    const std::map<int, Quat> src_canon = canonical_rest(source, src_model), dst_canon = canonical_rest(target, dst_model);
    for (const auto& [s, t] : pairs) {
        r.pairs.emplace_back(s, t);
        const auto si = src_canon.find(s);
        const auto ti = dst_canon.find(t);
        r.source_rest.push_back(si != src_canon.end() ? si->second : src_model[static_cast<std::size_t>(s)].r);
        r.target_rest.push_back(ti != dst_canon.end() ? ti->second : dst_model[static_cast<std::size_t>(t)].r);
    }
    auto hips_of = [](const Avatar& a, const Profile* p) {
        if (p != nullptr) for (const ProfileSlot& ps : p->slots) if (ps.kind == "hips") return a.bone_of(ps.name);
        return a.bone_of("Hips");
    };
    r.source_hips = hips_of(source, sp);
    r.target_hips = hips_of(target, tp);
    if (r.source_hips >= 0) r.source_hips_rest = src_model[static_cast<std::size_t>(r.source_hips)].t;
    if (r.target_hips >= 0) r.target_hips_rest = dst_model[static_cast<std::size_t>(r.target_hips)].t;
    r.scale = source.height > 1e-4f && target.height > 1e-4f ? target.height / source.height : 1.0f;
    // the legs hang straight where the rest spreads them: the hips stand higher by it, so a foot on the source's ground is on the target's
    if (float from = 0, to = 0; feet_sink(source, src_model, src_canon, from) && feet_sink(target, dst_model, dst_canon, to)) r.target_hips_rest.y += to - from * r.scale;
    const std::vector<int>& parents = target.skeleton.parents;
    auto inside = [&](int bone, int above) {
        for (int p = parents[static_cast<std::size_t>(bone)]; p >= 0; p = parents[static_cast<std::size_t>(p)]) if (p == above) return true;
        return false;
    };
    if (tp != nullptr) for (const TwistBinding& tw : target.twists) {
        const int next = tw.slot == "Neck" ? tp->slot("Head") : limb_child(*tp, tw.slot);
        const int bone = target.skeleton.find(tw.bone), a = target.bone_of(tw.slot), b = next >= 0 ? target.bone_of(tp->slots[static_cast<std::size_t>(next)].name) : -1;
        const int up = a >= 0 ? parents[static_cast<std::size_t>(a)] : -1;
        if (bone < 0 || a < 0 || b < 0 || !inside(b, a) || !(inside(bone, a) || (up >= 0 && inside(bone, up)))) { r.issues.push_back("twist bone " + tw.bone + ": not below the " + tw.slot + " bone or beside it, or the next slot bone is not below it, it keeps its rest"); continue; }
        bool slot_bone = false;
        for (const auto& [s, t] : r.pairs) slot_bone = slot_bone || t == bone || inside(t, bone);
        if (slot_bone || length(segment(target.skeleton, target.skeleton.rest, a, b).t) < 1e-6f) { r.issues.push_back("twist bone " + tw.bone + ": a mapped slot, carrying one, or on a segment of no length, it is not twisted"); continue; }
        r.twists.push_back(Retarget::Twist{bone, a, b, tw.child, tw.undo, qmul(qconj(dst_model[static_cast<std::size_t>(a)].r), dst_model[static_cast<std::size_t>(bone)].r)});
    }
    // a twist bone below another one is set after it
    std::vector<Retarget::Twist> ordered;
    std::vector<char> done(r.twists.size(), 0);
    while (ordered.size() < r.twists.size()) {
        for (std::size_t i = 0; i < r.twists.size(); ++i) {
            if (done[i] != 0) continue;
            bool waits = false;
            for (std::size_t k = 0; k < r.twists.size(); ++k) waits = waits || (k != i && done[k] == 0 && inside(r.twists[i].bone, r.twists[k].bone));
            if (!waits) { done[i] = 1; ordered.push_back(r.twists[i]); }
        }
    }
    r.twists = std::move(ordered);
    return r;
}

Retarget detail::clip_retarget(const Clip& clip, const Avatar& source, const Avatar& target) {
    Retarget r = make_retarget(source, target);
    if (r.twists.empty() || source.twists.empty()) return r;
    const auto& rig = source.skeleton;
    Pose rest;
    rig.to_model(rig.rest, rest);
    const auto from = [&](int bone) {
        for (const auto& pair : r.pairs) if (pair.second == bone) return pair.first;
        return -1;
    };
    for (auto& tw : r.twists) {
        if (tw.child == 0 && tw.undo == 0) continue;
        const int a = from(tw.slot_bone), b = from(tw.child_bone);
        if (a < 0 || b < 0) continue;
        const Vec3 axis = sub(rest[static_cast<std::size_t>(b)].t, rest[static_cast<std::size_t>(a)].t);
        if (length(axis) < 1e-6f) continue;
        const auto& name = target.skeleton.names[static_cast<std::size_t>(tw.bone)];
        for (const auto& helper : source.twists) {
            if (source.bone_of(helper.slot) != a || (helper.bone != name && std::abs(helper.child - tw.child) > 1e-4f)) continue;
            const int bone = rig.find(helper.bone);
            if (bone < 0 || std::none_of(clip.tracks.begin(), clip.tracks.end(), [&](const Track& t) {
                return t.kind == 1 && t.bone < clip.bones.size() && clip.bones[t.bone] == helper.bone;
            })) continue;
            tw.source = bone;
            tw.source_slot = a;
            const Quat inverse_slot = qconj(rest[static_cast<std::size_t>(a)].r);
            tw.source_axis = qrotate(inverse_slot, normalize(axis));
            tw.source_rest = qmul(inverse_slot, rest[static_cast<std::size_t>(bone)].r);
            if (helper.bone == name) break;
        }
    }
    return r;
}

namespace {
// the nearest of angle + k turns to `previous`, which then holds it; the first call only stores it
float unwrap(float angle, float& previous) {
    constexpr float turn = 6.28318530718f;
    if (previous < 1e29f) angle -= turn * static_cast<float>(static_cast<int>((angle - previous) / turn + (angle > previous ? 0.5f : -0.5f)));
    previous = angle;
    return angle;
}

}  // namespace

void detail::roll_twists(const Retarget& r, const Skeleton& target_rig, Pose& target, std::vector<float>* rolls, const Pose& model, const Pose* before) {
    Pose dst_model;
    if (!r.twists.empty()) target_rig.to_model(target, dst_model);
    if (rolls != nullptr && rolls->size() != 2 * r.twists.size()) rolls->assign(2 * r.twists.size(), 1e30f);
    for (std::size_t i = 0; i < r.twists.size(); ++i) {
        const Retarget::Twist& tw = r.twists[i];
        const Bone& rest_a = target_rig.rest[static_cast<std::size_t>(tw.slot_bone)];
        const Bone rest_b = segment(target_rig, target_rig.rest, tw.slot_bone, tw.child_bone);
        const Vec3 axis = normalize(rest_b.t);
        float child = roll_about(qmul(segment(target_rig, target, tw.slot_bone, tw.child_bone).r, qconj(rest_b.r)), axis);
        float own = roll_about(qmul(target[static_cast<std::size_t>(tw.slot_bone)].r, qconj(rest_a.r)), qrotate(rest_a.r, axis));
        float keyed = 0;
        if (tw.source >= 0) {
            // The bake takes the authored turn. The solve adds only what it changed.
            const auto relative = [&](int a, int b) { return qmul(qconj(model[static_cast<std::size_t>(a)].r), model[static_cast<std::size_t>(b)].r); };
            if (before == nullptr) {
                keyed = roll_about(qmul(relative(tw.source_slot, tw.source), qconj(tw.source_rest)), tw.source_axis);
                child = own = 0;
            } else {
                keyed = roll_about(qmul(relative(tw.slot_bone, tw.bone), qconj(tw.rest_turn)), axis);
                child -= roll_about(qmul(segment(target_rig, *before, tw.slot_bone, tw.child_bone).r, qconj(rest_b.r)), axis);
                own -= roll_about(qmul((*before)[static_cast<std::size_t>(tw.slot_bone)].r, qconj(rest_a.r)), qrotate(rest_a.r, axis));
                child = std::remainder(child, kRound);
                own = std::remainder(own, kRound);
            }
        }
        if (rolls != nullptr) { child = unwrap(child, (*rolls)[2 * i]); own = unwrap(own, (*rolls)[2 * i + 1]); }
        const Quat turn = qaxis_angle(axis, keyed + (tw.child * child - tw.undo * own));
        const int parent = target_rig.parents[static_cast<std::size_t>(tw.bone)];
        if (parent == tw.slot_bone) { target[static_cast<std::size_t>(tw.bone)].r = qnormalize(qmul(turn, target_rig.rest[static_cast<std::size_t>(tw.bone)].r)); continue; }
        // beside the slot bone or below another twist bone: the world turn of a twist bone below the slot bone, from the parent's world turn
        Quat parent_world{};
        for (int p = parent; p >= 0; p = target_rig.parents[static_cast<std::size_t>(p)]) parent_world = qmul(target[static_cast<std::size_t>(p)].r, parent_world);
        const Quat world = qmul(qmul(dst_model[static_cast<std::size_t>(tw.slot_bone)].r, turn), tw.rest_turn);
        target[static_cast<std::size_t>(tw.bone)].r = qnormalize(qmul(qconj(parent_world), world));
    }
}

namespace {
// `rolls` (two per twist entry, 1e30 for none yet) keeps a clip's rolls continuous across the half turn
void retarget_rolling(const Retarget& r, const Skeleton& source_rig, const Skeleton& target_rig, const Pose& source, Pose& target, std::vector<float>* rolls) {
    Pose src_model;
    source_rig.to_model(source, src_model);
    target = target_rig.rest;
    Pose dst_model;
    target_rig.to_model(target, dst_model);
    for (std::size_t i = 0; i < r.pairs.size(); ++i) {
        const auto [s, t] = r.pairs[i];
        // the source's turn from its rest, applied to the target's rest, in model space
        const Quat delta = qmul(qmul(r.align, qmul(src_model[static_cast<std::size_t>(s)].r, qconj(r.source_rest[i]))), qconj(r.align));
        const Quat model_rot = qnormalize(qmul(delta, r.target_rest[i]));
        const int parent = target_rig.parents[static_cast<std::size_t>(t)];
        const Quat parent_rot = parent >= 0 ? dst_model[static_cast<std::size_t>(parent)].r : Quat{};
        target[static_cast<std::size_t>(t)].r = qnormalize(qmul(qconj(parent_rot), model_rot));
        if (t == r.target_hips && r.source_hips >= 0) {
            const Vec3 travel = qrotate(r.align, mul(sub(src_model[static_cast<std::size_t>(r.source_hips)].t, r.source_hips_rest), r.scale));
            const Vec3 want = add(r.target_hips_rest, travel);
            const Bone parent_model = parent >= 0 ? dst_model[static_cast<std::size_t>(parent)] : Bone{};
            target[static_cast<std::size_t>(t)].t = compose(inverse(parent_model), Bone{want, {}, {1, 1, 1}}).t;
        }
        // later pairs read this bone's new model transform
        target_rig.to_model(target, dst_model);
    }
    detail::roll_twists(r, target_rig, target, rolls, src_model);
}
}  // namespace

void retarget(const Retarget& r, const Skeleton& source_rig, const Skeleton& target_rig, const Pose& source, Pose& target) {
    retarget_rolling(r, source_rig, target_rig, source, target, nullptr);
}

ClipSource bake_retargeted(const Clip& clip, const Avatar& source, const Avatar& target) {
    ClipSource out;
    out.name = clip.name;
    out.duration = clip.duration;
    out.sample_rate = clip.sample_rate;
    out.events = clip.events;
    out.markers = clip.markers;
    out.warp = clip.warp;
    out.settings = clip.settings;
    const Retarget r = detail::clip_retarget(clip, source, target);
    // a pinned bone becomes the target rig's bone in its slot; a bone the retarget does not map loses its pin
    for (std::size_t i = 0; i < out.warp.size(); ++i) {
        WarpWindow& w = out.warp[i];
        if (w.pin.empty()) continue;
        const int from = source.skeleton.find(w.pin);
        std::string mapped;
        for (const auto& [s, t] : r.pairs) if (s == from && from >= 0) mapped = target.skeleton.names[static_cast<std::size_t>(t)];
        if (mapped.empty() && target.skeleton.find(w.pin) >= 0) mapped = w.pin;
        if (mapped.empty()) core::emit(core::Severity::Warning, "animation", "clip " + clip.name + ": warp " + std::to_string(i) + " pins " + w.pin + ", which the retarget onto " + target.name + " does not map; the window keeps no pin");
        w.pin = mapped;
    }
    const ClipBinding bind = bind_clip(clip, source.skeleton);
    std::vector<int> moved;
    for (const auto& [s, t] : r.pairs) moved.push_back(t);
    for (const Retarget::Twist& tw : r.twists) moved.push_back(tw.bone);
    // the way and the turn of the clip's root lie on the rig's top bone over its rest, the bones below keep the rest of their motion
    const std::vector<int>& parents = target.skeleton.parents;
    const auto is_moved = [&](int bone) { return std::find(moved.begin(), moved.end(), bone) != moved.end(); };
    int top = r.target_hips;
    while (top >= 0 && parents[static_cast<std::size_t>(top)] >= 0) top = parents[static_cast<std::size_t>(top)];
    const bool carried = top >= 0 && top != r.target_hips;
    int root = -1;
    for (std::size_t i = 0; i < clip.bones.size() && i < bind.bones.size(); ++i) if (clip.bones[i] == clip.root_bone) root = bind.bones[i];
    const bool travels = carried && root >= 0 && std::any_of(clip.motion.begin(), clip.motion.end(), [&](const MotionFrame& m) {
        return length(sub(m.position, clip.motion.front().position)) > 1e-5f || qangle(qmul(m.yaw, qconj(clip.motion.front().yaw))) > 1e-5f;
    });
    Pose src_model;
    std::vector<int> above;  // the bones between the top one and the hips keep their rest
    std::vector<int> hung;   // the moved bones with none above them
    Vec3 stood;              // the source's root at rest
    if (travels) {
        source.skeleton.to_model(source.skeleton.rest, src_model);
        stood = src_model[static_cast<std::size_t>(root)].t;
        for (int p = parents[static_cast<std::size_t>(r.target_hips)]; p >= 0; p = parents[static_cast<std::size_t>(p)]) above.push_back(p);
        std::erase_if(moved, [&](int bone) { return std::find(above.begin(), above.end(), bone) != above.end(); });
        for (const int bone : moved) {
            int p = parents[static_cast<std::size_t>(bone)];
            while (p >= 0 && !is_moved(p)) p = parents[static_cast<std::size_t>(p)];
            if (p < 0) hung.push_back(bone);
        }
        moved.insert(moved.begin(), top);
    }
    Quat began;
    out.bones.resize(moved.size());
    for (std::size_t i = 0; i < moved.size(); ++i) { out.bones[i].bone = target.skeleton.names[static_cast<std::size_t>(moved[i])]; out.bones[i].has_r = true; out.bones[i].has_t = moved[i] == r.target_hips || (travels && i == 0); }
    Pose src = source.skeleton.rest, dst, stands, gone;
    std::vector<float> rolls;
    for (std::uint32_t f = 0; f < clip.frames; ++f) {
        const float t = clip.frames > 1 ? clip.duration * static_cast<float>(f) / static_cast<float>(clip.frames - 1) : 0.0f;
        src = source.skeleton.rest;
        sample_to_end(clip, bind, t, src);
        retarget_rolling(r, source.skeleton, target.skeleton, src, dst, &rolls);
        if (travels) {
            source.skeleton.to_model(src, src_model);
            const Bone& at = src_model[static_cast<std::size_t>(root)];
            if (f == 0) began = at.r;
            target.skeleton.to_model(dst, stands);
            const Bone& rest = target.skeleton.rest[static_cast<std::size_t>(top)];
            const Quat turn = qyaw(qmul(qmul(r.align, qmul(at.r, qconj(began))), qconj(r.align)));
            for (const int bone : above) dst[static_cast<std::size_t>(bone)] = target.skeleton.rest[static_cast<std::size_t>(bone)];
            dst[static_cast<std::size_t>(top)] = {add(rest.t, qrotate(r.align, mul(sub(at.t, stood), r.scale))), qnormalize(qmul(turn, rest.r)), rest.s};
            target.skeleton.to_model(dst, gone);
            for (const int bone : hung) {
                const auto b = static_cast<std::size_t>(bone);
                const int parent = parents[b];
                const Bone own = compose(inverse(parent >= 0 ? gone[static_cast<std::size_t>(parent)] : Bone{}), stands[b]);
                dst[b].r = qnormalize(own.r);
                if (bone == r.target_hips) dst[b].t = own.t;
            }
        }
        for (std::size_t i = 0; i < moved.size(); ++i) {
            const Bone& b = dst[static_cast<std::size_t>(moved[i])];
            Quat rot = b.r;
            // one hemisphere along the clip
            if (!out.bones[i].r[0].keys.empty()) {
                const Quat prev{out.bones[i].r[0].keys.back().value, out.bones[i].r[1].keys.back().value, out.bones[i].r[2].keys.back().value, out.bones[i].r[3].keys.back().value};
                if (qdot(prev, rot) < 0) rot = Quat{-rot.x, -rot.y, -rot.z, -rot.w};
            }
            const float q[4] = {rot.x, rot.y, rot.z, rot.w};
            for (int c = 0; c < 4; ++c) out.bones[i].r[c].keys.push_back(CurveKey{t, q[c], 0, 0, false});
            if (out.bones[i].has_t) { const float v[3] = {b.t.x, b.t.y, b.t.z}; for (int c = 0; c < 3; ++c) out.bones[i].t[c].keys.push_back(CurveKey{t, v[c], 0, 0, false}); }
        }
    }
    // linear keys: slopes from the neighbours
    for (BoneCurves& bc : out.bones) for (Curve* cv : {&bc.r[0], &bc.r[1], &bc.r[2], &bc.r[3], &bc.t[0], &bc.t[1], &bc.t[2]})
        for (std::size_t k = 0; k + 1 < cv->keys.size(); ++k) { const float dt = cv->keys[k + 1].time - cv->keys[k].time; const float sl = dt > 0 ? (cv->keys[k + 1].value - cv->keys[k].value) / dt : 0; cv->keys[k].out_slope = sl; cv->keys[k + 1].in_slope = sl; }
    const int goes = carried ? top : r.target_hips;
    out.root_bone = goes >= 0 ? target.skeleton.names[static_cast<std::size_t>(goes)] : std::string();
    return out;
}

}  // namespace jage::animation
