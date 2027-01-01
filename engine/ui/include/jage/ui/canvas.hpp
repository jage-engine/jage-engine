#pragma once
#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/assets/vector.hpp"
#include "jage/core/lifetime.hpp"
#include "jage/ui/element.hpp"
#include "jage/ui/style.hpp"
#include "jage/ui/text_layout.hpp"

// The canvas draw list: backend-neutral vertices, indices and batches keyed by texture and scissor.
namespace jage::ui {

enum class DrawMode : std::uint32_t { Solid = 0, Image = 1, Text = 2, RoundedRect = 3, RoundedBorder = 4, BoxShadow = 5, LinearGradient = 6, RadialGradient = 7 };

struct GradientRamp {
    std::uint64_t key = 0;
    std::array<std::uint8_t, 256 * 4> rgba{};
};

struct CanvasVertex {
    float x, y;            // canvas pixels
    float u, v;            // texture coordinates (Image, Text) or local offset from the rect centre (rounded)
    std::uint32_t color;   // RGBA8, premultiplied by opacity
    float p0, p1, p2, p3;  // mode-specific: rounded: half width, half height, max radius, uniform border width (0: per side); text: sdf scale, outline width, shadow, outline rgb; image: offset from the rounded box's centre, its half width and height (0: no cut)
    std::uint32_t mode;
    float s0, s1, s2, s3;  // a rounded border's widths: top, right, bottom, left
    float r0, r1, r2, r3;  // per-corner radii: top-left, top-right, bottom-right, bottom-left
};
static_assert(sizeof(CanvasVertex) == 72, "CanvasVertex layout");

struct Scissor { std::int32_t x = 0, y = 0; std::uint32_t width = 0xFFFFFFFFu, height = 0xFFFFFFFFu; bool operator==(const Scissor& o) const noexcept { return x == o.x && y == o.y && width == o.width && height == o.height; } };
struct RoundedClip {
    float cx = 0, cy = 0, hw = 0, hh = 0;
    float rx[4] = {0, 0, 0, 0};
    float ry[4] = {0, 0, 0, 0};
    bool operator==(const RoundedClip& o) const noexcept {
        return cx == o.cx && cy == o.cy && hw == o.hw && hh == o.hh &&
               rx[0] == o.rx[0] && rx[1] == o.rx[1] && rx[2] == o.rx[2] && rx[3] == o.rx[3] &&
               ry[0] == o.ry[0] && ry[1] == o.ry[1] && ry[2] == o.ry[2] && ry[3] == o.ry[3];
    }
};
struct DrawBatch {
    std::uint64_t texture = 0;
    bool untextured = false;  // some of its quads sample no texture: they show while the texture is still on its way
    Scissor scissor;
    std::uint32_t rounded_clip_count = 0;
    RoundedClip rounded_clips[2];
    std::uint32_t first_index = 0, index_count = 0;
};  // texture 0: none

struct TextureRef { std::uint64_t key = 0; std::uint32_t width = 0, height = 0; };  // keys: FontFace::texture_key for atlases, image keys from the painter
struct MeshVertex { float x = 0, y = 0, u = 0, v = 0; Color tint{1, 1, 1, 1}; };  // canvas pixels, texture coordinates top-down
struct VectorStats { std::uint64_t paths = 0, vertices = 0; };  // vector paths drawn since the last clear and the vertices they made

// True when every pixel glyph of a pixel-face text is built at this scale (the missing ones asked for).
[[nodiscard]] bool pixel_glyphs_ready(const TextBlock& block, const FontSet& fonts, float font_size, float outline, float pixels_per_unit);

enum class ClipLimit : std::uint8_t { None = 0, Rotated = 1, Depth = 2 };

class DrawList {
    friend class Painter;
    const FontSet* paint_fonts_ = nullptr;
public:
    // The painter lends its font set for the duration of a custom paint callback.
    [[nodiscard]] const FontSet* paint_fonts() const noexcept { return paint_fonts_; }
    void clear();
    void wait_for_text() noexcept { text_waiting_ = true; }
    [[nodiscard]] bool text_waiting() const noexcept { return text_waiting_; }
    void push_clip(const Rect& r);     // intersects with the current clip
    void push_clip(const Rect& r, const float rx[4], const float ry[4], ClipLimit* limit = nullptr);  // scissor plus per-corner elliptical clip in layout pixels
    void pop_clip();
    void push_opacity(float o);
    void pop_opacity();
    // Scales what follows by (sx, sy), then rotates it by degrees clockwise, both about (cx, cy), on top of the current transform.
    void push_transform(float degrees, float sx, float sy, float cx, float cy);
    void pop_transform();
    [[nodiscard]] float opacity() const noexcept { return opacity_.empty() ? 1.0f : opacity_.back(); }
    // True when nothing inside `r` can show: it lies outside the current clip (never true under a transform).
    [[nodiscard]] bool clips_out(const Rect& r) const noexcept { return clips_out(r.x, r.y, r.x + r.width, r.y + r.height); }
    void rect(const Rect& r, const Color& fill, const float radii[4] = nullptr);
    void border(const Rect& r, const Color& color, const float widths[4], const float radii[4] = nullptr);
    // widths and colours per side (top, right, bottom, left); sides of different colours meet on the line from the outer to the inner corner, as in CSS
    void border(const Rect& r, const Color colors[4], const float widths[4], const float radii[4] = nullptr);
    void box_shadow(const Rect& r, const BoxShadow& shadow, const Color& fallback_color, const float radii[4] = nullptr);
    void gradient(const Rect& r, const BackgroundGradient& grad, const float radii[4] = nullptr);
    // `radii` (top-left, top-right, bottom-right, bottom-left) cut the image to the rounded `box` (r when null), as a background is cut to its element
    void image(const Rect& r, const TextureRef& tex, const Color& tint, float u0 = 0, float v0 = 0, float u1 = 1, float v1 = 1, const float radii[4] = nullptr, const Rect* box = nullptr);
    // nine-slice insets in texture pixels, drawn `scale` times as wide; negative insets are 0 and opposite ones wider than the texture share it
    void image_sliced(const Rect& r, const TextureRef& tex, const Color& tint, const float slice[4], float scale = 1, const float radii[4] = nullptr, const Rect* box = nullptr, SliceRepeat repeat_x = SliceRepeat::Stretch, SliceRepeat repeat_y = SliceRepeat::Stretch);
    // the same of a sub-rect of the texture (texels from its top-left corner), the insets from the sub-rect's edges: a sprite's border
    void image_sliced(const Rect& r, const TextureRef& tex, const Color& tint, const float slice[4], float scale, const Rect& sub, const float radii[4] = nullptr, const Rect* box = nullptr, SliceRepeat repeat_x = SliceRepeat::Stretch, SliceRepeat repeat_y = SliceRepeat::Stretch);
    // `pixels_per_unit`: screen pixels to a layout unit (0: unknown); a pixel face on whole pixels draws as bitmaps, rim first.
    void text(const TextBlock& block, const FontSet& fonts, float x, float y, const Color& color, float font_size, float outline = 0, const Color& outline_color = {}, bool shadow = false, const Color& shadow_color = {}, float shadow_dx = 1, float shadow_dy = 1,
              float pixels_per_unit = 0);
    void line(float x0, float y0, float x1, float y1, float width, const Color& color);
    void polyline(std::span<const float> points, float width, const Color& color, bool closed = false);  // x0 y0 x1 y1 ...
    void polygon(std::span<const float> points, const Color& color);  // filled, simple polygon (ear clipping)
    // Triangles of the caller's vertices, indices in threes; the texture (key 0: none) is multiplied by each vertex's tint.
    void mesh(std::span<const MeshVertex> vertices, std::span<const std::uint32_t> indices, std::uint64_t texture);
    // Target pixels per canvas unit before the transform (the document's pixel grid; 1 when unknown): sets the scale of vector paths.
    void set_pixels_per_unit(float pixels) noexcept { pixels_per_unit_ = pixels > 0 && pixels < 1e6f ? pixels : 1.0f; }
    // Vector paths, antialiased with a fringe of one target pixel and flattened within 0.1 pixel at the current transform; `clip`
    // (canvas units, before the transform) cuts the triangles exactly. False when the tessellator refuses the path (nothing drawn).
    bool fill_path(std::span<const assets::VecContour> contours, assets::VecFillRule rule, const Color& color, const Rect* clip = nullptr);
    bool stroke_path(std::span<const assets::VecContour> contours, const assets::VecStrokeStyle& style, const Color& color, const Rect* clip = nullptr);
    // The flattening tolerance of vector paths in canvas units at the current transform.
    [[nodiscard]] float vector_tolerance() const noexcept;
    [[nodiscard]] const VectorStats& vector_stats() const noexcept JAGE_LIFETIMEBOUND { return vector_stats_; }
    [[nodiscard]] const std::vector<CanvasVertex>& vertices() const noexcept JAGE_LIFETIMEBOUND { return vertices_; }
    [[nodiscard]] const std::vector<std::uint32_t>& indices() const noexcept JAGE_LIFETIMEBOUND { return indices_; }
    [[nodiscard]] const std::vector<DrawBatch>& batches() const noexcept JAGE_LIFETIMEBOUND { return batches_; }
    [[nodiscard]] const std::vector<GradientRamp>& gradient_ramps() const noexcept JAGE_LIFETIMEBOUND { return gradient_ramps_; }
    [[nodiscard]] std::size_t draw_count() const noexcept { return batches_.size(); }
    [[nodiscard]] std::size_t triangle_count() const noexcept { return indices_.size() / 3; }

private:
    void text_glyphs(std::span<const GlyphQuad> glyphs, const FontSet& fonts, float x, float y, const Color& color, float font_size, float outline, const Color& outline_color, bool shadow, const Color& shadow_color, float shadow_dx, float shadow_dy, float pixels_per_unit);
    // key 0 (nothing sampled) joins the running batch whatever its texture; a batch without a texture takes the first one asked for
    DrawBatch& batch_for(std::uint64_t texture) JAGE_LIFETIMEBOUND;
    [[nodiscard]] bool clips_out(float x0, float y0, float x1, float y1) const noexcept;
    void quad(const CanvasVertex& a, const CanvasVertex& b, const CanvasVertex& c, const CanvasVertex& d, std::uint64_t texture, bool split_bd = false);
    std::uint32_t premultiply(const Color& c) const noexcept;
    std::vector<CanvasVertex> vertices_;
    std::vector<std::uint32_t> indices_;
    std::vector<DrawBatch> batches_;
    std::vector<GradientRamp> gradient_ramps_;
    struct ClipState { Scissor scissor; std::uint32_t rounded_count = 0; RoundedClip rounded[2]; };
    std::vector<ClipState> clips_;
    std::vector<float> opacity_;
    struct Affine { float a = 1, b = 0, c = 0, d = 1, tx = 0, ty = 0; };  // x' = a x + c y + tx, y' = b x + d y + ty
    std::vector<Affine> transforms_;
    void place(CanvasVertex& v) const noexcept;
    void device_scale(float& smallest, float& largest) const noexcept;  // target pixels per canvas unit along the transform's axes
    bool draw_vector(const Color& color, float alpha, const Rect* clip);
    float pixels_per_unit_ = 1;
    VectorStats vector_stats_;
    bool text_waiting_ = false;
    assets::VecTessellator tessellator_;
    assets::VecMesh vector_mesh_, vector_clipped_;
};

}  // namespace jage::ui
