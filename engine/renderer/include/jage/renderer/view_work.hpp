// source: own, manual 15 "View work"
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/renderer/math.hpp"

namespace jage::renderer {

struct ViewWork {
    using Count = std::uint64_t;
    struct Near {
        Count total = 0, within = 0, first = 0, size = 0, fixed = 0, demoted = 0, held = 0;
        void add(bool within_first, bool at_first, bool single, bool budget);
        [[nodiscard]] core::json::Value json() const;
    };
    struct Counts {
        Count triangles = 0, instances = 0, draws = 0, outside = 0;
        void add(const Counts& c);
    };
    using Key = std::tuple<std::string, std::string, std::uint32_t>;
    struct Mesh { Counts total; std::map<Key, Counts> rows; };
    enum Reason : std::uint32_t { Cold = 1, Camera = 2, Caster = 4, Wind = 8, Resize = 16, Record = 32, Interval = 64, Uncached = 128, MovingRefresh = 256 };
    // What a level draws: itself whole, the strips a step lets in, the rects that changed or sway, its moving tile
    enum Tile : std::uint32_t { Whole, Strip, Rect, Moving, kTiles };
    struct Part { Count drawn = 0, plants = 0, triangles = 0; };
    struct Ring {
        Counts total;
        std::array<Part, kTiles> parts{};
        Tile tile = Whole;             // the kind being counted
        std::uint32_t wind_bands = 0;  // the bands its swaying plants asked for
        Count masked_draws = 0, masked_triangles = 0;
        std::uint32_t reasons = 0, layers = 0, rects = 0, strips = 0;
        bool drawn = false;
    };
    struct Plant { std::uint32_t level = 0, count = 0; };
    struct Coverage { Count fragments = 0, tested = 0, survived = 0; };
    Frustum camera{};
    Near plants, trees;
    std::map<Count, std::pair<bool, bool>> tree_rules;
    std::vector<Plant> keys;
    std::vector<std::map<std::uint32_t, Counts>> terrain;
    std::vector<std::string> forward_pass;
    std::size_t coverage_end = 0;
    std::map<Key, Counts> rows;
    std::map<std::string, Mesh> meshes;
    std::map<std::pair<std::uint32_t, std::uint32_t>, Ring> sun;
    core::json::Object occlusion;
    std::string error;
    std::array<Coverage, 3> coverage{};
    Count pixels = 0;
    bool coverage_ready = false;

    void node(std::uint32_t& range, std::uint32_t level, const schema::Vec3& lo, const schema::Vec3& hi);
    void draw(std::string_view pass, std::string_view source, std::uint32_t level, std::string_view name, Counts counts, Ring* ring);
    [[nodiscard]] core::json::Value json(Count frame) const;
};

}  // namespace jage::renderer
