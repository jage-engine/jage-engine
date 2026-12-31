#pragma once
#include "jage/roads/junction.hpp"
#include "jage/roads/line.hpp"

JAGE_FP_STRICT_BEGIN
namespace jage::roads {

struct StreetStyle {
    double gutter = 0.4, depth = 0.015, walk_fall = 0.02, joint = 1, seam = 0.008, radius = 0.016;
    double crossing = 4, low = 0.025, run = 1, passage = 0.8, refuge = 2, rise = 0.16, tread = 0.30;
    double drain = 0.32, every = 25, cover = 0.55, cover_every = 60, sink = 0.006;
    double line = 0.12, dash = 3, space = 6, stripe = 0.5, wait = 0.4, arrow = 3;
    double bay = 5, border = 0.15, gauge = 1.55, tyre = 0.24, age = 0.45, seed = 1;
    double patch_width = 0.9, patch_length = 1.3, crack_length = 0.92;
    double patch_every = 13, crack_every = 7, slab = 0.45;
};

enum class StreetMaterial : std::uint8_t { asphalt, stone, walk, parking, iron, paint, cycle, count };
enum class StreetDetail : std::uint8_t {
    plain, gutter, joint, round, step, border, grate, cover, centre, edge, wait, arrow, zebra, bay, bicycle, bus,
    track, patch, crack, stop
};

struct Wear {
    float driven = 0, turned = 0, stood = 0, age = 0, dirt = 0;
};

struct StreetVertex {
    // Metres relative to the whole-metre origin of the street.
    float x, y, z, u, v;
    Wear wear;
    std::uint32_t tint;
};

struct StreetBatch {
    std::vector<StreetVertex> vertices;
    std::vector<std::uint32_t> indices;
    std::vector<StreetDetail> details;
    std::vector<SurfaceStrip> source;
};

struct Inlet {
    XZ at;
    double height, width;
    bool cover;
};

struct Street {
    std::int64_t origin_x = 0, origin_y = 0, origin_z = 0;
    std::array<StreetBatch, static_cast<std::size_t>(StreetMaterial::count)> batches;
    std::vector<Inlet> inlets;
    [[nodiscard]] std::uint64_t mesh_bytes() const noexcept;
    [[nodiscard]] std::size_t triangles() const noexcept;
    [[nodiscard]] std::size_t draws() const noexcept;
};

struct StreetReview {
    std::vector<Thing> feet;
    std::vector<ThingAnswer> answers;
    std::vector<RoadContact> contacts;
    std::vector<std::string> arms;
};

enum class StreetLevel : std::uint8_t { near_view, strip };

[[nodiscard]] Street build_street(const Document& network, Kinds kinds, const Ground& ground, Problems& problems,
                                  StreetLevel level = StreetLevel::near_view);
[[nodiscard]] Street build_street(const Document& network, Kinds kinds, const Ground& ground, Problems& problems,
                                  StreetLevel level, StreetReview& review);
[[nodiscard]] Street build_street(const Junction& area, const JunctionSurface& surface, Problems& problems,
                                  StreetLevel level = StreetLevel::near_view);

}  // namespace jage::roads
JAGE_FP_STRICT_END
