#pragma once
#include <span>
#include <string_view>

#include "jage/assets/texture.hpp"

namespace jage::assets {
// Names the other files of a texture's pixels as what its import depends on: a change of one imports the texture again.
void observe_pixel_files(std::string_view relative, std::span<const PixelFile> files, ImportOutput& out);
}  // namespace jage::assets
