#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/animation/pose.hpp"
#include "jage/assets/model.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::animation {

// A rig: bones in parent-first order with their rest pose (manual chapter 32, "Skeletons").
struct Skeleton {
    std::vector<std::string> names;
    std::vector<int> parents;  // -1 for a root; always smaller than the bone's own index
    Pose rest;
    [[nodiscard]] std::size_t size() const noexcept { return names.size(); }
    [[nodiscard]] int find(std::string_view name) const noexcept;
    [[nodiscard]] std::uint64_t hash() const noexcept;  // names and parents
    // the model-space transforms of a local pose
    void to_model(const Pose& local, Pose& model) const;
    void to_matrices(const Pose& local, std::span<Mat4> out) const;
    // the length from a bone to its farthest descendant in the rest pose (error targets)
    [[nodiscard]] std::vector<float> reach() const;
};

// The skeleton of a model's skin: its joints and every ancestor up to the model root, parent first; `joint_bones` maps the
// skin's joint index to the bone. A skin of -1 takes every node of the model.
[[nodiscard]] bool skeleton_from_model(const assets::Model& model, int skin, Skeleton& out, std::vector<int>& joint_bones, std::string& error);

// Bone index of every name in `names` within `skeleton` (-1 when absent): how clips and meshes bind to a rig.
[[nodiscard]] std::vector<int> bind_names(const Skeleton& skeleton, std::span<const std::string> names);

}  // namespace jage::animation

JAGE_FP_STRICT_END
