#pragma once

#include <map>
#include "jage/assets/mesh.hpp"
#include "jage/assets/texture.hpp"

namespace jage::assets {

inline constexpr unsigned kMinSilhouettePercent = 90;
[[nodiscard]] unsigned silhouette_percent(const MeshPrimitive& full, const MeshPrimitive& coarse);

struct MeshHead {
    core::Sha256 source;
    std::vector<std::uint64_t> covers;
    std::vector<MeshBlob> parts;
    bool reverse = false;
};
using ModelHead = std::map<std::uint64_t, MeshHead>;
[[nodiscard]] std::vector<std::uint8_t> write_head(const ModelHead& model);
[[nodiscard]] bool read_head(std::span<const std::uint8_t> bytes, ModelHead& model);

enum class HeadPolicy : std::uint8_t { Auto, Always, Never };

[[nodiscard]] HeadPolicy head_policy(const core::json::Value& settings) noexcept;
[[nodiscard]] std::string_view head_exclusion(const MeshPrimitive& part, MaterialData::Alpha alpha, HeadPolicy policy, std::string_view name);
// Empty means usable. Both primitives must already exist.
[[nodiscard]] std::string_view omit_head(const MeshPrimitive& full, const MeshPrimitive* coarse,
                                        MaterialData::Alpha alpha, HeadPolicy policy, std::string_view name);
[[nodiscard]] bool read_texture_head(std::span<const std::uint8_t> bytes, TextureHead& head, TextureBlob& tail);
[[nodiscard]] std::vector<std::uint8_t> texture_head(const TextureBlob& chain);

}  // namespace jage::assets
