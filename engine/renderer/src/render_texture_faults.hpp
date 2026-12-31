// source: own, manual 15 "Render textures"

// Faults a test asks of the renderer's render textures: the memory a new one may hold.
#pragma once

#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::renderer::render_texture_faults {

// While on, every render texture the renderer makes holds `value` in each channel before its first clear, as a device's new memory may.
void fill_new_render_textures(bool on, float value = 0.0f) noexcept;

}  // namespace jage::renderer::render_texture_faults

JAGE_FP_STRICT_END
