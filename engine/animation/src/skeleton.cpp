#include "jage/animation/skeleton.hpp"

#include <algorithm>
#include <functional>

#include "jage/core/hash.hpp"

namespace jage::animation {

int Skeleton::find(std::string_view name) const noexcept {
    for (std::size_t i = 0; i < names.size(); ++i) if (names[i] == name) return static_cast<int>(i);
    return -1;
}

std::uint64_t Skeleton::hash() const noexcept {
    std::uint64_t h = core::fnv1a64("jage-skeleton");
    for (std::size_t i = 0; i < names.size(); ++i) {
        h ^= core::fnv1a64(names[i]) + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
        h ^= static_cast<std::uint64_t>(static_cast<std::int64_t>(parents[i]) + 2) * 0x100000001b3ull;
    }
    return h;
}

void Skeleton::to_model(const Pose& local, Pose& model) const {
    model.resize(names.size());
    for (std::size_t i = 0; i < names.size(); ++i) {
        const Bone& b = i < local.size() ? local[i] : rest[i];
        model[i] = parents[i] < 0 ? b : compose(model[static_cast<std::size_t>(parents[i])], b);
    }
}

void Skeleton::to_matrices(const Pose& local, std::span<Mat4> out) const {
    Pose model;
    to_model(local, model);
    for (std::size_t i = 0; i < out.size() && i < model.size(); ++i) out[i] = matrix(model[i]);
}

std::vector<float> Skeleton::reach() const {
    Pose model;
    to_model(rest, model);
    std::vector<float> r(names.size(), 0.0f);
    for (std::size_t i = names.size(); i-- > 0;) {
        for (int p = parents[i]; p >= 0; p = parents[static_cast<std::size_t>(p)]) {
            const float d = length(sub(model[i].t, model[static_cast<std::size_t>(p)].t));
            r[static_cast<std::size_t>(p)] = std::max(r[static_cast<std::size_t>(p)], d);
        }
    }
    return r;
}

bool skeleton_from_model(const assets::Model& model, int skin, Skeleton& out, std::vector<int>& joint_bones, std::string& error) {
    const std::size_t n = model.nodes.size();
    std::vector<char> keep(n, skin < 0 ? 1 : 0);
    if (skin >= 0) {
        if (static_cast<std::size_t>(skin) >= model.skins.size()) { error = "no skin " + std::to_string(skin); return false; }
        for (const int j : model.skins[static_cast<std::size_t>(skin)].joints)
            for (int p = j; p >= 0 && static_cast<std::size_t>(p) < n && !keep[static_cast<std::size_t>(p)]; p = model.nodes[static_cast<std::size_t>(p)].parent) keep[static_cast<std::size_t>(p)] = 1;
    }
    // parent-first: depth-first from the roots in node order
    std::vector<int> order;
    std::function<void(int)> visit = [&](int i) {
        if (keep[static_cast<std::size_t>(i)]) order.push_back(i);
        for (const int c : model.nodes[static_cast<std::size_t>(i)].children) if (c >= 0 && static_cast<std::size_t>(c) < n) visit(c);
    };
    for (std::size_t i = 0; i < n; ++i) if (model.nodes[i].parent < 0) visit(static_cast<int>(i));
    std::vector<int> bone_of(n, -1);
    out = Skeleton{};
    for (const int i : order) {
        const assets::NodeData& nd = model.nodes[static_cast<std::size_t>(i)];
        bone_of[static_cast<std::size_t>(i)] = static_cast<int>(out.names.size());
        int parent = nd.parent;
        while (parent >= 0 && bone_of[static_cast<std::size_t>(parent)] < 0) parent = model.nodes[static_cast<std::size_t>(parent)].parent;
        out.names.push_back(nd.name);
        out.parents.push_back(parent >= 0 ? bone_of[static_cast<std::size_t>(parent)] : -1);
        out.rest.push_back(Bone{{nd.translation.x, nd.translation.y, nd.translation.z}, {nd.rotation.x, nd.rotation.y, nd.rotation.z, nd.rotation.w}, {nd.scale.x, nd.scale.y, nd.scale.z}});
    }
    joint_bones.clear();
    if (skin >= 0) for (const int j : model.skins[static_cast<std::size_t>(skin)].joints) joint_bones.push_back(j >= 0 && static_cast<std::size_t>(j) < n ? bone_of[static_cast<std::size_t>(j)] : -1);
    if (out.names.empty()) { error = "the model has no nodes for a skeleton"; return false; }
    return true;
}

std::vector<int> bind_names(const Skeleton& skeleton, std::span<const std::string> names) {
    std::vector<int> out;
    out.reserve(names.size());
    for (const std::string& n : names) {
        int b = skeleton.find(n);
        if (b < 0) {
            // a path ("Root/Hips/Spine") binds by its last name, the parents confirming where they are known
            const std::size_t slash = n.rfind('/');
            if (slash != std::string::npos) {
                const std::string_view leaf = std::string_view(n).substr(slash + 1);
                for (std::size_t i = 0; i < skeleton.size() && b < 0; ++i) {
                    if (skeleton.names[i] != leaf) continue;
                    std::string_view rest = std::string_view(n).substr(0, slash);
                    bool ok = true;
                    for (int p = skeleton.parents[i]; p >= 0 && !rest.empty() && ok; p = skeleton.parents[static_cast<std::size_t>(p)]) {
                        const std::size_t s2 = rest.rfind('/');
                        const std::string_view part = s2 == std::string_view::npos ? rest : rest.substr(s2 + 1);
                        ok = part == skeleton.names[static_cast<std::size_t>(p)];
                        rest = s2 == std::string_view::npos ? std::string_view{} : rest.substr(0, s2);
                    }
                    if (ok) b = static_cast<int>(i);
                }
            }
        }
        out.push_back(b);
    }
    return out;
}

}  // namespace jage::animation
