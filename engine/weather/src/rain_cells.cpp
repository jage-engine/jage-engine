#include "rain_cells.hpp"

#include <algorithm>
#include <cmath>

#include "jage/core/hash.hpp"
#include "jage/core/saturate.hpp"

namespace jage::weather {
namespace {
std::uint32_t cell_key(std::uint32_t seed, std::uint32_t kind, std::int64_t x, std::int64_t y, std::int64_t z) {
    const std::int64_t place[3] = {x, y, z};
    return static_cast<std::uint32_t>(core::xxh64(place, sizeof(place), static_cast<std::uint64_t>(seed) << 8 | kind) >> 44);
}

// Every cell of a falling lattice that stands between two distances and in the picture
template <class Each>
void cells_round(const RainView& v, double side, double fall, double nearest, double furthest, float margin, Each&& each) {
    const double carried[3] = {v.carried[0], -fall * v.seconds, v.carried[1]};
    std::int64_t lo[3], hi[3];
    for (int k = 0; k < 3; ++k) {
        lo[k] = core::saturate_cast<std::int64_t>(std::floor((v.eye[k] - carried[k] - furthest) / side));
        hi[k] = core::saturate_cast<std::int64_t>(std::floor((v.eye[k] - carried[k] + furthest) / side));
    }
    const float s = static_cast<float>(side);
    for (std::int64_t y = lo[1]; y <= hi[1]; ++y)
        for (std::int64_t z = lo[2]; z <= hi[2]; ++z)
            for (std::int64_t x = lo[0]; x <= hi[0]; ++x) {
                const double corner[3] = {static_cast<double>(x) * side + carried[0], static_cast<double>(y) * side + carried[1], static_cast<double>(z) * side + carried[2]};
                double close = 0, away = 0;
                for (int k = 0; k < 3; ++k) {
                    const double d = v.eye[k] - corner[k], out = std::max({-d, 0.0, d - side}), far_side = std::max(std::fabs(d), std::fabs(d - side));
                    close += out * out;
                    away += far_side * far_side;
                }
                if (close > furthest * furthest || away < nearest * nearest || corner[1] > v.top) continue;
                const schema::Vec3 at{static_cast<float>(corner[0] - v.origin[0]), static_cast<float>(corner[1] - v.origin[1]), static_cast<float>(corner[2] - v.origin[2])};
                if (!v.frustum.intersects_box({at.x - margin, at.y - margin, at.z - margin}, {at.x + s + margin, at.y + s + margin, at.z + s + margin})) continue;
                each(at, x, y, z);
            }
}
}  // namespace

void see_rain(const RainView& v, RainSeen& out) {
    out.drops.clear();
    out.sheets.clear();
    out.count = 0;
    double drops = 0;
    for (std::uint32_t kind = 0; kind < kDropKinds.size() && v.rain > 0; ++kind) {
        const DropKind& d = kDropKinds[kind];
        const double side = static_cast<double>(d.side), from = static_cast<double>(d.from_mm), to = static_cast<double>(d.to_mm), rain = static_cast<double>(v.rain);
        const double many = (drops_over(rain, from) - drops_over(rain, to)) * side * side * side * static_cast<double>(v.density);
        const std::uint32_t blocks = std::min(core::saturate_cast<std::uint32_t>(std::ceil(many / kDropBlock)), 512u);
        cells_round(v, side, drop_fall(0.5 * (from + to)), 0, static_cast<double>(d.reach), 0.2f, [&](const schema::Vec3& at, std::int64_t x, std::int64_t y, std::int64_t z) {
            const std::uint32_t key = cell_key(v.seed, kind, x, y, z) << 12 | kind << 9;
            for (std::uint32_t b = 0; b < blocks; ++b) out.drops.push_back({{at.x, at.y, at.z}, key | b});
            drops += many;
        });
    }
    out.count = core::saturate_cast<std::uint32_t>(std::round(drops));
    if (v.sky == nullptr) return;
    const CloudSky& sky = *v.sky;
    const bool zoned = !sky.zones.empty(), placed = zoned || sky.weather.rain_from_clouds > 0;
    for (std::uint32_t octave = 0; octave < kSheetOctaves; ++octave) {
        const double scale = static_cast<double>(1u << octave), side = static_cast<double>(kSheetSide) * scale, from = static_cast<double>(kSheetFrom) * scale;
        cells_round(v, side, kSheetFall, from * static_cast<double>(kSheetFirst), from * static_cast<double>(kSheetLast), static_cast<float>(0.3 * side), [&](const schema::Vec3& at, std::int64_t x, std::int64_t y, std::int64_t z) {
            const std::uint32_t key = cell_key(v.seed, 8 + octave, x, y, z);
            if (octave >= kSheetWhole && static_cast<float>(key) >= v.density * 1048576.0f) return;  // the others are that much stronger
            if (placed) {
                // a sheet is dry where neither its middle nor a corner of its cell stands in the rain
                bool wet = false;
                for (int k = zoned ? 0 : 8; k < 9 && !wet; ++k) {
                    const float half = static_cast<float>(0.5 * side), px = k == 8 ? half : (k & 1) != 0 ? 2 * half : 0, py = k == 8 ? half : (k & 2) != 0 ? 2 * half : 0, pz = k == 8 ? half : (k & 4) != 0 ? 2 * half : 0;
                    const schema::Vec3d place{static_cast<double>(at.x + px) + v.origin[0], static_cast<double>(at.y + py) + v.origin[1], static_cast<double>(at.z + pz) + v.origin[2]};
                    wet = rain_here(sky, blend_zones_world(sky.weather, sky.zones, place), place) > 0;
                }
                if (!wet) return;
            } else if (!(sky.weather.rain > 0)) {
                return;
            }
            out.sheets.push_back({{at.x, at.y, at.z}, key << 12 | octave << 9});
        });
    }
}

}  // namespace jage::weather
