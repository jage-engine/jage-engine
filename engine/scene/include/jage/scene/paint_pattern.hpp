#pragma once
#include <array>
#include <cstdint>
#include <unordered_map>
#include <vector>
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::scene::paint {

enum class Kind : std::uint8_t { Tree, Rock, Bush, Undergrowth };  // in the order in which they take their places

[[nodiscard]] std::uint64_t mix(std::uint64_t a, std::uint64_t b) noexcept;
[[nodiscard]] double share_of(std::uint64_t hash) noexcept;  // 0 to 1, without 1

// A place of the pattern; `rank`: the density from which on something stands there.
struct Place {
    std::uint64_t key = 0;
    double x = 0, z = 0, rank = 0;
    Kind kind = Kind::Tree;
    std::uint32_t seed = 0;
    float spacing = 0;  // of the pattern
};

// Points over the whole plane, none nearer to another than the spacing, the same on every machine; those below a rank are as evenly spread.
class Pattern {
public:
    Pattern(std::uint32_t seed, Kind kind, float spacing);
    void in_box(double x0, double z0, double x1, double z1, double below, std::vector<Place>& out);
    [[nodiscard]] bool at(std::uint64_t key, double& x, double& z);  // false for a key of none of its places
    [[nodiscard]] static double rank(std::uint32_t seed, std::uint64_t key) noexcept;

private:
    static constexpr int kLevels = 4, kTries = 10;
    static constexpr std::int64_t kUnit = 65536, kReach = std::int64_t{1} << 23;
    struct Point { std::int64_t x = 0, z = 0; bool taken = false; };
    [[nodiscard]] static std::int64_t cell(int level) noexcept { return kUnit << (kLevels - 1 - level); }
    [[nodiscard]] const Point& point(int level, std::int64_t i, std::int64_t j);
    [[nodiscard]] bool free(int level, std::int64_t i, std::int64_t j, std::int64_t x, std::int64_t z);
    std::uint32_t seed_;
    Kind kind_;
    float spacing_;
    double metres_;  // of one unit
    std::array<std::unordered_map<std::uint64_t, Point>, kLevels> known_;
};

}  // namespace jage::scene::paint

JAGE_FP_STRICT_END
