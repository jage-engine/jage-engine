#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <span>

#include "jage/ui/canvas.hpp"

namespace jage::editor {

struct PoseViewBone { int parent; float x, y, z; };
// What the two views have to hold: from the ground to the head, and to either side of the middle.
struct PoseViewReach { float low = 0, high = 0, side = 0; };

inline std::array<float, 2> pose_view_middle(std::span<const PoseViewBone> bones) {
    std::array<float, 2> at{};
    for (const PoseViewBone& b : bones) at[0] += b.z, at[1] += b.x;
    for (float& v : at) v /= static_cast<float>(std::max<std::size_t>(1, bones.size()));
    return at;
}
inline PoseViewReach pose_view_reach(std::span<const PoseViewBone> bones, PoseViewReach held = {1e30f, -1e30f, 0.1f}) {
    const std::array<float, 2> middle = pose_view_middle(bones);
    for (const PoseViewBone& b : bones) {
        held.low = std::min(held.low, b.y);
        held.high = std::max(held.high, b.y);
        held.side = std::max({held.side, std::fabs(b.z - middle[0]), std::fabs(b.x - middle[1])});
    }
    return held;
}

// A pose from its side (z, y) in the left half and from the front (x, y) in the right one, each whole within its half. `feet`: the two
// bones that stand on the ground, -1 without; `planted`: how firmly.
inline void paint_pose_views(ui::DrawList& out, const ui::Rect& r, std::span<const PoseViewBone> bones, const PoseViewReach& reach, std::array<std::int32_t, 2> feet = {-1, -1}, std::array<float, 2> planted = {}) {
    if (bones.empty()) return;
    constexpr float kEdge = 10;
    const float height = std::max(0.1f, reach.high - reach.low), half = r.width / 2;
    const float scale = std::max(1.0f, std::min((r.height - 2 * kEdge) / height, (half / 2 - kEdge) / std::max(0.1f, reach.side)));
    const float base = r.y + r.height / 2 + scale * height / 2;
    const std::array<float, 2> middle = pose_view_middle(bones);
    const ui::Color ink = ui::Color::rgba(0.85f, 0.9f, 1.0f, 1), ground = ui::Color::rgba(1, 1, 1, 0.18f), stands = ui::Color::rgba(0.37f, 0.85f, 0.45f, 1);
    const auto dot = [&](float x, float y, float size, const ui::Color& c) {
        const float round[4] = {size, size, size, size};
        out.rect(ui::Rect{x - size, y - size, 2 * size, 2 * size}, c, round);
    };
    for (int v = 0; v < 2; ++v) {
        const float left = r.x + half * static_cast<float>(v), cx = left + half / 2;
        const auto at = [&](const PoseViewBone& b) { return std::array<float, 2>{cx + ((v == 0 ? b.z : b.x) - middle[static_cast<std::size_t>(v)]) * scale, base - (b.y - reach.low) * scale}; };
        out.line(left + kEdge, base, left + half - kEdge, base, 1, ground);
        for (std::size_t i = 0; i < bones.size(); ++i) {
            if (bones[i].parent < 0 || static_cast<std::size_t>(bones[i].parent) >= bones.size()) continue;
            const PoseViewBone& parent = bones[static_cast<std::size_t>(bones[i].parent)];
            // from the ground up to the hips is the figure's origin and no limb
            if (parent.y < reach.low + 0.05f * height && (bones[i].y > parent.y + 0.3f * height || bones[i].y < reach.low + 0.02f * height)) continue;
            const std::array<float, 2> a = at(bones[i]), b = at(parent);
            out.line(a[0], a[1], b[0], b[1], 2, ink);
            dot(a[0], a[1], 2.5f, ink);
            dot(b[0], b[1], 2.5f, ink);
        }
        for (std::size_t f = 0; f < 2; ++f) {
            if (feet[f] < 0 || static_cast<std::size_t>(feet[f]) >= bones.size() || planted[f] <= 0.5f) continue;
            const std::array<float, 2> a = at(bones[static_cast<std::size_t>(feet[f])]);
            dot(a[0], a[1], 4.5f, stands);
            out.line(a[0] - 10, base, a[0] + 10, base, 3, stands);
        }
    }
}

}  // namespace jage::editor
