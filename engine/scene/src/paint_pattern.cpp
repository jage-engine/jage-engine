#include "jage/scene/paint_pattern.hpp"

#include <algorithm>
#include <cmath>
#include <numbers>

#include "jage/core/saturate.hpp"

namespace jage::scene::paint {
namespace {
constexpr std::array<double, 4> kRankFrom = {0, 1.0 / 64, 1.0 / 16, 1.0 / 4}, kRankTo = {1.0 / 64, 1.0 / 16, 1.0 / 4, 1};
constexpr std::uint64_t kKeyMark = std::uint64_t{1} << 52;  // no key is 0, and each is exact as a JSON number
std::int64_t floor_div(std::int64_t a, std::int64_t b) noexcept { const std::int64_t q = a / b; return a % b < 0 ? q - 1 : q; }
int phase(std::int64_t i, std::int64_t j) noexcept { return static_cast<int>((i % 3 + 3) % 3 * 3 + (j % 3 + 3) % 3); }
}  // namespace

std::uint64_t mix(std::uint64_t a, std::uint64_t b) noexcept {
    std::uint64_t h = a + 0x9E3779B97F4A7C15ull + b * 0xD6E8FEB86659FD93ull;
    h = (h ^ (h >> 30)) * 0xBF58476D1CE4E5B9ull;
    h = (h ^ (h >> 27)) * 0x94D049BB133111EBull;
    return h ^ (h >> 31);
}
double share_of(std::uint64_t hash) noexcept { return static_cast<double>(hash >> 40) / 16777216.0; }

Pattern::Pattern(std::uint32_t seed, Kind kind, float spacing)
    : seed_(seed), kind_(kind), spacing_(spacing), metres_(static_cast<double>(std::max(spacing, 0.05f)) / std::numbers::sqrt2 / static_cast<double>(kUnit)) {}

double Pattern::rank(std::uint32_t seed, std::uint64_t key) noexcept {
    const std::size_t level = static_cast<std::size_t>(key >> 50) & 3;
    return kRankFrom[level] + (kRankTo[level] - kRankFrom[level]) * share_of(mix(mix(seed, key), 1));
}

// Every point keeps its distance from those of the coarser levels and, in its own, from those of the cells whose turn came before.
bool Pattern::free(int level, std::int64_t i, std::int64_t j, std::int64_t x, std::int64_t z) {
    const std::int64_t own = cell(level), apart = 2 * own * own;
    const auto clear_of = [&](const Point& p) { return !p.taken || (p.x - x) * (p.x - x) + (p.z - z) * (p.z - z) >= apart; };
    for (int coarser = 0; coarser < level; ++coarser) {
        const std::int64_t c = cell(coarser), reach = own + own / 2;
        for (std::int64_t a = floor_div(x - reach, c); a <= floor_div(x + reach, c); ++a)
            for (std::int64_t b = floor_div(z - reach, c); b <= floor_div(z + reach, c); ++b) if (!clear_of(point(coarser, a, b))) return false;
    }
    const int turn = phase(i, j);
    for (std::int64_t a = i - 2; a <= i + 2; ++a)
        for (std::int64_t b = j - 2; b <= j + 2; ++b) if (phase(a, b) < turn && !clear_of(point(level, a, b))) return false;
    return true;
}

const Pattern::Point& Pattern::point(int level, std::int64_t i, std::int64_t j) {
    auto& known = known_[static_cast<std::size_t>(level)];
    const std::uint64_t at = static_cast<std::uint64_t>(i + kReach) << 32 | static_cast<std::uint32_t>(j + kReach);
    if (const auto it = known.find(at); it != known.end()) return it->second;
    Point p;
    const std::int64_t own = cell(level);
    const std::uint64_t base = mix(mix(seed_, static_cast<std::uint64_t>(kind_) * 8 + static_cast<std::uint64_t>(level)), at);
    for (int k = 0; k < kTries && !p.taken; ++k) {
        const std::uint64_t h = mix(base, static_cast<std::uint64_t>(k));
        const std::int64_t x = i * own + static_cast<std::int64_t>(h & static_cast<std::uint64_t>(own - 1));
        const std::int64_t z = j * own + static_cast<std::int64_t>(h >> 32 & static_cast<std::uint64_t>(own - 1));
        if (free(level, i, j, x, z)) p = {x, z, true};
    }
    return known.emplace(at, p).first->second;
}

void Pattern::in_box(double x0, double z0, double x1, double z1, double below, std::vector<Place>& out) {
    if (!(x0 <= x1 && z0 <= z1)) return;
    const double limit = static_cast<double>(kReach - 8) * static_cast<double>(kUnit) * metres_;
    x0 = std::max(x0, -limit); z0 = std::max(z0, -limit); x1 = std::min(x1, limit); z1 = std::min(z1, limit);
    if (!(x0 <= x1 && z0 <= z1)) return;
    for (int level = 0; level < kLevels; ++level) {
        if (kRankFrom[static_cast<std::size_t>(level)] >= below) break;
        auto& known = known_[static_cast<std::size_t>(level)];
        if (known.size() > (std::size_t{1} << 21)) known.clear();
        const std::int64_t c = cell(level);
        const auto units = [&](double metres) { return floor_div(core::saturate_cast<std::int64_t>(std::floor(metres / metres_)), c); };
        for (std::int64_t i = units(x0); i <= units(x1); ++i)
            for (std::int64_t j = units(z0); j <= units(z1); ++j) {
                const Point p = point(level, i, j);
                if (!p.taken) continue;
                Place place;
                place.x = static_cast<double>(p.x) * metres_;
                place.z = static_cast<double>(p.z) * metres_;
                if (place.x < x0 || place.x > x1 || place.z < z0 || place.z > z1) continue;
                place.key = kKeyMark | static_cast<std::uint64_t>(level) << 50 | static_cast<std::uint64_t>(kind_) << 48 |
                            static_cast<std::uint64_t>(i + kReach) << 24 | static_cast<std::uint64_t>(j + kReach);
                place.rank = rank(seed_, place.key);
                if (place.rank >= below) continue;
                place.kind = kind_;
                place.seed = seed_;
                place.spacing = spacing_;
                out.push_back(place);
            }
    }
}

bool Pattern::at(std::uint64_t key, double& x, double& z) {
    if ((key & kKeyMark) == 0 || (key >> 48 & 3) != static_cast<std::uint64_t>(kind_)) return false;
    const std::int64_t i = static_cast<std::int64_t>(key >> 24 & 0xFFFFFF) - kReach, j = static_cast<std::int64_t>(key & 0xFFFFFF) - kReach;
    if (std::abs(i) > kReach - 8 || std::abs(j) > kReach - 8) return false;
    const Point p = point(static_cast<int>(key >> 50 & 3), i, j);
    x = static_cast<double>(p.x) * metres_;
    z = static_cast<double>(p.z) * metres_;
    return p.taken;
}

}  // namespace jage::scene::paint
