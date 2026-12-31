#pragma once
// External frame image shader requests, shared by devices and the shader census so both derive one key.
#include "jage/rhi/rhi.hpp"
#include "jage/shaders/compiler.hpp"

#include <string_view>

namespace jage::rhi {

// `entry`: external_image.slang (vsConvert, fsConvert, fsBackground, fsBackgroundEncoded) or external_image_ycbcr.slang (vsConvertYCbCr, fsBackgroundYCbCr, fsBackgroundYCbCrEncoded).
[[nodiscard]] shaders::CompileRequest external_image_request(std::string_view entry, shaders::Target target);

}  // namespace jage::rhi
