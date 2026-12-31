#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "jage/ecs/ecs.hpp"
#include "jage/vfx/vfx.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::vfx {

// FNV-1a over every emitter's particles and state, in entity order: replays and runs on two threads compare it.
[[nodiscard]] std::uint64_t state_hash(const ecs::World& world);

// The editor's GPU-free preview: particles and trails as soft discs seen from the front, RGBA8 rows; returns the particles drawn.
std::uint32_t preview_image(const ecs::World& world, std::uint32_t width, std::uint32_t height, std::vector<std::uint8_t>& rgba);
// A document subtree's VFX components as a particle asset; references to the subtree's `ids` become node references.
[[nodiscard]] ParticleAsset asset_from_document_nodes(std::string_view name, const std::vector<std::string>& ids, const std::vector<std::int32_t>& parents,
                                                      const std::vector<core::json::Value>& components);

}  // namespace jage::vfx

JAGE_FP_STRICT_END
