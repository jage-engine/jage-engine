// Colour glyphs, own code: COLR version 0 and 1 with CPAL (layers, gradients, transforms, compositing), CBDT/CBLC and sbix bitmaps.
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <unordered_map>

#include "font_internal.hpp"
#include "jage/assets/font.hpp"
#include "jage/assets/image.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/saturate.hpp"

// No fused multiply-adds: the bitmaps are the same on every compiler and CPU.
#if defined(__clang__)
#pragma STDC FP_CONTRACT OFF
#pragma clang fp contract(off)
#elif defined(_MSC_VER)
#pragma fp_contract(off)
#else
#pragma STDC FP_CONTRACT OFF
#endif

namespace jage::assets {
namespace detail {

struct ColorTables {
    std::uint32_t colr = 0, colr_length = 0, cpal = 0, cpal_length = 0, cblc = 0, cblc_length = 0, cbdt = 0, cbdt_length = 0, sbix = 0, sbix_length = 0;
    std::uint16_t colr_version = 0;
};

std::shared_ptr<const ColorTables> parse_color(const Reader& file, const std::uint32_t (&offsets)[5], const std::uint32_t (&lengths)[5], std::uint16_t glyph_count) {
    auto t = std::make_shared<ColorTables>();
    const bool colr = lengths[0] >= 14 && lengths[1] >= 12 && file.has(offsets[0], lengths[0]) && file.has(offsets[1], lengths[1]);
    if (colr) { t->colr = offsets[0]; t->colr_length = lengths[0]; t->cpal = offsets[1]; t->cpal_length = lengths[1]; t->colr_version = file.u16(offsets[0]); }
    if (lengths[2] >= 8 && lengths[3] >= 4 && file.has(offsets[2], lengths[2]) && file.has(offsets[3], lengths[3])) { t->cblc = offsets[2]; t->cblc_length = lengths[2]; t->cbdt = offsets[3]; t->cbdt_length = lengths[3]; }
    if (lengths[4] >= 8 && file.has(offsets[4], lengths[4])) {
        const Reader s(file.p + offsets[4], lengths[4]);
        if (s.u16(0) == 1 && s.u32(4) > 0 && glyph_count > 0) { t->sbix = offsets[4]; t->sbix_length = lengths[4]; }
    }
    if (t->colr == 0 && t->cblc == 0 && t->sbix == 0) return nullptr;
    return t;
}

}  // namespace detail

namespace {
using detail::Reader;
using detail::Segment;

struct Color4 { float r = 0, g = 0, b = 0, a = 0; };  // premultiplied unless noted

struct Mat {
    float xx = 1, yx = 0, xy = 0, yy = 1, dx = 0, dy = 0;
    [[nodiscard]] float ax(float x, float y) const noexcept { return xx * x + xy * y + dx; }
    [[nodiscard]] float ay(float x, float y) const noexcept { return yx * x + yy * y + dy; }
};
Mat mul(const Mat& a, const Mat& b) noexcept {
    return Mat{a.xx * b.xx + a.xy * b.yx, a.yx * b.xx + a.yy * b.yx, a.xx * b.xy + a.xy * b.yy, a.yx * b.xy + a.yy * b.yy,
               a.xx * b.dx + a.xy * b.dy + a.dx, a.yx * b.dx + a.yy * b.dy + a.dy};
}
bool invert(const Mat& m, Mat& out) noexcept {
    const float det = m.xx * m.yy - m.xy * m.yx;
    if (std::fabs(det) < 1e-12f) return false;
    const float inv = 1.0f / det;
    out.xx = m.yy * inv; out.xy = -m.xy * inv; out.yx = -m.yx * inv; out.yy = m.xx * inv;
    out.dx = -(out.xx * m.dx + out.xy * m.dy);
    out.dy = -(out.yx * m.dx + out.yy * m.dy);
    return true;
}
Mat translation(float x, float y) noexcept { Mat m; m.dx = x; m.dy = y; return m; }
Mat around(const Mat& op, float cx, float cy) noexcept { return mul(translation(cx, cy), mul(op, translation(-cx, -cy))); }

struct Canvas {
    int w = 0, h = 0;
    std::vector<Color4> px;
    void reset(int width, int height) { w = width; h = height; px.assign(static_cast<std::size_t>(w) * static_cast<std::size_t>(h), Color4{}); }
};

// The pixels of a canvas a set of segments can touch: half-open, inside the canvas, empty when there are none.
struct Box {
    int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    [[nodiscard]] int width() const noexcept { return x1 - x0; }
    [[nodiscard]] int height() const noexcept { return y1 - y0; }
    [[nodiscard]] bool empty() const noexcept { return x1 <= x0 || y1 <= y0; }
    [[nodiscard]] std::int64_t area() const noexcept { return empty() ? 0 : static_cast<std::int64_t>(width()) * height(); }
};

int pixel_in(float v, int limit) noexcept { return !(v > 0.0f) ? 0 : v >= static_cast<float>(limit) ? limit : static_cast<int>(v); }  // NaN and below 0 are 0

Box box_of(const std::vector<Segment>& segs, int w, int h) noexcept {
    if (segs.empty()) return {};
    float lx = segs[0].x0, hx = lx, ly = segs[0].y0, hy = ly;
    for (const Segment& g : segs) {
        lx = std::min({lx, g.x0, g.x1}); hx = std::max({hx, g.x0, g.x1});
        ly = std::min({ly, g.y0, g.y1}); hy = std::max({hy, g.y0, g.y1});
    }
    return Box{pixel_in(std::floor(lx), w), pixel_in(std::floor(ly), h), pixel_in(std::ceil(hx), w), pixel_in(std::ceil(hy), h)};
}

void over(Color4& dst, const Color4& src) noexcept {
    const float k = 1.0f - src.a;
    dst.r = src.r + dst.r * k; dst.g = src.g + dst.g * k; dst.b = src.b + dst.b * k; dst.a = src.a + dst.a * k;
}

// ---- coverage of a flattened outline: non-zero winding, exact horizontally, eight sub-scanlines vertically ----------------

constexpr int kSubScanlines = 8;

// The coverage of the pixels of `box`, row after row; active-edge sweep touches each segment only on the rows it spans.
void rasterize(const std::vector<Segment>& segs, const Box& box, std::vector<float>& cov) {
    const int w = box.width(), h = box.height();
    cov.assign(static_cast<std::size_t>(w) * static_cast<std::size_t>(h), 0.0f);
    struct Edge { float x0, y0, x1, y1, hi; int ry0; };
    std::vector<Edge> edges;
    edges.reserve(segs.size());
    std::vector<std::uint32_t> row_off(static_cast<std::size_t>(h) + 1, 0);
    const float fy0 = static_cast<float>(box.y0), fy1 = static_cast<float>(box.y1);
    for (const Segment& g : segs) {
        const float lo = std::min(g.y0, g.y1), hi = std::max(g.y0, g.y1);
        if (!(hi > lo && hi > fy0 && lo < fy1)) continue;
        const int ry0 = std::clamp(jage::core::saturate_cast<int>(std::floor(lo)) - box.y0, 0, h - 1);
        edges.push_back(Edge{g.x0, g.y0, g.x1, g.y1, hi, ry0});
        ++row_off[static_cast<std::size_t>(ry0) + 1];
    }
    for (int y = 0; y < h; ++y) row_off[static_cast<std::size_t>(y) + 1] += row_off[static_cast<std::size_t>(y)];
    std::vector<std::uint32_t> order(edges.size());
    std::vector<std::uint32_t> cursor = row_off;
    for (std::uint32_t id = 0; id < static_cast<std::uint32_t>(edges.size()); ++id) {
        order[cursor[static_cast<std::size_t>(edges[id].ry0)]++] = id;
    }
    struct Crossing { float x; int step; };
    std::vector<Crossing> xs;
    std::vector<std::uint32_t> active;
    constexpr int kSub = kSubScanlines;
    for (int y = 0; y < h; ++y) {
        const float row_top = static_cast<float>(box.y0 + y);
        for (std::uint32_t j = row_off[static_cast<std::size_t>(y)]; j < row_off[static_cast<std::size_t>(y) + 1]; ++j) active.push_back(order[j]);
        std::size_t keep = 0;
        for (std::size_t k = 0; k < active.size(); ++k)
            if (edges[active[k]].hi > row_top) active[keep++] = active[k];
        active.resize(keep);
        if (active.empty()) continue;
        float* row = cov.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
        for (int s = 0; s < kSub; ++s) {
            const float sy = row_top + (static_cast<float>(s) + 0.5f) / kSub;
            xs.clear();
            for (const std::uint32_t id : active) {
                const Edge& g = edges[id];
                if ((g.y0 <= sy) == (g.y1 <= sy)) continue;
                const float t = (sy - g.y0) / (g.y1 - g.y0);
                xs.push_back(Crossing{g.x0 + t * (g.x1 - g.x0), g.y1 > g.y0 ? 1 : -1});
            }
            std::sort(xs.begin(), xs.end(), [](const Crossing& a, const Crossing& b) { return a.x < b.x; });
            int winding = 0;
            for (std::size_t i = 0; i + 1 < xs.size(); ++i) {
                winding += xs[i].step;
                if (winding == 0) continue;
                const float xa = std::clamp(xs[i].x - static_cast<float>(box.x0), 0.0f, static_cast<float>(w)), xb = std::clamp(xs[i + 1].x - static_cast<float>(box.x0), 0.0f, static_cast<float>(w));
                if (xb <= xa) continue;
                const int ia = jage::core::saturate_cast<int>(std::floor(xa)), ib = jage::core::saturate_cast<int>(std::floor(xb));
                const float share = 1.0f / kSub;
                if (ia == ib) { row[std::min(ia, w - 1)] += (xb - xa) * share; continue; }
                row[ia] += (static_cast<float>(ia + 1) - xa) * share;
                for (int x = ia + 1; x < ib; ++x) row[x] += share;
                if (ib < w) row[ib] += (xb - static_cast<float>(ib)) * share;
            }
        }
    }
    for (float& c : cov) c = std::min(c, 1.0f);
}

// ---- compositing ------------------------------------------------------------------------------------------------------

float lum(float r, float g, float b) noexcept { return 0.3f * r + 0.59f * g + 0.11f * b; }
void clip_color(float& r, float& g, float& b) noexcept {
    const float l = lum(r, g, b), n = std::min({r, g, b}), x = std::max({r, g, b});
    if (n < 0) { r = l + (r - l) * l / (l - n); g = l + (g - l) * l / (l - n); b = l + (b - l) * l / (l - n); }
    if (x > 1) { r = l + (r - l) * (1 - l) / (x - l); g = l + (g - l) * (1 - l) / (x - l); b = l + (b - l) * (1 - l) / (x - l); }
}
void set_lum(float& r, float& g, float& b, float l) noexcept { const float d = l - lum(r, g, b); r += d; g += d; b += d; clip_color(r, g, b); }
float sat(float r, float g, float b) noexcept { return std::max({r, g, b}) - std::min({r, g, b}); }
void set_sat(float& r, float& g, float& b, float s) noexcept {
    float* c[3] = {&r, &g, &b};
    std::sort(c, c + 3, [](const float* a, const float* b2) { return *a < *b2; });
    if (*c[2] > *c[0]) { *c[1] = (*c[1] - *c[0]) * s / (*c[2] - *c[0]); *c[2] = s; } else { *c[1] = 0; *c[2] = 0; }
    *c[0] = 0;
}
float blend_channel(int mode, float cb, float cs) noexcept {
    switch (mode) {
        case 13: return cb + cs - cb * cs;                                   // screen
        case 14: return blend_channel(19, cs, cb);                           // overlay
        case 15: return std::min(cb, cs);
        case 16: return std::max(cb, cs);
        case 17: return cb == 0 ? 0 : (cs >= 1 ? 1 : std::min(1.0f, cb / (1 - cs)));
        case 18: return cb >= 1 ? 1 : (cs <= 0 ? 0 : 1 - std::min(1.0f, (1 - cb) / cs));
        case 19: return cs <= 0.5f ? cb * 2 * cs : blend_channel(13, cb, 2 * cs - 1);
        case 20: {
            if (cs <= 0.5f) return cb - (1 - 2 * cs) * cb * (1 - cb);
            const float d = cb <= 0.25f ? ((16 * cb - 12) * cb + 4) * cb : std::sqrt(cb);
            return cb + (2 * cs - 1) * (d - cb);
        }
        case 21: return std::fabs(cb - cs);
        case 22: return cb + cs - 2 * cb * cs;
        case 23: return cb * cs;
        default: return cs;
    }
}
// Composites `src` over `backdrop` with a COLR CompositeMode (Porter-Duff and the separable and HSL blend modes).
Color4 composite(int mode, const Color4& s, const Color4& b) noexcept {
    switch (mode) {
        case 0: return Color4{};
        case 1: return s;
        case 2: return b;
        case 3: return Color4{s.r + b.r * (1 - s.a), s.g + b.g * (1 - s.a), s.b + b.b * (1 - s.a), s.a + b.a * (1 - s.a)};
        case 4: return Color4{b.r + s.r * (1 - b.a), b.g + s.g * (1 - b.a), b.b + s.b * (1 - b.a), b.a + s.a * (1 - b.a)};
        case 5: return Color4{s.r * b.a, s.g * b.a, s.b * b.a, s.a * b.a};
        case 6: return Color4{b.r * s.a, b.g * s.a, b.b * s.a, b.a * s.a};
        case 7: return Color4{s.r * (1 - b.a), s.g * (1 - b.a), s.b * (1 - b.a), s.a * (1 - b.a)};
        case 8: return Color4{b.r * (1 - s.a), b.g * (1 - s.a), b.b * (1 - s.a), b.a * (1 - s.a)};
        case 9: return Color4{s.r * b.a + b.r * (1 - s.a), s.g * b.a + b.g * (1 - s.a), s.b * b.a + b.b * (1 - s.a), b.a};
        case 10: return Color4{b.r * s.a + s.r * (1 - b.a), b.g * s.a + s.g * (1 - b.a), b.b * s.a + s.b * (1 - b.a), s.a};
        case 11: return Color4{s.r * (1 - b.a) + b.r * (1 - s.a), s.g * (1 - b.a) + b.g * (1 - s.a), s.b * (1 - b.a) + b.b * (1 - s.a), s.a * (1 - b.a) + b.a * (1 - s.a)};
        case 12: return Color4{std::min(1.0f, s.r + b.r), std::min(1.0f, s.g + b.g), std::min(1.0f, s.b + b.b), std::min(1.0f, s.a + b.a)};
        default: break;
    }
    const float ao = s.a + b.a - s.a * b.a;
    if (ao <= 0) return Color4{};
    const float sr = s.a > 0 ? s.r / s.a : 0, sg = s.a > 0 ? s.g / s.a : 0, sb = s.a > 0 ? s.b / s.a : 0;
    const float br = b.a > 0 ? b.r / b.a : 0, bg = b.a > 0 ? b.g / b.a : 0, bb = b.a > 0 ? b.b / b.a : 0;
    float mr, mg, mb;
    if (mode >= 24) {
        float r = br, g = bg, bl = bb;
        if (mode == 24) { r = sr; g = sg; bl = sb; set_sat(r, g, bl, sat(br, bg, bb)); set_lum(r, g, bl, lum(br, bg, bb)); }
        else if (mode == 25) { r = br; g = bg; bl = bb; set_sat(r, g, bl, sat(sr, sg, sb)); set_lum(r, g, bl, lum(br, bg, bb)); }
        else if (mode == 26) { r = sr; g = sg; bl = sb; set_lum(r, g, bl, lum(br, bg, bb)); }
        else { r = br; g = bg; bl = bb; set_lum(r, g, bl, lum(sr, sg, sb)); }
        mr = r; mg = g; mb = bl;
    } else {
        mr = blend_channel(mode, br, sr); mg = blend_channel(mode, bg, sg); mb = blend_channel(mode, bb, sb);
    }
    return Color4{(1 - b.a) * s.r + (1 - s.a) * b.r + s.a * b.a * mr, (1 - b.a) * s.g + (1 - s.a) * b.g + s.a * b.a * mg, (1 - b.a) * s.b + (1 - s.a) * b.b + s.a * b.a * mb, ao};
}

// ---- COLR / CPAL ----------------------------------------------------------------------------------------------------

struct ColorStop { float t; Color4 color; };   // premultiplied
struct ColorLine { int extend = 0; std::vector<ColorStop> stops; };

class ColrRenderer {
public:
    ColrRenderer(const Font& font, const Reader& colr, const Reader& cpal) : font_(font), colr_(colr), cpal_(cpal) {
        if (colr_.u16(0) >= 1) { base_list_ = colr_.u32(14); layer_list_ = colr_.u32(18); clip_list_ = colr_.u32(22); }
    }

    // font-unit bounds (y up) of everything the glyph paints; false when it paints nothing
    bool bounds(std::uint16_t glyph, float& x0, float& y0, float& x1, float& y1) {
        collecting_ = true;
        have_ = false;
        pixels_ = 0;
        work_cap_ = kBoundsWorkCap;
        const bool found = draw_glyph(glyph, Mat{}, nullptr);
        collecting_ = false;
        x0 = bx0_; y0 = by0_; x1 = bx1_; y1 = by1_;
        return found && have_ && !exhausted();
    }

    bool clip_box(std::uint16_t glyph, float& x0, float& y0, float& x1, float& y1) const {
        if (clip_list_ == 0) return false;
        const Reader cl = colr_.sub(clip_list_);
        const std::uint32_t n = std::min<std::uint32_t>(cl.u32(1), cl.n > 5 ? static_cast<std::uint32_t>((cl.n - 5) / 7) : 0);
        for (std::uint32_t i = 0; i < n; ++i) {
            const std::size_t at = 5 + static_cast<std::size_t>(i) * 7;
            if (glyph < cl.u16(at) || glyph > cl.u16(at + 2)) continue;
            const std::uint32_t off = (static_cast<std::uint32_t>(cl.u8(at + 4)) << 16) | cl.u16(at + 5);
            x0 = cl.s16(off + 1); y0 = cl.s16(off + 3); x1 = cl.s16(off + 5); y1 = cl.s16(off + 7);
            return true;
        }
        return false;
    }

    bool draw_glyph(std::uint16_t glyph, const Mat& m, Canvas* dst, float pixel_size = 0.0f) {
        budget_ = 20000;
        if (dst != nullptr) {
            const double ps = std::clamp(static_cast<double>(pixel_size > 0.0f ? pixel_size : static_cast<float>(std::max(dst->w, dst->h))), 1.0, 1024.0);
            const std::int64_t ps_ceil = jage::core::saturate_cast<std::int64_t>(std::ceil(ps));
            const std::int64_t budget_area = std::min(area_of(dst), 4 * ps_ceil * ps_ceil);
            work_cap_ = std::min(kMaxPaintPixels, kBasePaintWork + kPaintWorkPerPixel * budget_area);
        }
        // version 1 base glyph list first, then version 0 layers
        if (const std::uint32_t root = base_paint(glyph); root != 0) { paint(root, m, dst, 0); return true; }
        const long record = base_record(glyph);
        if (record < 0) return false;
        const std::uint32_t layers = colr_.u32(8);
        const std::size_t max_layers = layers < colr_.n ? std::min<std::size_t>(colr_.u16(12), (colr_.n - layers) / 4u) : 0u;
        const std::size_t at_record = colr_.u32(4) + static_cast<std::size_t>(record) * 6u;
        const std::size_t first = colr_.u16(at_record + 2), count = colr_.u16(at_record + 4);
        const std::size_t limit = first < max_layers ? std::min(count, max_layers - first) : 0u;
        for (std::size_t i = 0; i < limit; ++i) {
            if (--budget_ < 0) break;
            const std::size_t at = layers + (first + i) * 4u;
            fill_glyph(colr_.u16(at), m, palette(colr_.u16(at + 2), 1.0f), dst);
            if (exhausted()) break;
        }
        return true;
    }

    [[nodiscard]] bool has_glyph(std::uint16_t glyph) const { return base_paint(glyph) != 0 || base_record(glyph) >= 0; }
    [[nodiscard]] bool exhausted() const noexcept { return pixels_ > work_cap_ || budget_ < 0; }

private:
    // The paint offset of the version 1 base glyph record of a glyph, 0 when there is none; counts are clamped to the table.
    [[nodiscard]] std::uint32_t base_paint(std::uint16_t glyph) const {
        if (base_list_ == 0) return 0;
        const Reader list = colr_.sub(base_list_);
        std::size_t lo = 0, hi = std::min<std::size_t>(list.u32(0), list.n > 4 ? (list.n - 4) / 6 : 0);
        while (lo < hi) {
            const std::size_t mid = lo + (hi - lo) / 2;
            const std::uint16_t g = list.u16(4 + mid * 6);
            if (g == glyph) {
                const std::uint32_t rel = list.u32(6 + mid * 6);
                return rel < colr_.n - base_list_ ? base_list_ + rel : 0;
            }
            if (g < glyph) lo = mid + 1; else hi = mid;
        }
        return 0;
    }
    // The index of the version 0 base glyph record of a glyph, -1 when there is none.
    [[nodiscard]] long base_record(std::uint16_t glyph) const {
        const std::size_t records = colr_.u32(4);
        std::size_t lo = 0, hi = std::min<std::size_t>(colr_.u16(2), colr_.n > records ? (colr_.n - records) / 6 : 0);
        while (lo < hi) {
            const std::size_t mid = lo + (hi - lo) / 2;
            const std::uint16_t g = colr_.u16(records + mid * 6);
            if (g == glyph) return static_cast<long>(mid);
            if (g < glyph) lo = mid + 1; else hi = mid;
        }
        return -1;
    }

    const Font& font_;
    Reader colr_, cpal_;
    std::uint32_t base_list_ = 0, layer_list_ = 0, clip_list_ = 0;
    bool collecting_ = false, have_ = false;
    float bx0_ = 0, by0_ = 0, bx1_ = 0, by1_ = 0;
    struct CachedOutline {
        bool ok = false;
        std::size_t contours = 0;
        std::size_t points = 0;
        GlyphOutline outline;
    };
    std::unordered_map<std::uint16_t, CachedOutline> outlines_;
    GlyphOutline scratch_outline_;
    std::vector<std::int32_t> sub_diff_;
    int budget_ = 0;
    std::int64_t pixels_ = 0;    // cumulative work across bounds and draw (pixels, outlines, scanline rows and crossing sorts)
    std::int64_t work_cap_ = kMaxPaintPixels;

    // every pass over pixels, outline decode/flatten, scanline rows and crossing sorts spends from a canvas-scaled cap
    static constexpr std::int64_t kMaxPaintPixels = std::int64_t{1} << 26;
    static constexpr std::int64_t kBoundsWorkCap = std::int64_t{3} << 20;
    static constexpr std::int64_t kBasePaintWork = std::int64_t{6} << 20;
    static constexpr std::int64_t kPaintWorkPerPixel = 256;
    static constexpr std::int64_t kOutlineCallCost = 128;
    static constexpr std::int64_t kOutlineContourCost = 64;
    static constexpr std::int64_t kSortWeight = 4;
    static constexpr std::int64_t kTransformCost = 64;
    [[nodiscard]] bool spend_work(std::int64_t amount) noexcept {
        if (amount > 0) {
            const std::int64_t cap = work_cap_ + 1;
            const std::int64_t room = pixels_ < cap ? cap - pixels_ : 0;
            pixels_ += std::min(amount, room);
        }
        return !exhausted();
    }
    [[nodiscard]] bool spend_pixels(std::int64_t area, int passes) noexcept {
        return spend_work(static_cast<std::int64_t>(passes) * area);
    }
    [[nodiscard]] bool spend_rasterize(const Box& box, const std::vector<Segment>& segs, int passes) {
        const float fy0 = static_cast<float>(box.y0), fy1 = static_cast<float>(box.y1);
        const int h = box.height();
        const int nsub = h * kSubScanlines;
        sub_diff_.assign(static_cast<std::size_t>(nsub) + 1, 0);
        std::int64_t span_rows = 0;
        for (const Segment& g : segs) {
            const float lo = std::min(g.y0, g.y1), hi = std::max(g.y0, g.y1);
            if (!(hi > lo && hi > fy0 && lo < fy1)) continue;
            const int ry0 = std::clamp(jage::core::saturate_cast<int>(std::floor(lo)) - box.y0, 0, h);
            const int ry1 = std::clamp(jage::core::saturate_cast<int>(std::ceil(hi)) - box.y0, 0, h);
            if (ry1 > ry0) span_rows += static_cast<std::int64_t>(ry1 - ry0);
            const int s0 = std::clamp(jage::core::saturate_cast<int>(std::ceil((lo - fy0) * static_cast<float>(kSubScanlines) - 0.5f)), 0, nsub);
            const int s1 = std::clamp(jage::core::saturate_cast<int>(std::ceil((hi - fy0) * static_cast<float>(kSubScanlines) - 0.5f)), 0, nsub);
            if (s1 > s0) { ++sub_diff_[static_cast<std::size_t>(s0)]; --sub_diff_[static_cast<std::size_t>(s1)]; }
        }
        std::int64_t active = 0, sub_sort = 0;
        for (int sb = 0; sb < nsub; ++sb) {
            active += sub_diff_[static_cast<std::size_t>(sb)];
            if (active > 0) sub_sort += active * static_cast<std::int64_t>(std::bit_width(static_cast<std::uint32_t>(active)));
        }
        return spend_work(static_cast<std::int64_t>(passes) * box.area() + static_cast<std::int64_t>(nsub) + span_rows * 4 + sub_sort * kSortWeight);
    }
    [[nodiscard]] static std::int64_t area_of(const Canvas* c) noexcept { return static_cast<std::int64_t>(c->w) * c->h; }

    [[nodiscard]] Color4 palette(std::uint16_t index, float alpha) const {
        if (index == 0xFFFF) return Color4{alpha, alpha, alpha, alpha};  // the text colour: white, tinted by the renderer
        const std::uint16_t entries = cpal_.u16(2);
        const std::uint32_t array = cpal_.u32(8);
        const std::uint16_t first = cpal_.u16(12);
        if (index >= entries) return Color4{};
        const std::size_t at = array + (static_cast<std::size_t>(first) + index) * 4u;
        const float b = cpal_.u8(at) / 255.0f, g = cpal_.u8(at + 1) / 255.0f, r = cpal_.u8(at + 2) / 255.0f, a = cpal_.u8(at + 3) / 255.0f * alpha;
        return Color4{r * a, g * a, b * a, a};
    }
    static float f2dot14(std::int16_t v) noexcept { return static_cast<float>(v) / 16384.0f; }
    [[nodiscard]] float fixed(std::size_t o) const noexcept { return static_cast<float>(colr_.s32(o)) / 65536.0f; }
    [[nodiscard]] std::uint32_t u24(std::size_t o) const noexcept { return (static_cast<std::uint32_t>(colr_.u8(o)) << 16) | colr_.u16(o + 1); }

    // the outline of `glyph` through `m` as segments; decodes each glyph once and charges every call, decode and flatten
    bool outline_segments(std::uint16_t glyph, const Mat& m, std::vector<Segment>& segs) {
        if (!spend_work(kOutlineCallCost)) return false;
        auto it = outlines_.find(glyph);
        if (it == outlines_.end()) {
            CachedOutline entry;
            std::size_t decode_work = 0;
            entry.ok = detail::font_outline_work(font_, glyph, entry.outline, decode_work);
            entry.contours = entry.outline.contours.size();
            for (const auto& c : entry.outline.contours) entry.points += c.size();
            it = outlines_.emplace(glyph, std::move(entry)).first;
            const std::int64_t clamped = static_cast<std::int64_t>(std::min<std::size_t>(decode_work, std::size_t{1} << 24));
            if (!spend_work(clamped * 4)) return false;
        }
        if (!it->second.ok) return false;
        const std::int64_t conts = static_cast<std::int64_t>(std::min<std::size_t>(it->second.contours, std::size_t{1} << 20));
        const std::int64_t pts = static_cast<std::int64_t>(std::min<std::size_t>(it->second.points, std::size_t{1} << 24));
        if (!spend_work(conts * kOutlineContourCost + pts * 2)) return false;
        const GlyphOutline& src = it->second.outline;
        scratch_outline_.cubic = src.cubic;
        std::size_t out_ci = 0;
        for (const auto& c : src.contours) {
            if (c.size() < 2) continue;
            if (out_ci == scratch_outline_.contours.size()) scratch_outline_.contours.emplace_back();
            auto& dst_c = scratch_outline_.contours[out_ci++];
            dst_c.resize(c.size());
            for (std::size_t i = 0; i < c.size(); ++i) dst_c[i] = GlyphPoint{m.ax(c[i].x, c[i].y), m.ay(c[i].x, c[i].y), c[i].on_curve};
        }
        scratch_outline_.contours.resize(out_ci);
        detail::flatten_outline(scratch_outline_, 1.0f, segs);
        const std::int64_t seg_n = static_cast<std::int64_t>(std::min<std::size_t>(segs.size(), std::size_t{1} << 24));
        return spend_work(seg_n * 2);
    }
    void note_bounds(const std::vector<Segment>& segs) {
        for (const Segment& seg : segs) {
            for (int k = 0; k < 2; ++k) {
                const float px = k == 0 ? seg.x0 : seg.x1, py = k == 0 ? seg.y0 : seg.y1;
                if (!have_) { bx0_ = bx1_ = px; by0_ = by1_ = py; have_ = true; }
                bx0_ = std::min(bx0_, px); bx1_ = std::max(bx1_, px); by0_ = std::min(by0_, py); by1_ = std::max(by1_, py);
            }
        }
    }

    void fill_glyph(std::uint16_t glyph, const Mat& m, const Color4& color, Canvas* dst) {
        std::vector<Segment> segs;
        if (!outline_segments(glyph, m, segs)) return;
        if (collecting_) { note_bounds(segs); return; }
        if (dst == nullptr) return;
        const Box box = box_of(segs, dst->w, dst->h);
        if (box.empty() || !spend_rasterize(box, segs, 2)) return;
        std::vector<float> cov;
        rasterize(segs, box, cov);
        for (int y = 0; y < box.height(); ++y) for (int x = 0; x < box.width(); ++x) {
            const float v = cov[static_cast<std::size_t>(y) * static_cast<std::size_t>(box.width()) + static_cast<std::size_t>(x)];
            if (v > 0) over(dst->px[static_cast<std::size_t>(box.y0 + y) * static_cast<std::size_t>(dst->w) + static_cast<std::size_t>(box.x0 + x)], Color4{color.r * v, color.g * v, color.b * v, color.a * v});
        }
    }

    // ---- gradients -----------------------------------------------------------------------------------------------------

    static constexpr std::uint16_t kMaxStops = 1024;
    static constexpr int kStopCost = 256;  // in pixels: reading and sorting one stop

    bool read_color_line(std::uint32_t at, bool var, ColorLine& line) {
        line.extend = colr_.u8(at);
        const std::uint16_t n = std::min(colr_.u16(at + 1), kMaxStops);
        line.stops.clear();
        if (!spend_pixels(n, kStopCost)) return false;
        for (std::uint16_t i = 0; i < n; ++i) {
            const std::size_t s = at + 3u + static_cast<std::size_t>(i) * (var ? 10u : 6u);
            line.stops.push_back(ColorStop{f2dot14(colr_.s16(s)), palette(colr_.u16(s + 2), f2dot14(colr_.s16(s + 4)))});
        }
        std::stable_sort(line.stops.begin(), line.stops.end(), [](const ColorStop& a, const ColorStop& b) { return a.t < b.t; });
        return !line.stops.empty();
    }
    static Color4 sample_line(const ColorLine& line, float t) {
        const std::vector<ColorStop>& st = line.stops;
        const float t0 = st.front().t, t1 = st.back().t;
        if (t1 > t0) {
            float u = (t - t0) / (t1 - t0);
            if (line.extend == 1) u = u - std::floor(u);
            else if (line.extend == 2) { u = std::fmod(u, 2.0f); if (u < 0) u += 2; if (u > 1) u = 2 - u; }
            else u = std::clamp(u, 0.0f, 1.0f);
            t = t0 + u * (t1 - t0);
        } else if (line.extend == 0 && t > t1) { return st.back().color; }
        if (t <= t0) return st.front().color;
        if (t >= t1) return st.back().color;
        const ColorStop* next = detail::next_stop(std::span<const ColorStop>(st), t);
        if (next == st.data() + st.size()) return st.back().color;
        const ColorStop &from = *(next - 1), &to = *next;
        const float span = to.t - from.t;
        const float k = span > 0 ? (t - from.t) / span : 1.0f;
        const Color4 &a = from.color, &b = to.color;
        return Color4{a.r + (b.r - a.r) * k, a.g + (b.g - a.g) * k, a.b + (b.b - a.b) * k, a.a + (b.a - a.a) * k};
    }

    struct Source {
        int kind = 0;  // 1 solid, 2 linear, 3 radial, 4 sweep
        Color4 solid;
        ColorLine line;
        Mat inverse;
        float p[8] = {};
        bool ok = false;
    };
    static int source_base_passes(std::uint8_t format) noexcept { return format <= 3 ? 1 : format <= 5 ? 5 : format <= 7 ? 6 : 10; }
    static int source_search_passes(const Source& src) noexcept {
        if (src.kind <= 1 || src.line.stops.size() <= 2) return 0;
        return static_cast<int>(std::bit_width(static_cast<std::uint32_t>(src.line.stops.size())));
    }
    static int source_extra_passes(const Source& src) noexcept {
        const int base = src.kind <= 1 ? 1 : src.kind == 2 ? 5 : src.kind == 3 ? 6 : 10;
        return (base - 1) + source_search_passes(src);
    }

    bool make_source(std::uint32_t off, const Mat& m, Source& src) {
        const std::uint8_t format = colr_.u8(off);
        src = Source{};
        if (!invert(m, src.inverse)) return false;
        switch (format) {
            case 2: case 3: src.kind = 1; src.solid = palette(colr_.u16(off + 1), f2dot14(colr_.s16(off + 3))); src.ok = true; return true;
            case 4: case 5: {
                src.kind = 2;
                if (!read_color_line(off + u24(off + 1), format == 5, src.line)) return false;
                for (int i = 0; i < 6; ++i) src.p[i] = colr_.s16(off + 4u + static_cast<std::size_t>(i) * 2u);
                src.ok = true;
                return true;
            }
            case 6: case 7: {
                src.kind = 3;
                if (!read_color_line(off + u24(off + 1), format == 7, src.line)) return false;
                src.p[0] = colr_.s16(off + 4); src.p[1] = colr_.s16(off + 6); src.p[2] = colr_.u16(off + 8);
                src.p[3] = colr_.s16(off + 10); src.p[4] = colr_.s16(off + 12); src.p[5] = colr_.u16(off + 14);
                src.ok = true;
                return true;
            }
            case 8: case 9: {
                src.kind = 4;
                if (!read_color_line(off + u24(off + 1), format == 9, src.line)) return false;
                src.p[0] = colr_.s16(off + 4); src.p[1] = colr_.s16(off + 6);
                src.p[2] = f2dot14(colr_.s16(off + 8)) * 3.14159265358979f; src.p[3] = f2dot14(colr_.s16(off + 10)) * 3.14159265358979f;
                src.ok = true;
                return true;
            }
            default: return false;
        }
    }
    static Color4 color_at(const Source& s, float dx, float dy) {
        const float x = s.inverse.ax(dx, dy), y = s.inverse.ay(dx, dy);
        if (s.kind == 1) return s.solid;
        if (s.kind == 2) {
            const float x0 = s.p[0], y0 = s.p[1], x1 = s.p[2], y1 = s.p[3], x2 = s.p[4], y2 = s.p[5];
            const float vx = x1 - x0, vy = y1 - y0, nx = x2 - x0, ny = y2 - y0;
            const float nn = nx * nx + ny * ny;
            float ex = vx, ey = vy;
            if (nn > 0) { const float k = (vx * nx + vy * ny) / nn; ex = vx - k * nx; ey = vy - k * ny; }
            const float dd = ex * ex + ey * ey;
            if (dd <= 0) return Color4{};
            return sample_line(s.line, ((x - x0) * ex + (y - y0) * ey) / dd);
        }
        if (s.kind == 3) {
            const float cx0 = s.p[0], cy0 = s.p[1], r0 = s.p[2], cx1 = s.p[3], cy1 = s.p[4], r1 = s.p[5];
            const float cdx = cx1 - cx0, cdy = cy1 - cy0, dr = r1 - r0;
            const float px = x - cx0, py = y - cy0;
            const float a = cdx * cdx + cdy * cdy - dr * dr;
            const float b = px * cdx + py * cdy + r0 * dr;
            const float c = px * px + py * py - r0 * r0;
            float t = 0;
            bool found = false;
            auto consider = [&](float cand) { if (r0 + cand * dr >= 0 && (!found || cand > t)) { t = cand; found = true; } };
            if (std::fabs(a) < 1e-9f) { if (std::fabs(b) > 1e-9f) consider(c / (2 * b)); }
            else {
                const float disc = b * b - a * c;
                if (disc >= 0) { const float sq = std::sqrt(disc); consider((b + sq) / a); consider((b - sq) / a); }
            }
            if (!found) return Color4{};
            return sample_line(s.line, t);
        }
        // sweep: counter-clockwise angle from the positive x axis
        const float cx = s.p[0], cy = s.p[1];
        constexpr float kTwoPi = 6.28318530717959f;
        float angle = static_cast<float>(jage::core::detmath::atan2(static_cast<double>(y - cy), static_cast<double>(x - cx)));
        if (angle < 0) angle += kTwoPi;
        float a0 = s.p[2], a1 = s.p[3];
        a0 = std::fmod(a0, kTwoPi); if (a0 < 0) a0 += kTwoPi;
        a1 = a0 + (s.p[3] - s.p[2]);
        if (a1 == a0) return Color4{};
        float d = angle - a0;
        if (a1 > a0) { while (d < 0) d += kTwoPi; } else { while (d > 0) d -= kTwoPi; }
        return sample_line(s.line, d / (a1 - a0));
    }

    // ---- the paint tree -----------------------------------------------------------------------------------------------

    bool read_transform(std::uint32_t off, Mat& op, std::uint32_t& child) const {
        const std::uint8_t format = colr_.u8(off);
        if (format < 12 || format > 31) return false;
        child = off + u24(off + 1);
        constexpr float kPi = 3.14159265358979f;
        auto fw = [&](std::size_t o) { return static_cast<float>(colr_.s16(o)); };
        op = Mat{};
        switch (format) {
            case 12: case 13: { const std::uint32_t t = off + u24(off + 4); op = Mat{fixed(t), fixed(t + 4), fixed(t + 8), fixed(t + 12), fixed(t + 16), fixed(t + 20)}; return true; }
            case 14: case 15: op = translation(fw(off + 4), fw(off + 6)); return true;
            case 16: case 17: op.xx = f2dot14(colr_.s16(off + 4)); op.yy = f2dot14(colr_.s16(off + 6)); return true;
            case 18: case 19: { Mat s; s.xx = f2dot14(colr_.s16(off + 4)); s.yy = f2dot14(colr_.s16(off + 6)); op = around(s, fw(off + 8), fw(off + 10)); return true; }
            case 20: case 21: op.xx = op.yy = f2dot14(colr_.s16(off + 4)); return true;
            case 22: case 23: { Mat s; s.xx = s.yy = f2dot14(colr_.s16(off + 4)); op = around(s, fw(off + 6), fw(off + 8)); return true; }
            case 24: case 25: case 26: case 27: {
                const float a = f2dot14(colr_.s16(off + 4)) * kPi;
                const float ca = static_cast<float>(jage::core::detmath::cos(static_cast<double>(a))), sa = static_cast<float>(jage::core::detmath::sin(static_cast<double>(a)));
                Mat r{ca, sa, -sa, ca, 0, 0};
                op = (format == 24 || format == 25) ? r : around(r, fw(off + 6), fw(off + 8));
                return true;
            }
            default: {
                const float sx = f2dot14(colr_.s16(off + 4)) * kPi, sy = f2dot14(colr_.s16(off + 6)) * kPi;
                Mat k{1, static_cast<float>(jage::core::detmath::tan(static_cast<double>(sy))), -static_cast<float>(jage::core::detmath::tan(static_cast<double>(sx))), 1, 0, 0};
                op = (format == 28 || format == 29) ? k : around(k, fw(off + 8), fw(off + 10));
                return true;
            }
        }
    }

    void fill_canvas(const Source& src, Canvas& dst) const {
        for (int y = 0; y < dst.h; ++y) for (int x = 0; x < dst.w; ++x) over(dst.px[static_cast<std::size_t>(y) * static_cast<std::size_t>(dst.w) + static_cast<std::size_t>(x)], color_at(src, static_cast<float>(x) + 0.5f, static_cast<float>(y) + 0.5f));
    }

    void paint_glyph(std::uint32_t child, std::uint16_t glyph, const Mat& m, Canvas* dst, int depth) {
        std::vector<Segment> segs;
        if (!outline_segments(glyph, m, segs)) return;
        if (collecting_) { note_bounds(segs); return; }
        if (dst == nullptr) return;
        const Box box = box_of(segs, dst->w, dst->h);
        if (box.empty() || !spend_rasterize(box, segs, 3)) return;
        std::vector<float> cov;
        rasterize(segs, box, cov);
        const auto at = [&](int x, int y) { return static_cast<std::size_t>(box.y0 + y) * static_cast<std::size_t>(dst->w) + static_cast<std::size_t>(box.x0 + x); };
        const auto cov_at = [&](int x, int y) { return cov[static_cast<std::size_t>(y) * static_cast<std::size_t>(box.width()) + static_cast<std::size_t>(x)]; };
        // the child paint is clipped to the glyph; transforms around a plain fill apply to the fill only
        Mat cm = m;
        std::uint32_t off = child;
        for (int guard = 0; guard < 16; ++guard) {
            Mat op;
            std::uint32_t next = 0;
            if (!read_transform(off, op, next)) break;
            if (--budget_ < 0 || !spend_work(kTransformCost)) return;
            cm = mul(cm, op);
            off = next;
        }
        Source src;
        if (make_source(off, cm, src)) {
            const int extra = source_extra_passes(src);
            if (extra > 0 && !spend_pixels(box.area(), extra)) return;
            for (int y = 0; y < box.height(); ++y) for (int x = 0; x < box.width(); ++x) {
                const float v = cov_at(x, y);
                if (v <= 0) continue;
                Color4 c = color_at(src, static_cast<float>(box.x0 + x) + 0.5f, static_cast<float>(box.y0 + y) + 0.5f);
                c.r *= v; c.g *= v; c.b *= v; c.a *= v;
                over(dst->px[at(x, y)], c);
            }
            return;
        }
        if (exhausted()) return;
        // the layer is the box alone, its paint drawn with the box' corner as the origin
        Canvas layer;
        layer.reset(box.width(), box.height());
        paint(off, mul(translation(-static_cast<float>(box.x0), -static_cast<float>(box.y0)), cm), &layer, depth + 1);
        for (int y = 0; y < box.height(); ++y) for (int x = 0; x < box.width(); ++x) {
            const float v = cov_at(x, y);
            if (v <= 0) continue;
            Color4 c = layer.px[static_cast<std::size_t>(y) * static_cast<std::size_t>(box.width()) + static_cast<std::size_t>(x)];
            c.r *= v; c.g *= v; c.b *= v; c.a *= v;
            over(dst->px[at(x, y)], c);
        }
    }

    void paint(std::uint32_t off, const Mat& m, Canvas* dst, int depth) {
        if (depth > 48 || --budget_ < 0 || exhausted() || !colr_.has(off, 1)) return;
        const std::uint8_t format = colr_.u8(off);
        switch (format) {
            case 1: {
                if (layer_list_ == 0 || !colr_.has(layer_list_, 4)) return;
                const std::size_t max_layers = std::min<std::size_t>(colr_.u32(layer_list_), (colr_.n - layer_list_ - 4u) / 4u);
                const std::size_t n = colr_.u8(off + 1);
                const std::size_t first = colr_.u32(off + 2);
                const std::size_t limit = first < max_layers ? std::min(n, max_layers - first) : 0u;
                for (std::size_t i = 0; i < limit; ++i) {
                    const std::uint32_t rel = colr_.u32(layer_list_ + 4u + (first + i) * 4u);
                    if (rel < colr_.n - layer_list_) paint(layer_list_ + rel, m, dst, depth + 1);
                    if (exhausted()) return;
                }
                return;
            }
            case 2: case 3: case 4: case 5: case 6: case 7: case 8: case 9: {
                Source src;
                const int base = source_base_passes(format);
                if (!collecting_ && dst != nullptr && spend_pixels(area_of(dst), base) && make_source(off, m, src)) {
                    const int extra = source_search_passes(src);
                    if (extra == 0 || spend_pixels(area_of(dst), extra)) fill_canvas(src, *dst);
                }
                return;
            }
            case 10: paint_glyph(off + u24(off + 1), colr_.u16(off + 4), m, dst, depth); return;
            case 11: {
                if (const std::uint32_t root = base_paint(colr_.u16(off + 1)); root != 0) paint(root, m, dst, depth + 1);
                return;
            }
            case 32: {
                const std::uint32_t source = off + u24(off + 1), backdrop = off + u24(off + 5);
                const int mode = colr_.u8(off + 4);
                if (collecting_ || dst == nullptr) { paint(source, m, dst, depth + 1); paint(backdrop, m, dst, depth + 1); return; }
                if (!spend_pixels(area_of(dst), 4)) return;
                Canvas s, b;
                s.reset(dst->w, dst->h);
                b.reset(dst->w, dst->h);
                paint(backdrop, m, &b, depth + 1);
                paint(source, m, &s, depth + 1);
                for (std::size_t i = 0; i < dst->px.size(); ++i) over(dst->px[i], composite(mode, s.px[i], b.px[i]));
                return;
            }
            default: {
                Mat op;
                std::uint32_t child = 0;
                if (read_transform(off, op, child)) paint(child, mul(m, op), dst, depth + 1);
                return;
            }
        }
    }
};

// ---- bitmaps ----------------------------------------------------------------------------------------------------------

struct Bitmap { std::uint32_t w = 0, h = 0; std::vector<std::uint8_t> rgba; };  // straight alpha

constexpr std::uint32_t kMaxBitmapSide = 1024;  // of a strike's PNG and of the glyph drawn from it, as a COLR glyph has

void warn_bitmap(std::uint32_t w, std::uint32_t h, const char* why) {
    core::emit(core::Severity::Warning, "assets", "font: a bitmap glyph of " + std::to_string(w) + " x " + std::to_string(h) + " pixels " + why + " " + std::to_string(kMaxBitmapSide) + " pixels a side and is not drawn");
}

bool decode_bitmap(std::span<const std::uint8_t> png, Bitmap& out) {
    ImageHeader header;
    if (!read_image_header(png, header)) return false;
    if (header.width > kMaxBitmapSide || header.height > kMaxBitmapSide) { warn_bitmap(header.width, header.height, "is over"); return false; }
    Image img;
    std::string error;
    if (!decode_png(png, img, error) || img.width == 0 || img.height == 0) return false;
    out.w = img.width; out.h = img.height;
    out.rgba.resize(static_cast<std::size_t>(img.width) * img.height * 4);
    if (img.format == PixelFormat::RGBA8) { out.rgba = img.pixels; return true; }
    if (img.format == PixelFormat::RGBA16) {
        for (std::size_t i = 0; i < out.rgba.size(); ++i) out.rgba[i] = static_cast<std::uint8_t>((static_cast<unsigned>(img.pixels[i * 2]) | static_cast<unsigned>(img.pixels[i * 2 + 1]) << 8) / 257);
        return true;
    }
    return false;
}

// Area average to `tw` x `th` (premultiplied), bilinear when enlarging.
void resample(const Bitmap& src, std::uint32_t tw, std::uint32_t th, std::vector<std::uint8_t>& out) {
    out.assign(static_cast<std::size_t>(tw) * th * 4, 0);
    const float sx = static_cast<float>(src.w) / static_cast<float>(tw), sy = static_cast<float>(src.h) / static_cast<float>(th);
    for (std::uint32_t y = 0; y < th; ++y) for (std::uint32_t x = 0; x < tw; ++x) {
        float x0 = static_cast<float>(x) * sx, x1 = static_cast<float>(x + 1) * sx, y0 = static_cast<float>(y) * sy, y1 = static_cast<float>(y + 1) * sy;
        if (sx < 1) { const float c = (x0 + x1) / 2 - 0.5f; x0 = c; x1 = c + 1; }
        if (sy < 1) { const float c = (y0 + y1) / 2 - 0.5f; y0 = c; y1 = c + 1; }
        float acc[4] = {0, 0, 0, 0}, weight = 0;
        for (int yy = jage::core::saturate_cast<int>(std::floor(y0)); yy < jage::core::saturate_cast<int>(std::ceil(y1)); ++yy) {
            const float wy = std::min(y1, static_cast<float>(yy + 1)) - std::max(y0, static_cast<float>(yy));
            if (wy <= 0) continue;
            const int cy = std::clamp(yy, 0, static_cast<int>(src.h) - 1);
            for (int xx = jage::core::saturate_cast<int>(std::floor(x0)); xx < jage::core::saturate_cast<int>(std::ceil(x1)); ++xx) {
                const float wx = std::min(x1, static_cast<float>(xx + 1)) - std::max(x0, static_cast<float>(xx));
                if (wx <= 0) continue;
                const int cx = std::clamp(xx, 0, static_cast<int>(src.w) - 1);
                const std::uint8_t* p = src.rgba.data() + (static_cast<std::size_t>(cy) * src.w + static_cast<std::size_t>(cx)) * 4;
                const float k = wx * wy, a = static_cast<float>(p[3]) / 255.0f;
                acc[0] += static_cast<float>(p[0]) * a * k; acc[1] += static_cast<float>(p[1]) * a * k; acc[2] += static_cast<float>(p[2]) * a * k; acc[3] += a * k;
                weight += k;
            }
        }
        std::uint8_t* o = out.data() + (static_cast<std::size_t>(y) * tw + x) * 4;
        if (weight <= 0 || acc[3] <= 0) continue;
        o[0] = static_cast<std::uint8_t>(std::clamp(acc[0] / acc[3] + 0.5f, 0.0f, 255.0f));
        o[1] = static_cast<std::uint8_t>(std::clamp(acc[1] / acc[3] + 0.5f, 0.0f, 255.0f));
        o[2] = static_cast<std::uint8_t>(std::clamp(acc[2] / acc[3] + 0.5f, 0.0f, 255.0f));
        o[3] = static_cast<std::uint8_t>(std::clamp(acc[3] / weight * 255.0f + 0.5f, 0.0f, 255.0f));
    }
}

// finishes a bitmap strike: scale from the strike's ppem to the requested size and place by the bearings
bool finish_bitmap(const Bitmap& bmp, float bearing_x, float bearing_y, float scale, ColorGlyph& out) {
    const float w = std::round(static_cast<float>(bmp.w) * scale), h = std::round(static_cast<float>(bmp.h) * scale);
    constexpr float kSide = static_cast<float>(kMaxBitmapSide);
    if (!(w <= kSide && h <= kSide)) { warn_bitmap(bmp.w, bmp.h, "scales past"); return false; }  // a size that is not a number is refused too
    const std::uint32_t tw = std::max<std::uint32_t>(1, static_cast<std::uint32_t>(w)), th = std::max<std::uint32_t>(1, static_cast<std::uint32_t>(h));
    out.width = tw; out.height = th;
    out.bearing_x = bearing_x * scale; out.bearing_y = bearing_y * scale;
    if (tw == bmp.w && th == bmp.h) out.rgba = bmp.rgba; else resample(bmp, tw, th, out.rgba);
    return true;
}

}  // namespace

bool Font::has_color_glyph(std::uint16_t glyph) const {
    if (color_ == nullptr || buffers_ == nullptr) return false;
    const detail::Reader file(buffers_->data.data(), buffers_->data.size());
    if (color_->colr != 0) {
        const detail::Reader colr(file.p + color_->colr, color_->colr_length), cpal(file.p + color_->cpal, color_->cpal_length);
        if (ColrRenderer(*this, colr, cpal).has_glyph(glyph)) return true;
    }
    if (color_->cblc != 0) {
        const detail::Reader cblc(file.p + color_->cblc, color_->cblc_length);
        const std::uint32_t sizes = cblc.u32(4);
        for (std::uint32_t i = 0; i < sizes && i < 64; ++i) {
            const std::size_t at = 8 + static_cast<std::size_t>(i) * 48;
            if (glyph >= cblc.u16(at + 40) && glyph <= cblc.u16(at + 42)) {
                const std::uint32_t array = cblc.u32(at), n = std::min<std::uint32_t>(cblc.u32(at + 8), static_cast<std::uint32_t>(cblc.n / 8));
                for (std::uint32_t k = 0; k < n; ++k) if (glyph >= cblc.u16(array + k * 8u) && glyph <= cblc.u16(array + k * 8u + 2)) return true;
            }
        }
    }
    if (color_->sbix != 0) {
        const detail::Reader sbix(file.p + color_->sbix, color_->sbix_length);
        const std::uint32_t strikes = sbix.u32(4);
        for (std::uint32_t i = 0; i < strikes && i < 64; ++i) {
            const detail::Reader strike = sbix.sub(sbix.u32(8u + i * 4u));
            if (glyph < glyph_count_ && strike.u32(4u + (static_cast<std::size_t>(glyph) + 1) * 4u) > strike.u32(4u + static_cast<std::size_t>(glyph) * 4u)) return true;
        }
    }
    return false;
}

bool Font::color_glyph(std::uint16_t glyph, float pixel_size, ColorGlyph& out) const {
    out = ColorGlyph{};
    if (color_ == nullptr || buffers_ == nullptr || pixel_size <= 0) return false;
    const detail::Reader file(buffers_->data.data(), buffers_->data.size());
    if (color_->colr != 0) {
        const detail::Reader colr(file.p + color_->colr, color_->colr_length), cpal(file.p + color_->cpal, color_->cpal_length);
        ColrRenderer renderer(*this, colr, cpal);
        if (renderer.has_glyph(glyph)) {
            float x0, y0, x1, y1;
            const bool has_bounds = renderer.bounds(glyph, x0, y0, x1, y1);
            if (renderer.exhausted()) {
                core::emit(core::Severity::Warning, "assets", "font: colour glyph " + std::to_string(glyph) + " exceeded its paint budget");
                return false;
            }
            if (!has_bounds && !renderer.clip_box(glyph, x0, y0, x1, y1)) return false;
            float cx0, cy0, cx1, cy1;
            if (renderer.clip_box(glyph, cx0, cy0, cx1, cy1)) { x0 = std::max(x0, cx0); y0 = std::max(y0, cy0); x1 = std::min(x1, cx1); y1 = std::min(y1, cy1); }
            const float scale = pixel_size / static_cast<float>(upem_);
            constexpr float kMaxExtent = 1.0e6f;  // a glyph wider than the 1024 pixels below, whatever the bounds say, stays out of int
            if (!(std::fabs(x0 * scale) <= kMaxExtent && std::fabs(y0 * scale) <= kMaxExtent && std::fabs(x1 * scale) <= kMaxExtent && std::fabs(y1 * scale) <= kMaxExtent)) return false;
            const int left = jage::core::saturate_cast<int>(std::floor(x0 * scale)) - 1, right = jage::core::saturate_cast<int>(std::ceil(x1 * scale)) + 1;
            const int bottom = jage::core::saturate_cast<int>(std::floor(y0 * scale)) - 1, top = jage::core::saturate_cast<int>(std::ceil(y1 * scale)) + 1;
            const int w = right - left, h = top - bottom;
            if (w <= 0 || h <= 0 || w > 1024 || h > 1024) return false;
            Canvas canvas;
            canvas.reset(w, h);
            Mat base;
            base.xx = scale; base.yy = -scale; base.dx = -static_cast<float>(left); base.dy = static_cast<float>(top);
            (void)renderer.draw_glyph(glyph, base, &canvas, pixel_size);
            if (renderer.exhausted()) {
                core::emit(core::Severity::Warning, "assets", "font: colour glyph " + std::to_string(glyph) + " exceeded its paint budget");
                return false;
            }
            out.width = static_cast<std::uint32_t>(w); out.height = static_cast<std::uint32_t>(h);
            out.bearing_x = static_cast<float>(left); out.bearing_y = static_cast<float>(top);
            out.rgba.resize(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4);
            for (std::size_t i = 0; i < canvas.px.size(); ++i) {
                const Color4& c = canvas.px[i];
                std::uint8_t* o = out.rgba.data() + i * 4;
                if (c.a <= 0) { o[0] = o[1] = o[2] = o[3] = 0; continue; }
                o[0] = static_cast<std::uint8_t>(std::clamp(c.r / c.a * 255.0f + 0.5f, 0.0f, 255.0f));
                o[1] = static_cast<std::uint8_t>(std::clamp(c.g / c.a * 255.0f + 0.5f, 0.0f, 255.0f));
                o[2] = static_cast<std::uint8_t>(std::clamp(c.b / c.a * 255.0f + 0.5f, 0.0f, 255.0f));
                o[3] = static_cast<std::uint8_t>(std::clamp(c.a * 255.0f + 0.5f, 0.0f, 255.0f));
            }
            return true;
        }
    }
    if (color_->cblc != 0) {
        const detail::Reader cblc(file.p + color_->cblc, color_->cblc_length), cbdt(file.p + color_->cbdt, color_->cbdt_length);
        const std::uint32_t sizes = cblc.u32(4);
        std::size_t best = 0;
        float best_ppem = 0;
        bool found = false;
        for (std::uint32_t i = 0; i < sizes && i < 64; ++i) {
            const std::size_t at = 8 + static_cast<std::size_t>(i) * 48;
            if (glyph < cblc.u16(at + 40) || glyph > cblc.u16(at + 42)) continue;
            const float ppem = cblc.u8(at + 45);
            const bool better = !found || (ppem >= pixel_size && (best_ppem < pixel_size || ppem < best_ppem)) || (ppem < pixel_size && best_ppem < pixel_size && ppem > best_ppem);
            if (better) { best = at; best_ppem = ppem; found = true; }
        }
        if (found) {
            const std::uint32_t array = cblc.u32(best), n = std::min<std::uint32_t>(cblc.u32(best + 8), static_cast<std::uint32_t>(cblc.n / 8));
            for (std::uint32_t k = 0; k < n; ++k) {
                const std::size_t entry = array + static_cast<std::size_t>(k) * 8;
                if (glyph < cblc.u16(entry) || glyph > cblc.u16(entry + 2)) continue;
                const detail::Reader sub = cblc.sub(array + cblc.u32(entry + 4));
                const std::uint16_t index_format = sub.u16(0), image_format = sub.u16(2);
                const std::uint32_t image_base = sub.u32(4);
                const std::size_t slot = glyph - cblc.u16(entry);
                std::uint32_t start = 0, end = 0;
                std::size_t metrics_at = 0;
                bool has_metrics = false;
                if (index_format == 1) { start = sub.u32(8 + slot * 4); end = sub.u32(12 + slot * 4); }
                else if (index_format == 3) { start = sub.u16(8 + slot * 2); end = sub.u16(10 + slot * 2); }
                else if (index_format == 2) { const std::uint32_t size = sub.u32(8); start = static_cast<std::uint32_t>(slot) * size; end = start + size; }
                else continue;
                if (end <= start) continue;
                const std::size_t data = static_cast<std::size_t>(image_base) + start;
                std::size_t png_at;
                float bear_x = 0, bear_y = 0;
                if (image_format == 17) { bear_x = static_cast<std::int8_t>(cbdt.u8(data + 2)); bear_y = static_cast<std::int8_t>(cbdt.u8(data + 3)); png_at = data + 5; }
                else if (image_format == 18) { bear_x = static_cast<std::int8_t>(cbdt.u8(data + 2)); bear_y = static_cast<std::int8_t>(cbdt.u8(data + 3)); png_at = data + 8; }
                else if (image_format == 19) {
                    // metrics sit in the index subtable (format 2: big metrics after the image size)
                    metrics_at = 12; has_metrics = index_format == 2;
                    if (has_metrics) { bear_x = static_cast<std::int8_t>(sub.u8(metrics_at + 2)); bear_y = static_cast<std::int8_t>(sub.u8(metrics_at + 3)); }
                    png_at = data;
                } else continue;
                const std::uint32_t len = cbdt.u32(png_at);
                if (!cbdt.has(png_at + 4, len)) continue;
                Bitmap bmp;
                if (!decode_bitmap(std::span<const std::uint8_t>(cbdt.p + png_at + 4, len), bmp)) continue;
                return finish_bitmap(bmp, bear_x, bear_y, pixel_size / std::max(best_ppem, 1.0f), out);
            }
        }
    }
    if (color_->sbix != 0) {
        const detail::Reader sbix(file.p + color_->sbix, color_->sbix_length);
        const std::uint32_t strikes = sbix.u32(4);
        std::uint32_t best = 0;
        float best_ppem = 0;
        bool found = false;
        for (std::uint32_t i = 0; i < strikes && i < 64; ++i) {
            const detail::Reader strike = sbix.sub(sbix.u32(8u + i * 4u));
            const float ppem = strike.u16(0);
            if (glyph >= glyph_count_ || strike.u32(4u + (static_cast<std::size_t>(glyph) + 1) * 4u) <= strike.u32(4u + static_cast<std::size_t>(glyph) * 4u)) continue;
            const bool better = !found || (ppem >= pixel_size && (best_ppem < pixel_size || ppem < best_ppem)) || (ppem < pixel_size && best_ppem < pixel_size && ppem > best_ppem);
            if (better) { best = i; best_ppem = ppem; found = true; }
        }
        if (found) {
            const detail::Reader strike = sbix.sub(sbix.u32(8u + best * 4u));
            std::uint16_t g = glyph;
            for (int hop = 0; hop < 4; ++hop) {
                const std::uint32_t start = strike.u32(4u + static_cast<std::size_t>(g) * 4u), end = strike.u32(4u + (static_cast<std::size_t>(g) + 1) * 4u);
                if (end < start + 8 || !strike.has(start, end - start)) return false;
                const std::uint32_t type = strike.u32(start + 4);
                if (type == 0x64757065) { g = strike.u16(start + 8); continue; }  // 'dupe'
                if (type != 0x706E6720) return false;                              // 'png '
                Bitmap bmp;
                if (!decode_bitmap(std::span<const std::uint8_t>(strike.p + start + 8, end - start - 8), bmp)) return false;
                const float origin_x = strike.s16(start), origin_y = strike.s16(start + 2);
                return finish_bitmap(bmp, origin_x, origin_y + static_cast<float>(bmp.h), pixel_size / std::max(best_ppem, 1.0f), out);
            }
        }
    }
    return false;
}

}  // namespace jage::assets
