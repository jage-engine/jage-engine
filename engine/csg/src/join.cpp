#include "jage/csg/join.hpp"

#include <algorithm>
#include <numeric>

#include "boundary.hpp"
#include "jage/core/fp_strict.hpp"
#include "jage/core/profiler.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::csg {
namespace {

std::uint32_t root_of(std::vector<std::uint32_t>& up, std::uint32_t i) {
    while (up[i] != i) i = up[i] = up[up[i]];
    return i;
}

// Closed pieces that lie inside out are the hollows between the shells.
void drop_hollows(Shell& s) {
    const std::size_t vertices = s.values.size() / s.stride;
    std::vector<std::uint32_t> up(vertices);
    std::iota(up.begin(), up.end(), 0U);
    const auto tie = [&](std::uint32_t a, std::uint32_t b) {
        a = root_of(up, a);
        b = root_of(up, b);
        up[std::max(a, b)] = std::min(a, b);
    };
    for (std::size_t i = 0; i < s.same_from.size(); ++i) tie(s.same_from[i], s.same_to[i]);
    for (std::size_t t = 0; t + 2 < s.triangles.size(); t += 3) { tie(s.triangles[t], s.triangles[t + 1]); tie(s.triangles[t], s.triangles[t + 2]); }
    std::vector<double> volume(vertices, 0);
    const auto at = [&](std::uint32_t v, std::size_t k) { return s.values[static_cast<std::size_t>(v) * s.stride + k]; };
    for (std::size_t t = 0; t + 2 < s.triangles.size(); t += 3) {
        const std::uint32_t a = s.triangles[t], b = s.triangles[t + 1], c = s.triangles[t + 2];
        const double x = at(b, 1) * at(c, 2) - at(b, 2) * at(c, 1), y = at(b, 2) * at(c, 0) - at(b, 0) * at(c, 2), z = at(b, 0) * at(c, 1) - at(b, 1) * at(c, 0);
        volume[root_of(up, a)] += at(a, 0) * x + at(a, 1) * y + at(a, 2) * z;
    }
    std::size_t kept = 0;
    for (std::size_t t = 0; t * 3 + 2 < s.triangles.size(); ++t) {
        if (volume[root_of(up, s.triangles[3 * t])] < 0) continue;
        for (std::size_t k = 0; k < 3; ++k) s.triangles[3 * kept + k] = s.triangles[3 * t + k];
        s.marks[kept++] = s.marks[t];
    }
    s.triangles.resize(3 * kept);
    s.marks.resize(kept);
}

}  // namespace

bool join(std::span<const Shell> shells, Shell& out, std::string& error) {
    JAGE_PROFILE_ZONE("csg.join", "csg");
    out = {};
    if (shells.empty()) return true;
    const std::uint32_t stride = shells.front().stride;
    std::vector<detail::Owned> solids;
    std::vector<std::uint32_t> marks;
    for (std::size_t i = 0; i < shells.size(); ++i) {
        const Shell& s = shells[i];
        if (s.stride != stride || stride < 3 || s.values.size() % stride != 0 || s.marks.size() * 3 != s.triangles.size() || s.same_from.size() != s.same_to.size()) {
            error = "shell " + std::to_string(i) + ": its lists do not fit each other";
            return false;
        }
        detail::Mesh64 m;
        m.num_prop = stride;
        m.vert = s.values;
        m.tri = s.triangles;
        m.merge_from = s.same_from;
        m.merge_to = s.same_to;
        m.face_id.resize(s.marks.size());  // one for each triangle: what shares a number counts as one flat face and loses its places
        std::iota(m.face_id.begin(), m.face_id.end(), static_cast<std::uint32_t>(marks.size()));
        marks.insert(marks.end(), s.marks.begin(), s.marks.end());
        std::uint32_t id = 0;
        detail::Owned solid = detail::from_mesh(m, false, id, error);
        if (!solid) { error = "shell " + std::to_string(i) + ": " + error; return false; }
        solids.push_back(std::move(solid));
    }
    std::vector<const detail::Handle*> all;
    for (const detail::Owned& s : solids) all.push_back(s.get());
    const detail::Owned whole = detail::batch(all, detail::BoolOp::Add, error);
    if (!whole) return false;
    if (detail::is_empty(*whole)) return true;
    detail::Mesh64 m;
    if (!detail::to_mesh(*whole, m, error)) return false;
    out.stride = stride;
    if (m.num_prop != stride) { error = "the joined surface lost numbers of its vertices"; return false; }
    out.values = std::move(m.vert);
    out.triangles = std::move(m.tri);
    for (const std::uint32_t face : m.face_id) out.marks.push_back(marks[face]);
    out.same_from = std::move(m.merge_from);
    out.same_to = std::move(m.merge_to);
    drop_hollows(out);
    return true;
}

}  // namespace jage::csg

JAGE_FP_STRICT_END
