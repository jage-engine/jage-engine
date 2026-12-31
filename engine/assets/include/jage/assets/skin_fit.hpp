#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "jage/assets/mesh.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::assets {

// A piece of a character's skin and the surface it stands for.
struct SkinSpot {
    Vec3 at{};
    float area = 0;  // m2
};

// Adds a skinned mesh's vertices to `spots`, one list per name of `bones`: each to the joint it follows most or that joint's
// nearest ancestor among `bones`, in that joint's space. `skip` names a primitive to leave out.
[[nodiscard]] bool skin_spots(Database& db, AssetId mesh, std::span<const std::string> bones, std::vector<std::vector<SkinSpot>>& spots, std::string& error,
                              std::uint32_t skip = 0xffffffffu);

// The box around most of a piece of skin: `way` its longest direction, `side` the widest across that, `depth` the third.
struct SkinSection {
    Vec3 middle{}, way{0, 1, 0}, side{1, 0, 0}, depth{0, 0, 1};
    float from = 0, to = 0;    // along `way`
    float side_from = 0, side_to = 0, depth_from = 0, depth_to = 0;
    float wide = 0, flat = 0;  // half the extent along `side` and `depth`
    float round = 0;           // the distance from the line through `middle` along `way`
    float area = 0;            // 0: no skin
};
// `across` and `around` are the shares of the area within `wide` and `flat`, and within `round`; `way` fixes the direction.
[[nodiscard]] SkinSection skin_section(std::span<const SkinSpot> spots, float across, float around, const Vec3* way = nullptr);

}  // namespace jage::assets

JAGE_FP_STRICT_END
