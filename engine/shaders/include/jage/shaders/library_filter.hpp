#pragma once
#include <algorithm>
#include <iterator>
#include <string_view>

#include "jage/shaders/compiler.hpp"

namespace jage::shaders {

// Library files without a WGSL form that a native host asks for: the passes no browser draws (manual 07, "Texture slots").
inline constexpr std::string_view kNoWgslSources[] = {
    "renderer/jage_gi_capture.slang", "renderer/jage_gi_trace.slang", "renderer/lit_history.slang", "renderer/reflections.slang",
    "renderer/reflections_filter.slang", "renderer/reflections_surface.slang", "renderer/upscaler_xess_inputs.slang",
};

// Whether a library file, named by its path below the library folder, has a form for the target.
[[nodiscard]] constexpr bool library_source_for_target(Target target, std::string_view file) noexcept {
    // empty in the slots profile, whose devices draw no mist, and the march's compute form, which they never ask for
    if (slots_only(target) && (file == "weather/mist.slang" || file == "weather/clouds_march.slang")) return false;
    if (target != Target::Wgsl) return true;
    return !file.starts_with("renderer/fsr3_") && std::ranges::find(kNoWgslSources, file) == std::ranges::end(kNoWgslSources);
}

}  // namespace jage::shaders
