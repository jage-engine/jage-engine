#include <algorithm>
#include <cmath>
#include <string>
#include <utility>

#include "jage/animation/full_body_ik.hpp"
#include "jage/animation/posture.hpp"
#include "jage/assets/model.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// How far a body's skin lies out where a hand is held to it, by rays through the mesh in its rest pose.
namespace jage::animation {

namespace {
Vec3 bound(const assets::Mat4& m, Vec3 v) {
    return {m.m[0] * v.x + m.m[4] * v.y + m.m[8] * v.z + m.m[12], m.m[1] * v.x + m.m[5] * v.y + m.m[9] * v.z + m.m[13], m.m[2] * v.x + m.m[6] * v.y + m.m[10] * v.z + m.m[14]};
}
}  // namespace

BodySkin skin_of_model(const assets::Model& model, const Skeleton& sk) {
    BodySkin out;
    if (model.skins.empty()) return out;
    Pose rest;
    sk.to_model(sk.rest, rest);
    const auto mesh_of = [&](const assets::NodeData& node) { return node.mesh >= 0 && static_cast<std::size_t>(node.mesh) < model.meshes.size() ? &model.meshes[static_cast<std::size_t>(node.mesh)] : nullptr; };
    const auto node_at = [&](int i) { return i >= 0 && static_cast<std::size_t>(i) < model.nodes.size() ? &model.nodes[static_cast<std::size_t>(i)] : nullptr; };
    // a garment may have a skin of its own: its joints are the body's by their names
    for (const assets::NodeData& node : model.nodes) {
        if (mesh_of(node) == nullptr || node.skin < 0 || static_cast<std::size_t>(node.skin) >= model.skins.size()) continue;
        const assets::SkinData& skin = model.skins[static_cast<std::size_t>(node.skin)];
        const std::vector<assets::Mat4>& binds = skin.inverse_bind;
        std::vector<int> joints;
        for (const int j : skin.joints) joints.push_back(node_at(j) != nullptr ? sk.find(node_at(j)->name) : -1);
        for (const assets::MeshPrimitive& prim : mesh_of(node)->primitives) {
            const auto first = static_cast<std::uint32_t>(out.corners.size());
            for (std::size_t v = 0; v < prim.positions.size(); ++v) {
                const Vec3 at{prim.positions[v].x, prim.positions[v].y, prim.positions[v].z};
                Vec3 sum{};
                float all = 0, most = 0;
                int bone = -1;
                const auto follow = [&](const std::vector<std::uint16_t>& js, const std::vector<float>& ws) {
                    for (std::size_t k = 4 * v; k < 4 * v + 4 && k < js.size() && k < ws.size(); ++k) {
                        const std::size_t j = js[k];
                        if (!(ws[k] > 0) || j >= joints.size() || joints[j] < 0) continue;
                        const Bone& bone_at = rest[static_cast<std::size_t>(joints[j])];
                        const Vec3 local = j < binds.size() ? bound(binds[j], at) : at;
                        sum = add(sum, mul(add(bone_at.t, qrotate(bone_at.r, mul(bone_at.s, local))), ws[k]));
                        all += ws[k];
                        if (ws[k] > most) most = ws[k], bone = joints[j];
                    }
                };
                follow(prim.joints, prim.weights);
                follow(prim.joints1, prim.weights1);
                out.corners.push_back(all > 0 ? mul(sum, 1 / all) : at);
                out.bones.push_back(bone);
            }
            for (const std::uint32_t i : prim.indices) out.triangles.push_back(first + i);
        }
    }
    out.skinned = out.triangles.size();
    // a plate or a bag that hangs on a bone as it is
    for (const assets::NodeData& node : model.nodes) {
        if (mesh_of(node) == nullptr || node.skin >= 0) continue;
        Bone at{};
        const assets::NodeData* n = &node;
        int bone = -1;
        for (std::size_t up = 0; n != nullptr && bone < 0 && up <= model.nodes.size(); ++up) {
            bone = sk.find(n->name);
            const Bone own{{n->translation.x, n->translation.y, n->translation.z}, {n->rotation.x, n->rotation.y, n->rotation.z, n->rotation.w}, {n->scale.x, n->scale.y, n->scale.z}};
            at = compose(bone >= 0 ? rest[static_cast<std::size_t>(bone)] : own, at);
            n = node_at(n->parent);
        }
        if (bone < 0) continue;
        for (const assets::MeshPrimitive& prim : mesh_of(node)->primitives) {
            const auto first = static_cast<std::uint32_t>(out.corners.size());
            for (const assets::Vec3& v : prim.positions) out.corners.push_back(add(at.t, qrotate(at.r, mul(at.s, Vec3{v.x, v.y, v.z})))), out.bones.push_back(bone);
            for (const std::uint32_t i : prim.indices) out.triangles.push_back(first + i);
        }
    }
    return out;
}

namespace {
struct Ray { Vec3 from{}, way{}; };
using Hits = std::vector<std::pair<float, int>>;  // how far, and the bone the skin goes with
// Where a ray leaves the last skin of the first body it meets: what lies less than `close` behind one skin, as cloth does, belongs to it. Below 0 without any.
float way_out(const BodySkin& skin, const std::vector<char>& counts, const Ray& ray, float farthest, float close, std::size_t triangles, Hits& hits) {
    hits.clear();
    for (std::size_t t = 0; t + 2 < triangles; t += 3) {
        const std::uint32_t i = skin.triangles[t], j = skin.triangles[t + 1], k = skin.triangles[t + 2];
        if (skin.bones[i] < 0 || counts[static_cast<std::size_t>(skin.bones[i])] == 0) continue;
        const Vec3 a = skin.corners[i], e1 = sub(skin.corners[j], a), e2 = sub(skin.corners[k], a), h = cross(ray.way, e2);
        const float det = dot(e1, h);
        if (std::abs(det) < 1e-12f) continue;
        const Vec3 s = sub(ray.from, a), q = cross(s, e1);
        const float u = dot(s, h) / det, v = dot(ray.way, q) / det, far = dot(e2, q) / det;
        if (u >= -1e-5f && v >= -1e-5f && u + v <= 1 + 1e-5f && far > 0 && far < farthest) hits.emplace_back(far, skin.bones[i]);
    }
    if (hits.empty()) return -1;
    std::sort(hits.begin(), hits.end());
    std::size_t last = 0;
    while (last + 1 < hits.size() && hits[last + 1].first - hits[last].first < close) ++last;
    hits.resize(last + 1);
    return hits.back().first;
}
// The highest skin under a palm around the ray, for a hand lies on what stands out; what stands out by `higher` more is another part of the body. `met`: all
// the skins there, that in the middle first. `thinner`: by how much the hand is thinner there than at its thickest place, so that much nearer it comes.
using Palm = std::array<float, 5>;  // in the middle, to the fingers, to the wrist, to one side and to the other
float under_a_palm(const BodySkin& skin, const std::vector<char>& counts, const Ray& ray, Vec3 along, float leg, float close, float higher, std::size_t triangles, Hits& hits, Hits* met = nullptr, const Palm* thinner = nullptr, Palm* each = nullptr) {
    const float wide = 0.03f * leg;
    const Vec3 across = cross(ray.way, along);
    const std::array<Vec3, 5> beside{Vec3{}, mul(along, wide), mul(along, -wide), mul(across, wide), mul(across, -wide)};
    float middle = -1, out = -1;
    if (met != nullptr) met->clear();
    for (std::size_t i = 0; i < beside.size(); ++i) {
        const float far = way_out(skin, counts, {add(ray.from, beside[i]), ray.way}, 0.4f * leg, close, triangles, hits), less = thinner != nullptr ? (*thinner)[i] : 0.0f;
        if (each != nullptr) (*each)[i] = far;
        if (i == 0) middle = far;
        if (middle < 0) return middle;
        if (far < 0 || (i > 0 && far >= middle + higher)) continue;
        out = std::max(out, far - less);
        if (met != nullptr) for (auto h = hits.rbegin(); h != hits.rend(); ++h) met->emplace_back(h->first - less, h->second);
    }
    return out;
}
}  // namespace

void measure_skin(const BodySkin& skin, Avatar& avatar) {
    avatar.skin.clear();
    const Skeleton& sk = avatar.skeleton;
    if (skin.triangles.empty() || sk.size() == 0) return;
    const FullBodyRig roles(sk, &avatar);
    std::vector<GaitLeg> legs;
    for (const auto foot : {FullBodyRig::LeftFoot, FullBodyRig::RightFoot}) if (roles.bones[foot] >= 0 && roles.bones[FullBodyRig::Hips] >= 0) legs.push_back(gait_leg(sk, roles.bones[FullBodyRig::Hips], roles.bones[foot]));
    BodyRig rig = body_rig(sk, roles, legs);
    if (rig.hips < 0 || !(rig.leg > 0)) return;
    const auto below = [&](int bone, int root) {
        for (; bone >= 0 && root >= 0; bone = sk.parents[static_cast<std::size_t>(bone)]) if (bone == root) return true;
        return false;
    };
    Hits hits, met;
    std::vector<char> counts(sk.size(), 0);
    const auto keep = [&](const auto& which) { for (std::size_t b = 0; b < counts.size(); ++b) counts[b] = which(static_cast<int>(b)) ? 1 : 0; };
    // the hand alone: what it carries hangs on bones of its own, fingers have slots
    std::array<float, 2> palms{};
    std::array<Palm, 2> thinner{};
    for (std::size_t i = 0; i < 2; ++i) {
        const BodyArm& a = rig.arms[i];
        if (a.hand < 0) continue;
        std::vector<int> fingers;
        for (const SlotBinding& s : avatar.map) if (const int b = sk.find(s.bone); b >= 0 && b != a.hand && below(b, a.hand) && !s.slot.contains("Socket")) fingers.push_back(b);
        keep([&](int b) { return b == a.hand || std::ranges::any_of(fingers, [&](int f) { return below(b, f); }); });
        const Bone& hand = rig.rest[static_cast<std::size_t>(a.hand)];
        const Quat turned = qmul(hand.r, a.hand_axes);
        const Vec3 along = qrotate(turned, {1, 0, 0});
        palms[i] = std::max(0.0f, under_a_palm(skin, counts, {add(hand.t, mul(along, a.palm)), qrotate(turned, {0, 1, 0})}, along, rig.leg, 0.03f * rig.leg, 0.02f * rig.leg, skin.skinned, hits, nullptr, nullptr, &thinner[i]));
        for (float& at : thinner[i]) at = std::clamp(palms[i] - at, 0.0f, palms[i]);
        std::swap(thinner[i][3], thinner[i][4]);  // laid on a body the hand looks the other way
    }
    if (palms[0] > 0 || palms[1] > 0) avatar.skin.push_back({"Palm", palms[0], palms[1], {}});
    std::vector<char> on_trunk(sk.size(), 0);
    for (int b = rig.spine.empty() ? rig.hips : rig.spine.back(); b >= 0 && below(b, rig.hips); b = sk.parents[static_cast<std::size_t>(b)]) on_trunk[static_cast<std::size_t>(b)] = 1;
    for (std::size_t p = 0; p < kBodyPlaces; ++p) {
        const auto place = static_cast<BodyPlace>(p);
        const bool on_an_arm = place >= BodyPlace::LeftShoulder && place <= BodyPlace::RightUpperArm;
        keep([&](int b) { return std::ranges::none_of(rig.arms, [&](const BodyArm& a) { return below(b, on_an_arm ? a.lower : a.upper); }); });
        // over trunk and legs nothing else of the body lies in the way: the outermost skin counts, however wide a coat is
        const bool clear = place <= BodyPlace::LowerBack || place >= BodyPlace::LeftThigh;
        const float close = (clear ? 0.4f : 0.06f) * rig.leg, higher = (clear ? 0.06f : 0.02f) * rig.leg;
        std::array<float, 2> out{};
        std::vector<BodyRig::Skin> bends;
        for (std::size_t arm = 0; arm < 2; ++arm) {
            BodySpot spot;
            if (!body_spot(sk, rig, arm, place, spot)) continue;
            out[arm] = std::max(0.0f, under_a_palm(skin, counts, {spot.base, spot.normal}, spot.along, rig.leg, close, higher, skin.triangles.size(), hits, &met, clear ? nullptr : &thinner[arm]));
            for (auto [far, bone] : met) {
                while (bone >= 0 && on_trunk[static_cast<std::size_t>(bone)] == 0) bone = sk.parents[static_cast<std::size_t>(bone)];
                if (bone < 0 || far < out[arm] - 0.1f * rig.leg) continue;
                auto it = std::ranges::find(bends, bone, &BodyRig::Skin::bone);
                if (it == bends.end()) it = bends.insert(bends.end(), {bone, {}});
                it->out[arm] = std::max(it->out[arm], far);
            }
        }
        if (place > BodyPlace::LowerBack || bends.empty()) {
            if (out[0] > 0 || out[1] > 0) avatar.skin.push_back({std::string(body_place_name(place)), out[0], out[1], {}});
            continue;
        }
        for (const BodyRig::Skin& s : bends) avatar.skin.push_back({std::string(body_place_name(place)), s.out[0], s.out[1], sk.names[static_cast<std::size_t>(s.bone)]});
    }
}

}  // namespace jage::animation

JAGE_FP_STRICT_END
