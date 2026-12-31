// Hand animation libraries (manual 32, "Hand animation library"): catalog, retargeting onto finger slots, bakes and imports.
#include "jage/animation/hands.hpp"

#include <algorithm>
#include <cmath>

#include "jage/animation/tools.hpp"
#include "jage/assets/model.hpp"
#include "jage/platform/file.hpp"

namespace jage::animation {
namespace {

using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;

constexpr std::array<std::string_view, 5> kSlotDigits = {"Index", "Middle", "Ring", "Little", "Thumb"};
constexpr std::array<std::string_view, 3> kSlotParts = {"Proximal", "Intermediate", "Distal"};

std::size_t side_index(Side s) noexcept { return s == Side::Right ? 1 : 0; }
std::string_view side_letter(Side s) noexcept { return s == Side::Right ? "r" : "l"; }
std::string_view side_word(Side s) noexcept { return s == Side::Right ? "Right" : "Left"; }

std::string text(const Value* v) { return v != nullptr && v->type() == Type::String ? v->as_string() : std::string(); }
float number(const Value* v, float fallback) { return v != nullptr && v->is_number() ? static_cast<float>(v->as_double()) : fallback; }
// a frame count or index: negative, NaN and none give 0, a value past the range the largest uint32 a float holds
std::uint32_t whole(const Value* v) {
    const float x = number(v, 0);
    return x > 0 ? static_cast<std::uint32_t>(std::min(x, 4294967040.0f)) : 0;
}
bool flag(const Value* v, bool fallback) { return v != nullptr && v->type() == Type::Bool ? v->as_bool() : fallback; }
const Array* list(const Value& v, std::string_view key) {
    const Value* x = v.find(key);
    return x != nullptr && x->type() == Type::Array ? &x->as_array() : nullptr;
}
Vec3 vec3(const Value* v) {
    if (v == nullptr || v->type() != Type::Array || v->as_array().size() < 3) return {};
    const Array& a = v->as_array();
    return {number(&a[0], 0), number(&a[1], 0), number(&a[2], 0)};
}
Value num(double x) { return Value(x); }
Value vec_json(Vec3 v) { return Value(Array{num(static_cast<double>(v.x)), num(static_cast<double>(v.y)), num(static_cast<double>(v.z))}); }

// the rotation whose x and y axes are the given directions (y made orthogonal to x)
Quat from_basis(Vec3 x, Vec3 y_hint, Vec3 fallback) {
    x = normalize(x);
    Vec3 y = sub(y_hint, mul(x, dot(x, y_hint)));
    if (dot(y, y) < 1e-8f) y = sub(fallback, mul(x, dot(x, fallback)));
    y = normalize(y);
    const Vec3 z = cross(x, y);
    const float m00 = x.x, m11 = y.y, m22 = z.z, tr = m00 + m11 + m22;
    Quat q;
    if (tr > 0) {
        const float s = std::sqrt(tr + 1.0f) * 2;
        q = {(y.z - z.y) / s, (z.x - x.z) / s, (x.y - y.x) / s, 0.25f * s};
    } else if (m00 > m11 && m00 > m22) {
        const float s = std::sqrt(1.0f + m00 - m11 - m22) * 2;
        q = {0.25f * s, (y.x + x.y) / s, (z.x + x.z) / s, (y.z - z.y) / s};
    } else if (m11 > m22) {
        const float s = std::sqrt(1.0f + m11 - m00 - m22) * 2;
        q = {(y.x + x.y) / s, 0.25f * s, (z.y + y.z) / s, (z.x - x.z) / s};
    } else {
        const float s = std::sqrt(1.0f + m22 - m00 - m11) * 2;
        q = {(z.x + x.z) / s, (z.y + y.z) / s, 0.25f * s, (x.y - y.x) / s};
    }
    return qnormalize(q);
}

// the bones below `root` in parent-first order, and each one's flag
std::vector<bool> subtree(const Skeleton& sk, int root) {
    std::vector<bool> inside(sk.size(), false);
    if (root < 0) return inside;
    inside[static_cast<std::size_t>(root)] = true;
    for (std::size_t b = static_cast<std::size_t>(root) + 1; b < sk.size(); ++b)
        if (sk.parents[b] >= 0 && inside[static_cast<std::size_t>(sk.parents[b])]) inside[b] = true;
    return inside;
}

// the rotations of the bones below the hand in the hand's frame, from a local pose
void hand_space(const Skeleton& sk, int hand, const std::vector<bool>& inside, const Pose& local, std::vector<Quat>& out) {
    out.assign(sk.size(), Quat{});
    for (std::size_t b = static_cast<std::size_t>(hand) + 1; b < sk.size(); ++b)
        if (inside[b]) out[b] = qmul(out[static_cast<std::size_t>(sk.parents[b])], local[b].r);
}

std::string ue5_name(std::size_t i, Side side) {
    return std::string(kHandDigits[i / 3]) + "_0" + std::to_string(i % 3 + 1) + "_" + std::string(side_letter(side));
}

std::string bone_of_slot(const Avatar* avatar, std::string_view slot) {
    if (avatar == nullptr) return {};
    for (const SlotBinding& b : avatar->map) if (b.slot == slot) return b.bone;
    return {};
}

void linear_slopes(Curve& c) {
    for (std::size_t k = 0; k + 1 < c.keys.size(); ++k) {
        const float dt = c.keys[k + 1].time - c.keys[k].time;
        const float slope = dt > 0 ? (c.keys[k + 1].value - c.keys[k].value) / dt : 0;
        c.keys[k].out_slope = slope;
        c.keys[k + 1].in_slope = slope;
    }
}

// the source rig of one side of the bank: the skin whose joints hold that side's hand
bool bank_side(const assets::Model& bank, Side side, Skeleton& rig, std::string& error) {
    const std::string hand = "hand_" + std::string(side_letter(side));
    for (std::size_t s = 0; s < bank.skins.size(); ++s)
        for (const int j : bank.skins[s].joints)
            if (j >= 0 && static_cast<std::size_t>(j) < bank.nodes.size() && bank.nodes[static_cast<std::size_t>(j)].name == hand) {
                std::vector<int> joints;
                return skeleton_from_model(bank, static_cast<int>(s), rig, joints, error);
            }
    error = "the bank has no skin with " + hand;
    return false;
}

// a take of the bank as source curves: rotation keys per frame of its bones
bool bank_clip(const assets::Model& bank, std::string_view name, ClipSource& out, std::string& error) {
    for (std::size_t i = 0; i < bank.clips.size(); ++i)
        if (bank.clips[i].name == name) return clip_from_model(bank, i, out, error);
    error = "the bank has no take " + std::string(name);
    return false;
}

void apply_rotations(const ClipSource& src, const Skeleton& rig, float time, Pose& pose) {
    for (const BoneCurves& b : src.bones) {
        if (!b.has_r || b.euler) continue;
        const int bone = rig.find(b.bone);
        if (bone < 0) continue;
        pose[static_cast<std::size_t>(bone)].r = qnormalize({b.r[0].evaluate(time), b.r[1].evaluate(time), b.r[2].evaluate(time), b.r[3].evaluate(time)});
    }
}

}  // namespace

std::array<std::string, kHandBones> hand_slots(Side side) {
    std::array<std::string, kHandBones> out;
    for (std::size_t i = 0; i < kHandBones; ++i) out[i] = std::string(side_word(side)) + std::string(kSlotDigits[i / 3]) + std::string(kSlotParts[i % 3]);
    return out;
}

const HandTake* HandLibrary::find(std::string_view id) const noexcept {
    for (const HandTake& t : takes) if (t.id == id) return &t;
    return nullptr;
}

namespace {
// a take's clips are <id>_l.clip.json and <id>_r.clip.json in the import's folder: one part that every system takes as a name
bool names_a_clip_file(const std::string& id) {
    const std::string name = id + "_l.clip.json";
    std::string folded, why;
    return platform::fold_relative(name, folded, why, platform::FolderItself::Refused, platform::PathForm::Windows) && folded == name && name.find_first_of("/\\") == std::string::npos;
}
}  // namespace

bool hand_library_from_json(const Value& catalog, const Value& bindings, const Value& objects, HandLibrary& out, std::string& error) {
    out = HandLibrary{};
    if (catalog.type() != Type::Object || text(catalog.find("schema")) != "hand-motion/1") { error = "catalog: not a hand-motion/1 document"; return false; }
    if (bindings.type() != Type::Object || text(bindings.find("schema")) != "hand-bindings/1") { error = "bindings: not a hand-bindings/1 document"; return false; }
    if (objects.type() != Type::Object) { error = "objects: not an object of take paths"; return false; }
    out.rate = number(catalog.find("rate"), 60);
    if (!(out.rate > 0 && out.rate <= 240)) { error = "catalog: rate must lie in (0, 240]"; return false; }
    out.bank = text(catalog.find("bank"));
    if (const Array* g = list(catalog, "groups")) for (const Value& x : *g) out.groups.push_back(text(&x));
    const Array* takes = list(catalog, "takes");
    if (takes == nullptr || takes->empty()) { error = "catalog: no takes"; return false; }
    for (const Value& v : *takes) {
        HandTake t;
        t.id = text(v.find("id"));
        t.label = text(v.find("label"));
        t.group = text(v.find("group"));
        t.description = text(v.find("description"));
        t.entry = text(v.find("entry"));
        t.exit = text(v.find("exit"));
        t.partner = text(v.find("partner"));
        t.loop = flag(v.find("loop"), false);
        t.frames = whole(v.find("frames"));
        t.duration = t.frames > 0 ? static_cast<float>(t.frames - 1) / out.rate : 0;
        if (t.id.empty() || t.frames < 2) { error = "catalog: a take without an id or with fewer than two frames"; return false; }
        if (!names_a_clip_file(t.id)) {
            error = "catalog.json: take " + platform::detail::quoted(t.id) + " is no file name of its own, and its clips would be written as " + platform::detail::quoted(t.id + "_l.clip.json") + " and _r";
            return false;
        }
        if (out.find(t.id) != nullptr) { error = "catalog: take " + t.id + " twice"; return false; }
        for (const char* key : {"handClips", "wristClips"}) {
            const Value* c = v.find(key);
            auto& names = std::string_view(key) == "handClips" ? t.clips : t.wrist_clips;
            if (c != nullptr && c->type() == Type::Object) { names[0] = text(c->find("l")); names[1] = text(c->find("r")); }
        }
        if (t.clips[0].empty() || t.clips[1].empty()) { error = "catalog: take " + t.id + " names no finger take for each hand"; return false; }
        if (const Array* es = list(v, "events")) for (const Value& e : *es) {
            HandEvent he;
            he.frame = whole(e.find("frame"));
            he.label = text(e.find("label"));
            if (const Array* ds = list(e, "digits")) for (const Value& d : *ds) {
                const float i = number(&d, -1);
                if (i >= 0 && i < 5) he.digits = static_cast<std::uint8_t>(he.digits | (1u << static_cast<unsigned>(i)));
            }
            if (he.frame >= t.frames) { error = "catalog: take " + t.id + " has event " + he.label + " after its last frame"; return false; }
            t.events.push_back(std::move(he));
        }
        if (const Array* cs = list(v, "contacts")) for (const Value& c : *cs) {
            HandContact hc;
            const std::string digit = text(c.find("digit"));
            const auto it = std::find(kHandDigits.begin(), kHandDigits.end(), digit);
            if (it == kHandDigits.end()) { error = "catalog: take " + t.id + " names digit " + digit; return false; }
            hc.digit = static_cast<std::uint8_t>(it - kHandDigits.begin());
            hc.first = whole(c.find("first"));
            hc.last = whole(c.find("last"));
            if (hc.first > hc.last || hc.last >= t.frames) { error = "catalog: take " + t.id + " has a contact outside its frames"; return false; }
            t.contacts.push_back(hc);
        }
        if (const Value* p = v.find("prop"); p != nullptr && p->type() == Type::Object) {
            HandProp prop;
            prop.kind = text(p->find("kind"));
            prop.style = text(p->find("style"));
            prop.attachment = text(p->find("attachment"));
            prop.center = vec3(p->find("center"));
            prop.rotation = vec3(p->find("rotation"));
            prop.stays = flag(p->find("stays"), true);
            if (const Array* s = list(*p, "size")) for (const Value& x : *s) prop.size.push_back(number(&x, 0));
            if (const Value* o = objects.find(t.id); o != nullptr && o->type() == Type::Object)
                if (const Array* rows = list(*o, "path")) {
                    if (rows->size() != t.frames) { error = "objects: take " + t.id + " has " + std::to_string(rows->size()) + " path rows for " + std::to_string(t.frames) + " frames"; return false; }
                    for (const Value& r : *rows) {
                        std::array<float, 6> row{};
                        if (r.type() != Type::Array || r.as_array().size() < 3) { error = "objects: take " + t.id + " has a path row without a position"; return false; }
                        for (std::size_t k = 0; k < 6 && k < r.as_array().size(); ++k) row[k] = number(&r.as_array()[k], 0);
                        prop.path.push_back(row);
                    }
                }
            t.prop = std::move(prop);
        }
        out.takes.push_back(std::move(t));
    }
    const Value* masks = bindings.find("masks");
    for (const Side s : {Side::Left, Side::Right}) {
        const Value* m = masks != nullptr ? masks->find(side_letter(s)) : nullptr;
        if (m == nullptr || m->type() != Type::Array) { error = "bindings: no mask for side " + std::string(side_letter(s)); return false; }
        for (const Value& b : m->as_array()) out.masks[side_index(s)].push_back(text(&b));
    }
    return true;
}

bool load_hand_library(std::string_view folder, HandLibrary& library, assets::Model& bank, std::string& error) {
    Value catalog, bindings, objects;
    if (!load_json_file(platform::join(folder, "catalog.json"), catalog, error) || !load_json_file(platform::join(folder, "bindings.json"), bindings, error) ||
        !load_json_file(platform::join(folder, "objects.json"), objects, error))
        return false;
    if (!hand_library_from_json(catalog, bindings, objects, library, error)) return false;
    const std::string name = library.bank.empty() ? std::string("hands.glb") : library.bank;
    if (name.find('/') != std::string::npos || name.find('\\') != std::string::npos || name.find("..") != std::string::npos) { error = "catalog: bank " + name + " is not a file beside it"; return false; }
    return load_model_file(platform::join(folder, name), bank, error);
}

Value hand_take_to_json(const HandTake& t, bool with_path) {
    Object o;
    o.emplace_back("id", Value(t.id));
    o.emplace_back("label", Value(t.label));
    o.emplace_back("group", Value(t.group));
    o.emplace_back("description", Value(t.description));
    o.emplace_back("loop", Value(t.loop));
    o.emplace_back("frames", num(t.frames));
    o.emplace_back("duration", num(static_cast<double>(t.duration)));
    o.emplace_back("entry", Value(t.entry));
    o.emplace_back("exit", Value(t.exit));
    if (!t.partner.empty()) o.emplace_back("partner", Value(t.partner));
    o.emplace_back("clips", Value(Array{Value(t.clips[0]), Value(t.clips[1])}));
    o.emplace_back("wrist_clips", Value(Array{Value(t.wrist_clips[0]), Value(t.wrist_clips[1])}));
    Array events, contacts;
    for (const HandEvent& e : t.events) {
        Array digits;
        for (unsigned d = 0; d < 5; ++d) if ((e.digits >> d) & 1u) digits.emplace_back(std::string(kHandDigits[d]));
        events.emplace_back(Object{{"frame", num(e.frame)}, {"label", Value(e.label)}, {"digits", Value(std::move(digits))}});
    }
    for (const HandContact& c : t.contacts) contacts.emplace_back(Object{{"digit", Value(std::string(kHandDigits[c.digit]))}, {"first", num(c.first)}, {"last", num(c.last)}});
    o.emplace_back("events", Value(std::move(events)));
    o.emplace_back("contacts", Value(std::move(contacts)));
    if (t.prop) {
        Object p;
        p.emplace_back("kind", Value(t.prop->kind));
        p.emplace_back("style", Value(t.prop->style));
        p.emplace_back("attachment", Value(t.prop->attachment));
        p.emplace_back("center", vec_json(t.prop->center));
        p.emplace_back("rotation", vec_json(t.prop->rotation));
        Array size;
        for (const float s : t.prop->size) size.emplace_back(num(static_cast<double>(s)));
        p.emplace_back("size", Value(std::move(size)));
        p.emplace_back("stays", Value(t.prop->stays));
        p.emplace_back("path_frames", num(static_cast<double>(t.prop->path.size())));
        if (with_path) {
            Array rows;
            for (const auto& r : t.prop->path) {
                Array row;
                for (const float x : r) row.emplace_back(num(static_cast<double>(x)));
                rows.emplace_back(std::move(row));
            }
            p.emplace_back("path", Value(std::move(rows)));
        }
        o.emplace_back("prop", Value(std::move(p)));
    }
    return Value(std::move(o));
}

namespace {
// the palm from the finger roots in `use`: x to the middle and ring roots (else the outer two), y from the ulnar root to the radial one
bool palm_of(const HandRig& h, const std::array<bool, kHandBones>& use, Quat& palm, float& reach) {
    int radial = -1, ulnar = -1;
    for (const int i : {0, 3, 6}) if (use[static_cast<std::size_t>(i)]) { radial = i; break; }
    for (const int i : {9, 6, 3}) if (use[static_cast<std::size_t>(i)]) { ulnar = i; break; }
    if (radial < 0 || ulnar <= radial) return false;
    Vec3 mid{};
    int n = 0;
    for (const std::size_t i : {std::size_t{3}, std::size_t{6}}) if (use[i]) { mid = add(mid, h.position[i]); ++n; }
    const Vec3 r = h.position[static_cast<std::size_t>(radial)], u = h.position[static_cast<std::size_t>(ulnar)];
    mid = n > 0 ? mul(mid, 1.0f / static_cast<float>(n)) : mul(add(r, u), 0.5f);
    reach = length(mid);
    if (reach < 1e-5f) return false;
    palm = from_basis(mid, sub(r, u), Vec3{0, 0, 1});
    return true;
}
// each bone's turn off its frame along the bone, the palm's y (the thumb's z) as the frame's hint
std::array<Quat, kHandBones> bone_offsets(const HandRig& h, Quat palm) {
    const Vec3 py = qrotate(palm, {0, 1, 0}), pz = qrotate(palm, {0, 0, 1});
    std::array<Quat, kHandBones> out{};
    for (std::size_t i = 0; i < kHandBones; ++i) {
        if (h.bones[i] < 0) continue;
        const bool thumb = i >= 12;
        out[i] = qnormalize(qmul(qconj(from_basis(h.direction[i], thumb ? pz : py, thumb ? py : pz)), h.rest[i]));
    }
    return out;
}
}  // namespace

bool hand_rig(const Skeleton& rig, const Avatar* avatar, Side side, HandRig& out, std::string& error) {
    out = HandRig{};
    out.side = side;
    const std::string hand_slot = std::string(side_word(side)) + "Hand";
    std::string hand_name = bone_of_slot(avatar, hand_slot);
    if (hand_name.empty()) hand_name = "hand_" + std::string(side_letter(side));
    out.hand = rig.find(hand_name);
    if (out.hand < 0) { error = "no bone for " + hand_slot + " (" + hand_name + ")"; return false; }
    const std::vector<bool> inside = subtree(rig, out.hand);
    const std::array<std::string, kHandBones> slots = hand_slots(side);
    for (std::size_t i = 0; i < kHandBones; ++i) {
        std::string name = bone_of_slot(avatar, slots[i]);
        if (name.empty()) name = ue5_name(i, side);
        const int b = rig.find(name);
        out.bones[i] = b > out.hand && inside[static_cast<std::size_t>(b)] ? b : -1;
        if (out.bones[i] < 0) out.missing.push_back(slots[i]);
    }
    std::vector<Quat> rest_rot;
    hand_space(rig, out.hand, inside, rig.rest, rest_rot);
    std::vector<Vec3> pos(rig.size(), Vec3{});
    for (std::size_t b = static_cast<std::size_t>(out.hand) + 1; b < rig.size(); ++b)
        if (inside[b]) {
            const auto p = static_cast<std::size_t>(rig.parents[b]);
            pos[b] = add(pos[p], qrotate(rest_rot[p], mul(rig.rest[p].s, rig.rest[b].t)));
        }
    const auto has = [&](std::size_t i) { return out.bones[i] >= 0; };
    for (std::size_t i = 0; i < kHandBones; ++i) {
        if (!has(i)) continue;
        const auto bone = static_cast<std::size_t>(out.bones[i]);
        out.position[i] = pos[bone];
        out.rest[i] = rest_rot[bone];
        if (i % 3 != 2 && has(i + 1)) out.direction[i] = normalize(sub(pos[static_cast<std::size_t>(out.bones[i + 1])], pos[bone]));
        else if (i % 3 != 0 && has(i - 1)) out.direction[i] = normalize(qrotate(rest_rot[bone], qrotate(qconj(out.rest[i - 1]), out.direction[i - 1])));
        else out.direction[i] = normalize(pos[bone]);
    }
    std::array<bool, kHandBones> own{};
    for (std::size_t i = 0; i < kHandBones; ++i) own[i] = has(i);
    Quat palm{};
    float reach = 0;
    if (!palm_of(out, own, palm, reach)) { error = "hand " + hand_name + " has too few finger roots for a palm frame (two of index, middle, ring, little)"; return false; }
    return true;
}

bool make_hand_retarget(const HandRig& source, const HandRig& target, HandRetarget& out, std::string& error) {
    std::array<bool, kHandBones> both{};
    for (std::size_t i = 0; i < kHandBones; ++i) both[i] = source.bones[i] >= 0 && target.bones[i] >= 0;
    Quat sp{}, tp{};
    float sl = 0, tl = 0;
    if (!palm_of(source, both, sp, sl) || !palm_of(target, both, tp, tl)) { error = "the two hands share too few finger roots for a palm frame"; return false; }
    out = HandRetarget{};
    out.source = source;
    out.target = target;
    out.align = qnormalize(qmul(tp, qconj(sp)));
    const std::array<Quat, kHandBones> so = bone_offsets(source, sp), to = bone_offsets(target, tp);
    for (std::size_t i = 0; i < kHandBones; ++i) out.fix[i] = qnormalize(qmul(qconj(so[i]), to[i]));
    out.scale = tl / sl;
    return true;
}

void retarget_hand(const HandRetarget& r, const Skeleton& source_rig, const Skeleton& target_rig, const Pose& source, Pose& target, bool wrist) {
    const std::vector<bool> src_in = subtree(source_rig, r.source.hand), dst_in = subtree(target_rig, r.target.hand);
    std::vector<Quat> qs, qt;
    hand_space(source_rig, r.source.hand, src_in, source, qs);
    std::vector<int> slot_of(target_rig.size(), -1);
    for (std::size_t i = 0; i < kHandBones; ++i)
        if (r.target.bones[i] >= 0 && r.source.bones[i] >= 0) slot_of[static_cast<std::size_t>(r.target.bones[i])] = static_cast<int>(i);
    qt.assign(target_rig.size(), Quat{});
    for (std::size_t b = static_cast<std::size_t>(r.target.hand) + 1; b < target_rig.size(); ++b) {
        if (!dst_in[b]) continue;
        const Quat parent = qt[static_cast<std::size_t>(target_rig.parents[b])];
        if (const int i = slot_of[b]; i >= 0) {
            const auto si = static_cast<std::size_t>(i);
            qt[b] = qnormalize(qmul(qmul(r.align, qs[static_cast<std::size_t>(r.source.bones[si])]), r.fix[si]));
            target[b].r = qnormalize(qmul(qconj(parent), qt[b]));
        } else qt[b] = qmul(parent, target[b].r);
    }
    if (wrist) {
        const auto sh = static_cast<std::size_t>(r.source.hand), th = static_cast<std::size_t>(r.target.hand);
        const Quat delta = qmul(qconj(source_rig.rest[sh].r), source[sh].r);
        target[th].r = qnormalize(qmul(target[th].r, qmul(qmul(r.align, delta), qconj(r.align))));
    }
}

Bone hand_prop_pose(const HandRetarget& r, const HandProp& prop, float frame) {
    std::array<float, 6> row{};
    if (!prop.path.empty()) {
        const float f = std::clamp(frame, 0.0f, static_cast<float>(prop.path.size() - 1));
        const auto i = static_cast<std::size_t>(f);
        const std::size_t j = std::min(i + 1, prop.path.size() - 1);
        const float t = f - static_cast<float>(i);
        for (std::size_t k = 0; k < 6; ++k) row[k] = prop.path[i][k] + (prop.path[j][k] - prop.path[i][k]) * t;
    }
    constexpr float kDeg = 3.14159265f / 180.0f;
    Vec3 p = mul(add(prop.center, Vec3{row[0], row[1], row[2]}), 0.001f);
    const Vec3 e{(prop.rotation.x + row[3]) * kDeg, (prop.rotation.y + row[4]) * kDeg, (prop.rotation.z + row[5]) * kDeg};
    Quat q = qnormalize(qmul(qmul(qaxis_angle({0, 0, 1}, e.z), qaxis_angle({0, 1, 0}, e.y)), qaxis_angle({1, 0, 0}, e.x)));
    if (r.source.side == Side::Right) {
        p.z = -p.z;
        q = {-q.x, -q.y, q.z, q.w};
    }
    return Bone{mul(qrotate(r.align, p), r.scale), qnormalize(qmul(r.align, q)), {1, 1, 1}};
}

bool bake_hand_take(const HandLibrary& library, const HandTake& take, Side side, const assets::Model& bank, const Skeleton& target_rig,
                    const HandRetarget& r, const HandBake& options, ClipSource& out, std::string& error) {
    const std::size_t s = side_index(side);
    Skeleton source_rig;
    ClipSource fingers, wrist;
    if (!bank_side(bank, side, source_rig, error) || !bank_clip(bank, take.clips[s], fingers, error)) return false;
    const bool with_wrist = options.wrist && !take.wrist_clips[s].empty();
    if (with_wrist && !bank_clip(bank, take.wrist_clips[s], wrist, error)) return false;
    out = ClipSource{};
    out.name = take.id + "_" + std::string(side_letter(side));
    out.sample_rate = library.rate;
    out.duration = take.duration;
    out.settings.loop = take.loop;
    std::vector<int> written;
    for (std::size_t i = 0; i < kHandBones; ++i) if (r.target.bones[i] >= 0 && r.source.bones[i] >= 0) written.push_back(r.target.bones[i]);
    if (with_wrist) written.push_back(r.target.hand);
    if (written.empty()) { error = "the target hand has no finger the library writes"; return false; }
    out.bones.resize(written.size());
    for (std::size_t k = 0; k < written.size(); ++k) {
        out.bones[k].bone = target_rig.names[static_cast<std::size_t>(written[k])];
        out.bones[k].has_r = true;
    }
    Pose src = source_rig.rest, dst;
    std::vector<Quat> last(written.size(), Quat{});
    for (std::uint32_t f = 0; f < take.frames; ++f) {
        const float time = static_cast<float>(f) / library.rate;
        src = source_rig.rest;
        apply_rotations(fingers, source_rig, time, src);
        if (with_wrist) apply_rotations(wrist, source_rig, time, src);
        dst = target_rig.rest;
        retarget_hand(r, source_rig, target_rig, src, dst, with_wrist);
        for (std::size_t k = 0; k < written.size(); ++k) {
            Quat q = dst[static_cast<std::size_t>(written[k])].r;
            if (f > 0 && qdot(q, last[k]) < 0) q = {-q.x, -q.y, -q.z, -q.w};
            last[k] = q;
            const float c[4] = {q.x, q.y, q.z, q.w};
            for (int a = 0; a < 4; ++a) out.bones[k].r[a].keys.push_back(CurveKey{time, c[a], 0, 0, false});
        }
    }
    for (BoneCurves& b : out.bones) for (Curve& c : b.r) linear_slopes(c);
    for (const HandEvent& e : take.events) out.events.push_back(ClipEvent{static_cast<float>(e.frame) / library.rate, e.label, 0, e.digits, take.id});
    for (const HandContact& c : take.contacts) {
        const std::string digit(kHandDigits[c.digit]);
        out.markers.push_back(ClipMarker{static_cast<float>(c.first) / library.rate, "touch." + digit});
        out.markers.push_back(ClipMarker{std::min(take.duration, static_cast<float>(c.last + 1) / library.rate), "lift." + digit});
    }
    std::stable_sort(out.markers.begin(), out.markers.end(), [](const ClipMarker& a, const ClipMarker& b) { return a.time < b.time; });
    if (!options.prop.empty() && take.prop && take.prop->attachment == "carry") {
        static constexpr std::array<std::string_view, 7> kFields = {"position.x", "position.y", "position.z", "rotation.x", "rotation.y", "rotation.z", "rotation.w"};
        std::array<PropertyCurve, 7> curves;
        for (std::size_t k = 0; k < curves.size(); ++k) curves[k].path = options.prop + ":Attachment." + std::string(kFields[k]);
        Quat last_q{};
        for (std::uint32_t f = 0; f < take.frames; ++f) {
            const Bone p = hand_prop_pose(r, *take.prop, static_cast<float>(f));
            Quat q = p.r;
            if (f > 0 && qdot(q, last_q) < 0) q = {-q.x, -q.y, -q.z, -q.w};
            last_q = q;
            const float v[7] = {p.t.x, p.t.y, p.t.z, q.x, q.y, q.z, q.w};
            const float time = static_cast<float>(f) / library.rate;
            for (std::size_t k = 0; k < curves.size(); ++k) curves[k].curve.keys.push_back(CurveKey{time, v[k], 0, 0, false});
        }
        for (PropertyCurve& c : curves) { linear_slopes(c.curve); out.properties.push_back(std::move(c)); }
    }
    return true;
}

AvatarMask hand_mask(Side side, bool wrist) {
    AvatarMask m;
    m.default_weight = 0;
    if (wrist) m.slots.emplace_back(std::string(side_word(side)) + "Hand", 1.0f);
    for (const std::string& s : hand_slots(side)) m.slots.emplace_back(s, 1.0f);
    return m;
}

std::string hand_library_notice(std::string_view license_text) {
    return "The hand animations of this game are retargeted from Handcraft (https://github.com/kevintngo/handcraft), used under the MIT License:\n\n" + std::string(license_text);
}

bool list_loose_file(Value& settings, std::string_view entry) {
    if (settings.type() != Type::Object) settings = Value(Object{});
    if (Value* b = settings.find("build"); b == nullptr || b->type() != Type::Object) settings.set("build", Value(Object{}));
    Value& build = *settings.find("build");
    if (Value* l = build.find("loose"); l == nullptr || l->type() != Type::Array) build.set("loose", Value(Array{}));
    Array& loose = build.find("loose")->as_array();
    if (std::any_of(loose.begin(), loose.end(), [&](const Value& x) { return x.type() == Type::String && x.as_string() == entry; })) return false;
    loose.emplace_back(std::string(entry));
    return true;
}

bool import_hand_library(const HandImport& request, HandImportResult& result, std::string& error) {
    result = HandImportResult{};
    HandLibrary library;
    assets::Model bank;
    if (!load_hand_library(request.library, library, bank, error)) return false;
    std::string license;
    if (!platform::read_text(platform::join(request.library, "LICENSE"), license) && !platform::read_text(platform::join(platform::parent_path(request.library), "LICENSE"), license)) {
        error = "no LICENSE beside " + request.library + " or one folder above it: the notice a game ships comes from it";
        return false;
    }
    const Profile* humanoid = builtin_profile("humanoid");
    result.bank_rig = check_model_rig(bank, *humanoid).line;
    result.target_rig = check_rig(request.target, *humanoid).line;
    std::vector<const HandTake*> takes;
    if (request.takes.empty()) for (const HandTake& t : library.takes) takes.push_back(&t);
    for (const std::string& id : request.takes) {
        const HandTake* t = library.find(id);
        if (t == nullptr) { error = "the library has no take " + id; return false; }
        takes.push_back(t);
    }
    if (!platform::create_directories(request.out_folder)) { error = "cannot create " + request.out_folder; return false; }
    const auto write = [&](const std::string& name, std::string_view body) {
        if (!platform::write_text(platform::join(request.out_folder, name), body)) { error = "cannot write " + platform::join(request.out_folder, name); return false; }
        result.files.push_back(name);
        return true;
    };
    for (const Side side : {Side::Left, Side::Right}) {
        if ((side == Side::Left && !request.left) || (side == Side::Right && !request.right)) continue;
        Skeleton source_rig;
        HandRig source, target;
        if (!bank_side(bank, side, source_rig, error) || !hand_rig(source_rig, nullptr, side, source, error) || !hand_rig(request.target, request.avatar, side, target, error)) return false;
        result.hands[side_index(side)] = request.target.names[static_cast<std::size_t>(target.hand)];
        for (const std::string& m : target.missing) result.missing.push_back(m);
        HandRetarget r;
        if (!make_hand_retarget(source, target, r, error)) return false;
        for (const HandTake* t : takes) {
            ClipSource clip;
            if (!bake_hand_take(library, *t, side, bank, request.target, r, HandBake{request.wrist, request.prop}, clip, error)) return false;
            if (!write(clip.name + ".clip.json", core::json::write(clip_to_json(clip)))) return false;
            ++result.clips;
        }
        const std::string mask = "hands_" + std::string(side_letter(side)) + ".avatarmask.json";
        if (!write(mask, core::json::write(mask_to_json(hand_mask(side, request.wrist))))) return false;
    }
    result.notice = "Handcraft-LICENSE.txt";
    return write(result.notice, hand_library_notice(license));
}

Value hand_import_to_json(const HandImportResult& r) {
    Array files, missing;
    for (const std::string& f : r.files) files.emplace_back(f);
    for (const std::string& m : r.missing) missing.emplace_back(m);
    return Value(Object{{"clips", num(static_cast<double>(r.clips))}, {"files", Value(std::move(files))}, {"notice", Value(r.notice)},
                        {"hands", Value(Array{Value(r.hands[0]), Value(r.hands[1])})}, {"missing", Value(std::move(missing))},
                        {"bank_rig", Value(r.bank_rig)}, {"target_rig", Value(r.target_rig)}});
}

}  // namespace jage::animation
