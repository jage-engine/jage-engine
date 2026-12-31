#pragma once
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/terrain/region.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// An area's heights, paint and holes laid down elsewhere, turned and scaled (manual 42, "Copying areas").
namespace jage::terrain {

struct CopySpec {
    Region rect;                                 // the source while `polygon` has no outline
    Polygon polygon;                             // its falloffs are metres at the target
    double target_x = 0, target_z = 0;           // where the middle of the source's bounds lands, in global samples
    double angle = 0;                            // degrees from +x towards +z, as a stamp's rotation
    double scale = 1;                            // of the ground plan; heights keep their metres
    float height_offset = 0;                     // metres on every copied height
    bool fit_edge = false;                       // the offset that brings the copy's edge onto the target's ground, in the mean
    float falloff = 0;                           // metres the edge fades inward at the target; or the polygon's falloff_in, not both
    Falloff falloff_curve = Falloff::Smooth;
    StampBlend blend = StampBlend::Replace;      // of heights; paint and holes are laid over by the edge's weight
    float strength = 1;
    bool heights = true, paint = true, holes = true;
};

struct CopyTransform {
    double src_x = 0, src_z = 0, dst_x = 0, dst_z = 0;  // the pivots, in global samples
    double cosine = 1, sine = 0, scale = 1;
    int quarters = 0;                            // whole quarter turns, exact; -1 at any other angle
    [[nodiscard]] Point2 to_target(double x, double z) const noexcept;
    [[nodiscard]] Point2 to_source(double x, double z) const noexcept;
};

// Something standing in the source, in global samples: the ground under it before the copy, and under its place in the target after it.
struct CopyPoint {
    double x = 0, z = 0;
    bool had_ground = false, has_ground = false;
    float before = 0, after = 0;
    float change = 0;  // of the ground there by the soft edge and the blend, against the area laid down alone
};

struct CopyResult {
    StrokeEdit edit;
    CopyTransform transform;
    double height_offset = 0;                    // what the heights moved by: the spec's, or the fitted one
    std::uint64_t heights = 0, paint = 0, holes = 0;  // changed samples and quads
};

// Asked before each tile: what the copy does, and how far it is. False stops it with the error "cancelled"; nothing is written either way.
using CopyProgress = std::function<bool(std::string_view step, std::uint64_t done, std::uint64_t total)>;

[[nodiscard]] bool check_copy(const scene::WorldTerrain& terrain, const scene::WorldGrid& grid, const CopySpec& spec, CopyTransform& transform, std::string& error);
[[nodiscard]] std::vector<Point2> copied_ring(const CopyTransform& transform, std::span<const Point2> ring);
// The spec's target moved by less than a sample, so that a whole quarter turn at scale 1 lays samples onto samples; as it was at any other pose.
[[nodiscard]] Point2 copy_target_on_samples(const CopyTransform& transform) noexcept;
[[nodiscard]] bool in_copy_source(const CopySpec& spec, double x, double z) noexcept;
// Reads the whole source, then computes the target tile by tile; writes nothing. `points` lie in the source and get their grounds.
[[nodiscard]] bool prepare_copy(std::string_view world_directory, const scene::WorldTerrain& terrain, const scene::WorldGrid& grid, const CopySpec& spec, CopyResult& out,
                                std::string& error, const platform::ResolvedRoot* root = nullptr, std::span<CopyPoint> points = {}, const CopyProgress& progress = {});

}  // namespace jage::terrain

JAGE_FP_STRICT_END
