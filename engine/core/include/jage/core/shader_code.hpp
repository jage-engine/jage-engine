#pragma once
#include <cstdint>

namespace jage::core {

enum class ShaderCode : std::uint8_t {
#define JAGE_SHADER_TARGET(id, value, code, code_value, ...) code = code_value,
#define JAGE_SHADER_VARIANT(...)
#include "jage/core/shader_targets.inc"
#undef JAGE_SHADER_VARIANT
#undef JAGE_SHADER_TARGET
};

// What a shader reads or writes a texture parameter as (manual 08, "The kind of a bound texture"); Unknown is not checked.
enum class TextureShape : std::uint8_t { Unknown, Texture2D, Texture2DArray, Texture3D, TextureCube, TextureCubeArray, Texture2DMS, Texture2DMSArray };
enum class TextureValue : std::uint8_t { Unknown, Float, Int, Uint };
struct TextureKind {
    TextureShape shape = TextureShape::Unknown;
    TextureValue value = TextureValue::Unknown;
    [[nodiscard]] constexpr bool operator==(const TextureKind&) const noexcept = default;
};

}  // namespace jage::core
