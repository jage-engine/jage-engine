#include "jage/player/annotate.hpp"

#include "annotate_digits.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

#include "jage/core/profiler.hpp"
#include "jage/core/saturate.hpp"

namespace jage::player::annotate {
namespace {

struct Rgba {
    std::uint8_t r = 255, g = 77, b = 77, a = 255;
};

int hex_digit(char c) noexcept {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

Rgba parse_color(std::string_view hex, Rgba fallback) noexcept {
    if (hex.size() == 7 && hex[0] == '#') {
        const int r0 = hex_digit(hex[1]), r1 = hex_digit(hex[2]);
        const int g0 = hex_digit(hex[3]), g1 = hex_digit(hex[4]);
        const int b0 = hex_digit(hex[5]), b1 = hex_digit(hex[6]);
        if (r0 >= 0 && r1 >= 0 && g0 >= 0 && g1 >= 0 && b0 >= 0 && b1 >= 0) {
            return Rgba{
                static_cast<std::uint8_t>((r0 << 4) | r1),
                static_cast<std::uint8_t>((g0 << 4) | g1),
                static_cast<std::uint8_t>((b0 << 4) | b1),
                255u,
            };
        }
    }
    return fallback;
}

constexpr Rgba kHalo{0x14, 0x17, 0x1a, 255};
constexpr Rgba kRim{0xf2, 0xf3, 0xf5, 255};
constexpr Rgba kWhite{255, 255, 255, 255};

inline void blend_pixel(std::uint8_t* dst, Rgba src, float coverage) noexcept {
    if (coverage <= 0.0f) return;
    const float clamped = coverage >= 1.0f ? 1.0f : coverage;
    const std::uint32_t a = static_cast<std::uint32_t>(core::saturate_cast<std::int32_t>(clamped * static_cast<float>(src.a) + 0.5f));
    if (a == 0) return;
    const std::uint32_t inv = 255u - a;
    dst[0] = static_cast<std::uint8_t>((static_cast<std::uint32_t>(src.r) * a + static_cast<std::uint32_t>(dst[0]) * inv + 127u) / 255u);
    dst[1] = static_cast<std::uint8_t>((static_cast<std::uint32_t>(src.g) * a + static_cast<std::uint32_t>(dst[1]) * inv + 127u) / 255u);
    dst[2] = static_cast<std::uint8_t>((static_cast<std::uint32_t>(src.b) * a + static_cast<std::uint32_t>(dst[2]) * inv + 127u) / 255u);
    dst[3] = static_cast<std::uint8_t>(a + (static_cast<std::uint32_t>(dst[3]) * inv + 127u) / 255u);
}

inline float clamp01(float v) noexcept { return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v); }

float dist_point_segment(float px, float py, float ax, float ay, float bx, float by) noexcept {
    const float abx = bx - ax;
    const float aby = by - ay;
    const float len2 = abx * abx + aby * aby;
    float t = 0.0f;
    if (len2 > 1e-12f) {
        t = ((px - ax) * abx + (py - ay) * aby) / len2;
        if (t < 0.0f) t = 0.0f;
        else if (t > 1.0f) t = 1.0f;
    }
    const float dx = px - (ax + abx * t);
    const float dy = py - (ay + aby * t);
    return std::sqrt(dx * dx + dy * dy);
}

void draw_capsule(std::vector<std::uint8_t>& img, std::int32_t w, std::int32_t h,
                  float ax, float ay, float bx, float by, float half_width, Rgba col) {
    const float pad = half_width + 1.5f;
    const std::int32_t x0 = std::max<std::int32_t>(0, core::saturate_cast<std::int32_t>(std::min(ax, bx) - pad));
    const std::int32_t y0 = std::max<std::int32_t>(0, core::saturate_cast<std::int32_t>(std::min(ay, by) - pad));
    const std::int32_t x1 = std::min<std::int32_t>(w - 1, core::saturate_cast<std::int32_t>(std::max(ax, bx) + pad + 1.0f));
    const std::int32_t y1 = std::min<std::int32_t>(h - 1, core::saturate_cast<std::int32_t>(std::max(ay, by) + pad + 1.0f));
    for (std::int32_t y = y0; y <= y1; ++y) {
        const float py = static_cast<float>(y) + 0.5f;
        for (std::int32_t x = x0; x <= x1; ++x) {
            const float px = static_cast<float>(x) + 0.5f;
            const float d = dist_point_segment(px, py, ax, ay, bx, by);
            const float cov = clamp01(0.5f + (half_width - d));
            if (cov > 0.0f) blend_pixel(&img[(static_cast<std::size_t>(y) * static_cast<std::size_t>(w) + static_cast<std::size_t>(x)) * 4u], col, cov);
        }
    }
}

float signed_dist_triangle(float px, float py, float ax, float ay, float bx, float by, float cx, float cy) noexcept {
    const float d0 = dist_point_segment(px, py, ax, ay, bx, by);
    const float d1 = dist_point_segment(px, py, bx, by, cx, cy);
    const float d2 = dist_point_segment(px, py, cx, cy, ax, ay);
    const float dist = std::min(d0, std::min(d1, d2));
    const float c0 = (bx - ax) * (py - ay) - (by - ay) * (px - ax);
    const float c1 = (cx - bx) * (py - by) - (cy - by) * (px - bx);
    const float c2 = (ax - cx) * (py - cy) - (ay - cy) * (px - cx);
    const bool inside = (c0 >= 0.0f && c1 >= 0.0f && c2 >= 0.0f) || (c0 <= 0.0f && c1 <= 0.0f && c2 <= 0.0f);
    return inside ? -dist : dist;
}

void draw_filled_triangle(std::vector<std::uint8_t>& img, std::int32_t w, std::int32_t h,
                          float ax, float ay, float bx, float by, float cx, float cy, float expand, Rgba col) {
    const float pad = expand + 1.5f;
    const std::int32_t x0 = std::max<std::int32_t>(0, core::saturate_cast<std::int32_t>(std::min({ax, bx, cx}) - pad));
    const std::int32_t y0 = std::max<std::int32_t>(0, core::saturate_cast<std::int32_t>(std::min({ay, by, cy}) - pad));
    const std::int32_t x1 = std::min<std::int32_t>(w - 1, core::saturate_cast<std::int32_t>(std::max({ax, bx, cx}) + pad + 1.0f));
    const std::int32_t y1 = std::min<std::int32_t>(h - 1, core::saturate_cast<std::int32_t>(std::max({ay, by, cy}) + pad + 1.0f));
    for (std::int32_t y = y0; y <= y1; ++y) {
        const float py = static_cast<float>(y) + 0.5f;
        for (std::int32_t x = x0; x <= x1; ++x) {
            const float px = static_cast<float>(x) + 0.5f;
            const float sd = signed_dist_triangle(px, py, ax, ay, bx, by, cx, cy);
            const float cov = clamp01(0.5f + (expand - sd));
            if (cov > 0.0f) blend_pixel(&img[(static_cast<std::size_t>(y) * static_cast<std::size_t>(w) + static_cast<std::size_t>(x)) * 4u], col, cov);
        }
    }
}

void draw_arrow(std::vector<std::uint8_t>& img, std::int32_t w, std::int32_t h,
                float ax, float ay, float bx, float by, float width, Rgba col) {
    const float half_w = std::max(0.75f, width * 0.5f);
    const float dx = bx - ax;
    const float dy = by - ay;
    const float len = std::sqrt(dx * dx + dy * dy);
    if (len < 1e-4f) {
        draw_capsule(img, w, h, ax, ay, bx, by, half_w + 1.0f, kHalo);
        draw_capsule(img, w, h, ax, ay, bx, by, half_w, col);
        return;
    }
    const float ux = dx / len;
    const float uy = dy / len;
    const float px = -uy;
    const float py = ux;
    const float head_len = std::min(len * 0.75f, std::max(12.0f, width * 4.0f));
    const float head_half = std::max(6.0f, width * 2.0f);
    const float base_x = bx - ux * head_len;
    const float base_y = by - uy * head_len;
    const float lx = base_x + px * head_half;
    const float ly = base_y + py * head_half;
    const float rx = base_x - px * head_half;
    const float ry = base_y - py * head_half;

    draw_capsule(img, w, h, ax, ay, base_x, base_y, half_w + 1.0f, kHalo);
    draw_filled_triangle(img, w, h, bx, by, lx, ly, rx, ry, 1.0f, kHalo);
    draw_capsule(img, w, h, ax, ay, base_x, base_y, half_w, col);
    draw_filled_triangle(img, w, h, bx, by, lx, ly, rx, ry, 0.0f, col);
}

void draw_rect(std::vector<std::uint8_t>& img, std::int32_t w, std::int32_t h,
               float x0f, float y0f, float x1f, float y1f, float width, Rgba col) {
    const float min_x = std::min(x0f, x1f);
    const float max_x = std::max(x0f, x1f);
    const float min_y = std::min(y0f, y1f);
    const float max_y = std::max(y0f, y1f);
    const float half_w = std::max(0.75f, width * 0.5f);

    // Subtle 10% fill tint inside the rectangle.
    const Rgba tint{col.r, col.g, col.b, 26u};
    const std::int32_t fx0 = std::max<std::int32_t>(0, core::saturate_cast<std::int32_t>(min_x));
    const std::int32_t fy0 = std::max<std::int32_t>(0, core::saturate_cast<std::int32_t>(min_y));
    const std::int32_t fx1 = std::min<std::int32_t>(w - 1, core::saturate_cast<std::int32_t>(max_x));
    const std::int32_t fy1 = std::min<std::int32_t>(h - 1, core::saturate_cast<std::int32_t>(max_y));
    for (std::int32_t y = fy0; y <= fy1; ++y) {
        for (std::int32_t x = fx0; x <= fx1; ++x)
            blend_pixel(&img[(static_cast<std::size_t>(y) * static_cast<std::size_t>(w) + static_cast<std::size_t>(x)) * 4u], tint, 1.0f);
    }

    // Outer dark halo then crisp border edges.
    draw_capsule(img, w, h, min_x, min_y, max_x, min_y, half_w + 1.0f, kHalo);
    draw_capsule(img, w, h, max_x, min_y, max_x, max_y, half_w + 1.0f, kHalo);
    draw_capsule(img, w, h, max_x, max_y, min_x, max_y, half_w + 1.0f, kHalo);
    draw_capsule(img, w, h, min_x, max_y, min_x, min_y, half_w + 1.0f, kHalo);

    draw_capsule(img, w, h, min_x, min_y, max_x, min_y, half_w, col);
    draw_capsule(img, w, h, max_x, min_y, max_x, max_y, half_w, col);
    draw_capsule(img, w, h, max_x, max_y, min_x, max_y, half_w, col);
    draw_capsule(img, w, h, min_x, max_y, min_x, min_y, half_w, col);
}

void draw_digit(std::vector<std::uint8_t>& img, std::int32_t w, std::int32_t h,
                int digit, float x0, float y0, float dw, float dh, float half_stroke) {
    if (digit < 0 || digit > 9) return;
    const DigitGlyph& g = kDigits[digit];
    for (std::uint8_t i = 0; i < g.count; ++i) {
        const Seg& s = g.segs[i];
        draw_capsule(img, w, h, x0 + s.x0 * dw, y0 + s.y0 * dh, x0 + s.x1 * dw, y0 + s.y1 * dh, half_stroke, kWhite);
    }
}

void draw_pin(std::vector<std::uint8_t>& img, std::int32_t w, std::int32_t h,
              float cx, float cy, std::uint32_t number, float radius, Rgba col) {
    const float r_halo = radius + 3.0f;
    const float r_rim = radius + 2.0f;
    const float pad = r_halo + 1.5f;
    const std::int32_t x0 = std::max<std::int32_t>(0, core::saturate_cast<std::int32_t>(cx - pad));
    const std::int32_t y0 = std::max<std::int32_t>(0, core::saturate_cast<std::int32_t>(cy - pad));
    const std::int32_t x1 = std::min<std::int32_t>(w - 1, core::saturate_cast<std::int32_t>(cx + pad + 1.0f));
    const std::int32_t y1 = std::min<std::int32_t>(h - 1, core::saturate_cast<std::int32_t>(cy + pad + 1.0f));
    for (std::int32_t y = y0; y <= y1; ++y) {
        const float py = static_cast<float>(y) + 0.5f;
        for (std::int32_t x = x0; x <= x1; ++x) {
            const float px = static_cast<float>(x) + 0.5f;
            const float dx = px - cx;
            const float dy = py - cy;
            const float d = std::sqrt(dx * dx + dy * dy);
            const float cov_halo = clamp01(0.5f + (r_halo - d));
            if (cov_halo <= 0.0f) continue;
            std::uint8_t* dst = &img[(static_cast<std::size_t>(y) * static_cast<std::size_t>(w) + static_cast<std::size_t>(x)) * 4u];
            blend_pixel(dst, kHalo, cov_halo);
            const float cov_rim = clamp01(0.5f + (r_rim - d));
            if (cov_rim > 0.0f) blend_pixel(dst, kRim, cov_rim);
            const float cov_fill = clamp01(0.5f + (radius - d));
            if (cov_fill > 0.0f) blend_pixel(dst, col, cov_fill);
        }
    }
    const std::uint32_t clamped_n = std::clamp<std::uint32_t>(number, 1u, 64u);
    const float stroke_half = std::max(1.0f, radius * 0.11f);
    const float gh = radius * 1.05f;
    if (clamped_n < 10u) {
        const float gw = radius * 0.65f;
        draw_digit(img, w, h, static_cast<int>(clamped_n), cx - gw * 0.5f, cy - gh * 0.5f, gw, gh, stroke_half);
    } else {
        const float gw = radius * 0.52f;
        const float gap = radius * 0.12f;
        const float total = gw * 2.0f + gap;
        draw_digit(img, w, h, static_cast<int>(clamped_n / 10u), cx - total * 0.5f, cy - gh * 0.5f, gw, gh, stroke_half);
        draw_digit(img, w, h, static_cast<int>(clamped_n % 10u), cx - total * 0.5f + gw + gap, cy - gh * 0.5f, gw, gh, stroke_half);
    }
}

}  // namespace

void composite_rgba8(std::span<const std::uint8_t> raw_rgba, std::uint32_t width, std::uint32_t height, float dpi_scale,
                     std::span<const Stroke> strokes, std::span<const Pin> pins, std::vector<std::uint8_t>& out_rgba) {
    JAGE_PROFILE_ZONE("annotate.composite", "annotate");
    const std::size_t expected = static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4u;
    if (width == 0 || height == 0 || raw_rgba.size() < expected) {
        out_rgba.clear();
        return;
    }
    out_rgba.assign(raw_rgba.begin(), raw_rgba.begin() + static_cast<std::ptrdiff_t>(expected));
    const std::int32_t iw = core::saturate_cast<std::int32_t>(width);
    const std::int32_t ih = core::saturate_cast<std::int32_t>(height);
    const float fw = static_cast<float>(width);
    const float fh = static_cast<float>(height);
    const float scale_rounded = static_cast<float>(std::max<std::int32_t>(1, core::saturate_cast<std::int32_t>((std::isfinite(dpi_scale) ? dpi_scale : 1.0f) + 0.5f)));
    const float pin_radius = std::clamp(13.0f * scale_rounded, 10.0f, 28.0f);

    const std::size_t scount = std::min(strokes.size(), kMaxStrokes);
    for (std::size_t i = 0; i < scount; ++i) {
        const Stroke& s = strokes[i];
        const Rgba col = parse_color(s.color, Rgba{0xff, 0x4d, 0x4d, 255});
        const float sw = std::clamp(std::isfinite(s.width) && s.width > 0.0f ? s.width : 3.0f, 1.0f, 32.0f) * scale_rounded;
        if (s.kind == "arrow") {
            draw_arrow(out_rgba, iw, ih, clamp01(s.from[0]) * fw, clamp01(s.from[1]) * fh,
                       clamp01(s.to[0]) * fw, clamp01(s.to[1]) * fh, sw, col);
        } else if (s.kind == "rect") {
            draw_rect(out_rgba, iw, ih, clamp01(s.min_pt[0]) * fw, clamp01(s.min_pt[1]) * fh,
                      clamp01(s.max_pt[0]) * fw, clamp01(s.max_pt[1]) * fh, sw, col);
        } else if (s.kind == "freehand" && s.points.size() >= 2) {
            const float half_w = std::max(0.75f, sw * 0.5f);
            const std::size_t pc = std::min(s.points.size(), kMaxFreehandPoints);
            for (std::size_t k = 1; k < pc; ++k) {
                draw_capsule(out_rgba, iw, ih, clamp01(s.points[k - 1][0]) * fw, clamp01(s.points[k - 1][1]) * fh,
                             clamp01(s.points[k][0]) * fw, clamp01(s.points[k][1]) * fh, half_w + 1.0f, kHalo);
            }
            for (std::size_t k = 1; k < pc; ++k) {
                draw_capsule(out_rgba, iw, ih, clamp01(s.points[k - 1][0]) * fw, clamp01(s.points[k - 1][1]) * fh,
                             clamp01(s.points[k][0]) * fw, clamp01(s.points[k][1]) * fh, half_w, col);
            }
        }
    }

    const std::size_t pcount = std::min(pins.size(), kMaxPins);
    for (std::size_t i = 0; i < pcount; ++i) {
        const Pin& p = pins[i];
        const Rgba col = parse_color(p.color, Rgba{0xff, 0x4d, 0x4d, 255});
        const float cx = clamp01(p.position[0]) * fw;
        const float cy = clamp01(p.position[1]) * fh;
        draw_pin(out_rgba, iw, ih, cx, cy, static_cast<std::uint32_t>(i + 1), pin_radius, col);
    }
}

}  // namespace jage::player::annotate
