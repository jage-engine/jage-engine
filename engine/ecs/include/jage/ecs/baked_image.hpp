#pragma once

#include <memory>
#include <span>

#include "jage/ecs/ecs.hpp"

namespace jage::ecs {

// The chunks of `rows` that still map the bytes load_baked gave them keep `bytes` alive until they copy or empty: the rows may outlive their loader.
void keep_baked_image(World& world, std::span<const Entity> rows, const std::shared_ptr<const void>& bytes) noexcept;

// Checks the names' texts of a baked file and interns them under one lock, on any thread; false, with an Error, for a file load_baked refuses for its names.
[[nodiscard]] bool read_baked_names(std::span<const std::uint8_t> bytes);
// load_baked of bytes read_baked_names took: the load itself looks at no name's text and takes no lock for one.
[[nodiscard]] bool load_named_baked(World& world, std::span<const std::uint8_t> bytes, std::vector<Entity>* created);

}  // namespace jage::ecs
