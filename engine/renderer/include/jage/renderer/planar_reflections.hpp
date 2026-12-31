// Placed mirrors: a planar probe's mirrored camera, its clip plane and the record surfaces read it by (manual 15, "Planar reflection probes").
#pragma once
#include <array>
#include <cstdint>
#include <optional>

#include "jage/renderer/extract.hpp"
#include "jage/renderer/reflection_probes.hpp"

namespace jage::renderer {

inline constexpr float kPlanarProbeRecord = 1e9f;                     // GpuReflectionProbe::box_min[3] of a planar record on the CPU; the shaders get the negated inverse scale there
inline constexpr std::uint32_t kPlanarProbeMips = 4;                  // the picture and three blurred levels; the record's other three rows hold the lookup
inline constexpr std::uint64_t kPlanarProbeId = 0x8000000000000000u;  // set in the id a planar probe has in the atlas and the readback

struct MirrorPlane {
    schema::Vec3 normal{0, 1, 0};
    schema::Vec3 point{};
};
// The plane through the probe with its entity's up axis as the normal; none for a degenerate rotation.
[[nodiscard]] std::optional<MirrorPlane> mirror_plane(const ExtractedPlanarProbe& probe) noexcept;
// The camera seen in the mirror: a rigid transform, its picture flipped along x.
[[nodiscard]] ExtractedCamera mirrored_camera(const ExtractedCamera& camera, const MirrorPlane& plane) noexcept;
// A perspective projection whose near plane is `plane` (view space, visible where the dot with (p, 1) is positive).
[[nodiscard]] Mat4 oblique_projection(const Mat4& projection, const schema::Vec4& plane) noexcept;
// Rows whose dots with a world direction give u * w, v * w and w in the mirrored picture.
[[nodiscard]] std::array<std::array<float, 4>, 3> mirror_lookup(const Mat4& view, const Mat4& projection) noexcept;
void planar_record(GpuReflectionProbe& record, const std::array<std::array<float, 4>, 3>& lookup) noexcept;

// A planar probe the frame shows: its box as a probe of the atlas, and whether the frame draws its picture.
struct PlanarFrame {
    ExtractedPlanarProbe probe;
    MirrorPlane plane;
    ExtractedReflectionProbe box;
    std::uint32_t side = 0;
    bool due = false, moved = false;  // `moved`: the atlas gave it new squares
};
struct PlanarGpu {
    std::array<std::array<float, 4>, 3> lookup{};
    std::uint64_t frame = 0;
    std::uint32_t side = 0;
    bool drawn = false;       // the atlas holds a picture of it
    float inverse_scale = 1;  // of the picture the atlas holds
};

}  // namespace jage::renderer
