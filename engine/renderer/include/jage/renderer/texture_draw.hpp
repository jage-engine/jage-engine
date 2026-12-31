#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/schema/types.hpp"

// Draw-into-texture operations on the render graph (manual chapter 15, "Drawing into textures").
namespace jage::renderer {

class Renderer;

enum class TextureDrawKind : std::uint8_t { Clear = 0, Brush = 1, Stamp = 2 };

enum class TextureBlendMode : std::uint8_t {
    Alpha = 0,     // premultiplied Porter-Duff Over: src + dst * (1 - src.a)
    Additive = 1,  // RGB: src + dst, Alpha: src.a + dst.a * (1 - src.a)
    Erase = 2,     // destination-out: dst * (1 - src.a)
    Max = 3,       // per-channel max(src, dst)
    Multiply = 4,  // lerp(dst.rgb, dst.rgb * src_rgb, a); preserves dst.a
    Replace = 5,   // overwrite inside binary shape/mask with hardware blend disabled
    Min = 6,       // per-channel min(dst.rgb, src_rgb) where covered; preserves dst.a
};

enum class TextureMaskChannel : std::uint8_t {
    Alpha = 0,          // mask.a
    Red = 1,            // mask.r
    Luma = 2,           // Rec.709 luminance of mask.rgb
    InvertedAlpha = 3,  // 1 - mask.a
    InvertedRed = 4,    // 1 - mask.r
};

struct TextureClipRect {
    std::int32_t x = 0, y = 0;
    std::uint32_t width = 0, height = 0;
};

struct TextureStrokePoint {
    schema::Vec2 position{0, 0};
    float radius = 8.0f;
    float pressure = 1.0f;
};

struct TextureDrawOp {
    TextureDrawKind kind = TextureDrawKind::Brush;
    TextureBlendMode blend = TextureBlendMode::Alpha;
    TextureMaskChannel mask_channel = TextureMaskChannel::Alpha;
    bool has_clip = false;
    std::uint64_t source_texture = 0;  // stamp source or optional brush tip texture; 0 none
    std::uint64_t mask_texture = 0;    // optional canvas-space mask texture; 0 none
    schema::Color color{1, 1, 1, 1};   // linear RGBA color or stamp tint
    schema::Vec2 start{0, 0};          // brush start px | stamp center px
    schema::Vec2 end{0, 0};            // brush end px | stamp size px
    float radius_start = 8.0f;         // brush start radius px
    float radius_end = 8.0f;           // brush end radius px
    float pressure_start = 1.0f;       // brush start pressure 0..1
    float pressure_end = 1.0f;         // brush end pressure 0..1
    schema::Vec4 uv_rect{0, 0, 1, 1};  // stamp source UV sub-rect (u0, v0, du, dv)
    float hardness = 1.0f;             // brush hardness 0..1
    float rotation_radians = 0.0f;     // clockwise rotation in top-down pixel space
    TextureClipRect clip{};

    [[nodiscard]] static TextureDrawOp make_clear(const schema::Color& color, std::uint64_t mask_texture = 0,
                                                  TextureMaskChannel mask_channel = TextureMaskChannel::Alpha,
                                                  const TextureClipRect* clip = nullptr,
                                                  TextureBlendMode blend = TextureBlendMode::Replace) noexcept {
        TextureDrawOp op;
        op.kind = TextureDrawKind::Clear;
        op.blend = blend;
        op.mask_channel = mask_channel;
        op.mask_texture = mask_texture;
        op.color = color;
        if (clip != nullptr) { op.has_clip = true; op.clip = *clip; }
        return op;
    }

    [[nodiscard]] static TextureDrawOp make_brush(const schema::Vec2& start, const schema::Vec2& end,
                                                  float radius_start, float radius_end,
                                                  float pressure_start, float pressure_end,
                                                  const schema::Color& color, float hardness = 1.0f,
                                                  TextureBlendMode blend = TextureBlendMode::Alpha,
                                                  std::uint64_t tip_texture = 0, float rotation_radians = 0.0f,
                                                  std::uint64_t mask_texture = 0,
                                                  TextureMaskChannel mask_channel = TextureMaskChannel::Alpha,
                                                  const TextureClipRect* clip = nullptr) noexcept {
        TextureDrawOp op;
        op.kind = TextureDrawKind::Brush;
        op.blend = blend;
        op.mask_channel = mask_channel;
        op.source_texture = tip_texture;
        op.mask_texture = mask_texture;
        op.color = color;
        op.start = start;
        op.end = end;
        op.radius_start = radius_start;
        op.radius_end = radius_end;
        op.pressure_start = pressure_start;
        op.pressure_end = pressure_end;
        op.hardness = hardness;
        op.rotation_radians = rotation_radians;
        if (clip != nullptr) { op.has_clip = true; op.clip = *clip; }
        return op;
    }

    [[nodiscard]] static TextureDrawOp make_stamp(std::uint64_t source_texture, const schema::Vec2& center,
                                                  const schema::Vec2& size, float rotation_radians = 0.0f,
                                                  const schema::Vec4& uv_rect = {0, 0, 1, 1},
                                                  const schema::Color& tint = {1, 1, 1, 1},
                                                  TextureBlendMode blend = TextureBlendMode::Alpha,
                                                  std::uint64_t mask_texture = 0,
                                                  TextureMaskChannel mask_channel = TextureMaskChannel::Alpha,
                                                  const TextureClipRect* clip = nullptr) noexcept {
        TextureDrawOp op;
        op.kind = TextureDrawKind::Stamp;
        op.blend = blend;
        op.mask_channel = mask_channel;
        op.source_texture = source_texture;
        op.mask_texture = mask_texture;
        op.color = tint;
        op.start = center;
        op.end = size;
        op.uv_rect = uv_rect;
        op.rotation_radians = rotation_radians;
        if (clip != nullptr) { op.has_clip = true; op.clip = *clip; }
        return op;
    }
};

// Structured API description shared by the CLI command `jage texture-draw api` and the editor/MCP command `texture.draw.api`.
[[nodiscard]] core::json::Value texture_formats_json();
[[nodiscard]] bool render_texture_info(std::string_view file, core::json::Value& info, std::string& error);
[[nodiscard]] core::json::Value texture_draw_api_json();

// The material-draw API (Renderer::blit with a material, Renderer::draw_mesh_into) for `jage material-draw api` and `texture.material.api`.
[[nodiscard]] core::json::Value material_draw_api_json();

}  // namespace jage::renderer
