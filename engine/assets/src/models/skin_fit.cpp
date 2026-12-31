#include "jage/assets/skin_fit.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <string_view>
#include <utility>

namespace jage::assets {
namespace {
float dot(Vec3 a, Vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
Vec3 cross(Vec3 a, Vec3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
Vec3 sub(Vec3 a, Vec3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
Vec3 over(Vec3 a, float n) { return {a.x / n, a.y / n, a.z / n}; }
Vec3 transform(const Mat4& m, Vec3 p) {
    return {m.m[0] * p.x + m.m[4] * p.y + m.m[8] * p.z + m.m[12], m.m[1] * p.x + m.m[5] * p.y + m.m[9] * p.z + m.m[13], m.m[2] * p.x + m.m[6] * p.y + m.m[10] * p.z + m.m[14]};
}
std::string_view leaf(std::string_view name) { return name.substr(name.find_last_of('/') + 1); }

// The value below which `share` of the area lies.
float quantile(std::vector<std::pair<float, float>>& rows, float share) {
    std::sort(rows.begin(), rows.end());
    float total = 0, sum = 0;
    for (const auto& row : rows) total += row.second;
    for (const auto& row : rows) if ((sum += row.second) >= share * total) return row.first;
    return rows.back().first;
}

// The direction the covariance `c` spreads most in, by power iteration, across `off` when that is given.
Vec3 widest(const float (&c)[3][3], const Vec3* off) {
    const int most = c[0][0] >= c[1][1] && c[0][0] >= c[2][2] ? 0 : c[1][1] >= c[2][2] ? 1 : 2;
    Vec3 v{most == 0 ? 1.0f : 0.02f, most == 1 ? 1.0f : 0.02f, most == 2 ? 1.0f : 0.02f};
    const auto across = [&](Vec3 a) {
        if (off == nullptr) return a;
        const float d = dot(a, *off);
        return Vec3{a.x - off->x * d, a.y - off->y * d, a.z - off->z * d};
    };
    if (off != nullptr && dot(across(v), across(v)) < 0.01f) v = std::abs(off->y) < 0.9f ? Vec3{0, 1, 0} : Vec3{1, 0, 0};
    v = across(v);
    v = over(v, std::sqrt(dot(v, v)));
    for (int i = 0; i < 64; ++i) {
        const Vec3 w = across({c[0][0] * v.x + c[0][1] * v.y + c[0][2] * v.z, c[1][0] * v.x + c[1][1] * v.y + c[1][2] * v.z, c[2][0] * v.x + c[2][1] * v.y + c[2][2] * v.z});
        const float len = std::sqrt(dot(w, w));
        if (!(len > 1e-20f)) break;
        v = over(w, len);
    }
    return v;
}
}  // namespace

bool skin_spots(Database& db, AssetId mesh, std::span<const std::string> bones, std::vector<std::vector<SkinSpot>>& spots, std::string& error, std::uint32_t skip) {
    std::vector<MeshPrimitive> parts;
    core::Sha256 hash;
    MeshSkin skin;
    if (!load_model_primitives(db, mesh, parts, hash, error) || !load_model_skin(db, mesh, skin, error)) return false;
    spots.resize(bones.size());
    struct Place { int bone = -1; std::size_t joint = 0; };
    std::vector<Place> places(skin.joints.size());
    for (std::size_t j = 0; j < places.size(); ++j) {
        auto k = static_cast<int>(j);
        for (std::size_t depth = 0; depth <= places.size() && k >= 0; ++depth, k = skin.parents[static_cast<std::size_t>(k)]) {
            const auto joint = static_cast<std::size_t>(k);
            const auto it = std::find_if(bones.begin(), bones.end(), [&](const std::string& name) { return leaf(name) == leaf(skin.joints[joint]); });
            if (it == bones.end()) continue;
            places[j] = {static_cast<int>(it - bones.begin()), joint};
            break;
        }
    }
    for (std::size_t i = 0; i < parts.size(); ++i) {
        const auto& part = parts[i];
        if (i == skip || part.joints.size() != part.positions.size() * 4 || part.weights.size() != part.joints.size()) continue;
        std::vector<float> area(part.positions.size());
        for (std::size_t t = 0; t + 2 < part.indices.size(); t += 3) {
            const Vec3 a = part.positions[part.indices[t]];
            const Vec3 n = cross(sub(part.positions[part.indices[t + 1]], a), sub(part.positions[part.indices[t + 2]], a));
            for (std::size_t k = 0; k < 3; ++k) area[part.indices[t + k]] += std::sqrt(dot(n, n)) / 6;
        }
        for (std::size_t v = 0; v < part.positions.size(); ++v) {
            std::size_t most = v * 4;
            for (std::size_t k = 1; k < 4; ++k) if (part.weights[v * 4 + k] > part.weights[most]) most = v * 4 + k;
            const auto j = part.joints[most];
            if (j >= places.size() || places[j].bone < 0) continue;
            spots[static_cast<std::size_t>(places[j].bone)].push_back({transform(skin.inverse_bind[places[j].joint], part.positions[v]), area[v]});
        }
    }
    return true;
}

SkinSection skin_section(std::span<const SkinSpot> spots, float across, float around, const Vec3* way) {
    SkinSection s;
    for (const auto& spot : spots) {
        s.middle = {s.middle.x + spot.at.x * spot.area, s.middle.y + spot.at.y * spot.area, s.middle.z + spot.at.z * spot.area};
        s.area += spot.area;
    }
    if (!(s.area > 0)) return {};
    s.middle = over(s.middle, s.area);
    float c[3][3]{};
    for (const auto& spot : spots) {
        const Vec3 at = sub(spot.at, s.middle);
        const float d[] = {at.x, at.y, at.z};
        for (int i = 0; i < 3; ++i) for (int k = 0; k < 3; ++k) c[i][k] += d[i] * d[k] * spot.area;
    }
    s.way = way != nullptr ? *way : widest(c, nullptr);
    s.side = widest(c, &s.way);
    s.depth = cross(s.side, s.way);
    std::array<std::vector<std::pair<float, float>>, 6> rows;
    for (const auto& spot : spots) {
        const Vec3 d = sub(spot.at, s.middle);
        const float u = dot(d, s.side), v = dot(d, s.depth);
        rows[0].emplace_back(dot(d, s.way), spot.area);
        rows[1].emplace_back(std::abs(u), spot.area);
        rows[2].emplace_back(std::abs(v), spot.area);
        rows[3].emplace_back(std::sqrt(u * u + v * v), spot.area);
        rows[4].emplace_back(u, spot.area);
        rows[5].emplace_back(v, spot.area);
    }
    s.from = quantile(rows[0], 0.02f);
    s.to = quantile(rows[0], 0.98f);
    s.side_from = quantile(rows[4], 0.02f);
    s.side_to = quantile(rows[4], 0.98f);
    s.depth_from = quantile(rows[5], 0.02f);
    s.depth_to = quantile(rows[5], 0.98f);
    s.wide = quantile(rows[1], across);
    s.flat = quantile(rows[2], across);
    s.round = quantile(rows[3], around);
    return s;
}

}  // namespace jage::assets
