// Signed distance fields from outlines, shelf-packed atlases per script coverage, the font importer and its derivation.
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "font_internal.hpp"
#include "jage/assets/font.hpp"
#include "jage/assets/image.hpp"
#include "jage/core/command.hpp"
#include "jage/core/saturate.hpp"
#include "jage/platform/file.hpp"

// No fused multiply-adds: every operation rounds on its own, so the atlas bytes are the same on every compiler and CPU.
#if defined(__clang__)
#pragma STDC FP_CONTRACT OFF
#pragma clang fp contract(off)
#elif defined(_MSC_VER)
#pragma fp_contract(off)
#else
#pragma STDC FP_CONTRACT OFF
#endif

namespace jage::assets {
namespace {

using Seg = detail::Segment;

void flatten(const GlyphOutline& o, float scale, std::vector<Seg>& segs) {
    for (const auto& c : o.contours) {
        if (c.size() < 2) continue;
        std::vector<GlyphPoint> pts;
        if (!o.cubic) {
            // TrueType: implied on-curve points between consecutive off-curve points; start on an on-curve point
            std::size_t start = 0;
            while (start < c.size() && !c[start].on_curve) ++start;
            if (start == c.size()) { GlyphPoint mid{(c[0].x + c[1].x) / 2, (c[0].y + c[1].y) / 2, true}; pts.push_back(mid); start = 1; for (std::size_t i = 0; i < c.size(); ++i) pts.push_back(c[(1 + i) % c.size()]); pts.push_back(mid); }
            else { for (std::size_t i = 0; i <= c.size(); ++i) pts.push_back(c[(start + i) % c.size()]); }
            GlyphPoint prev = pts[0];
            for (std::size_t i = 1; i < pts.size(); ++i) {
                const GlyphPoint& p = pts[i];
                if (p.on_curve) { segs.push_back(Seg{prev.x * scale, prev.y * scale, p.x * scale, p.y * scale}); prev = p; continue; }
                GlyphPoint next = i + 1 < pts.size() ? pts[i + 1] : pts[0];
                if (!next.on_curve) next = GlyphPoint{(p.x + next.x) / 2, (p.y + next.y) / 2, true};
                const int n = 8;
                GlyphPoint last = prev;
                for (int k = 1; k <= n; ++k) {
                    const float t = static_cast<float>(k) / n, u = 1 - t;
                    const GlyphPoint q{u * u * prev.x + 2 * u * t * p.x + t * t * next.x, u * u * prev.y + 2 * u * t * p.y + t * t * next.y, true};
                    segs.push_back(Seg{last.x * scale, last.y * scale, q.x * scale, q.y * scale});
                    last = q;
                }
                prev = next;
                if (i + 1 < pts.size() && !pts[i + 1].on_curve) { /* the implied point was consumed */ }
                else ++i;
            }
        } else {
            // CFF: on-curve points separated by pairs of control points
            GlyphPoint prev = c[0];
            std::size_t i = 1;
            while (i <= c.size()) {
                const GlyphPoint& p = c[i % c.size()];
                if (p.on_curve) { segs.push_back(Seg{prev.x * scale, prev.y * scale, p.x * scale, p.y * scale}); prev = p; ++i; continue; }
                if (i + 2 > c.size() + 1) break;
                const GlyphPoint& c1 = p;
                const GlyphPoint& c2 = c[(i + 1) % c.size()];
                const GlyphPoint& end = c[(i + 2) % c.size()];
                const int n = 10;
                GlyphPoint last = prev;
                for (int k = 1; k <= n; ++k) {
                    const float t = static_cast<float>(k) / n, u = 1 - t;
                    const GlyphPoint q{u * u * u * prev.x + 3 * u * u * t * c1.x + 3 * u * t * t * c2.x + t * t * t * end.x, u * u * u * prev.y + 3 * u * u * t * c1.y + 3 * u * t * t * c2.y + t * t * t * end.y, true};
                    segs.push_back(Seg{last.x * scale, last.y * scale, q.x * scale, q.y * scale});
                    last = q;
                }
                prev = end;
                i += 3;
            }
        }
    }
}

float seg_distance(const Seg& s, float px, float py) {
    const float dx = s.x1 - s.x0, dy = s.y1 - s.y0;
    const float len2 = dx * dx + dy * dy;
    float t = len2 > 0 ? ((px - s.x0) * dx + (py - s.y0) * dy) / len2 : 0;
    t = std::clamp(t, 0.0f, 1.0f);
    const float cx = s.x0 + t * dx - px, cy = s.y0 + t * dy - py;
    return std::sqrt(cx * cx + cy * cy);
}
// The crossings of the horizontal line y = py with the outline: x of the crossing and the winding step.
struct Crossing { float x; int step; };
void row_crossings(const std::vector<Seg>& segs, float py, std::vector<Crossing>& out) {
    out.clear();
    for (const Seg& s : segs) {
        if ((s.y0 <= py) != (s.y1 <= py)) {
            const float t = (py - s.y0) / (s.y1 - s.y0);
            out.push_back(Crossing{s.x0 + t * (s.x1 - s.x0), s.y1 > s.y0 ? 1 : -1});
        }
    }
}

// Where the outline's own pieces meet: splits closer than this to a piece's end are dropped, an end this close to a piece touches it.
constexpr float kMeet = 1e-4f;
// How far from a piece's middle the fill is probed on each side (pixels; at most a quarter of the piece).
constexpr float kSide = 1e-3f;

int winding_at(const std::vector<Seg>& segs, float px, float py) {
    int w = 0;
    for (const Seg& s : segs) {
        if ((s.y0 <= py) == (s.y1 <= py)) continue;
        const float t = (py - s.y0) / (s.y1 - s.y0);
        if (s.x0 + t * (s.x1 - s.x0) > px) w += s.y1 > s.y0 ? 1 : -1;
    }
    return w;
}
void cut_at(const Seg& s, float t, std::vector<float>& cuts) {
    const float len = std::sqrt((s.x1 - s.x0) * (s.x1 - s.x0) + (s.y1 - s.y0) * (s.y1 - s.y0));
    if (t * len > kMeet && (1.0f - t) * len > kMeet) cuts.push_back(t);
}
void touch(const Seg& s, float px, float py, std::vector<float>& cuts) {
    const float dx = s.x1 - s.x0, dy = s.y1 - s.y0;
    const float len2 = dx * dx + dy * dy;
    if (len2 <= 0) return;
    const float t = ((px - s.x0) * dx + (py - s.y0) * dy) / len2;
    if (t <= 0 || t >= 1) return;
    const float cx = s.x0 + t * dx - px, cy = s.y0 + t * dy - py;
    if (cx * cx + cy * cy <= kMeet * kMeet) cut_at(s, t, cuts);
}

// The boundary of the filled shape: every segment split where another crosses or touches it, and a piece with the same fill
// on both sides dropped, so contours that overlap (variable fonts keep them) leave no edge inside the union.
void union_boundary(const std::vector<Seg>& segs, std::vector<Seg>& out) {
    out.clear();
    const std::size_t n = segs.size();
    struct Box { float xmin, xmax, ymin, ymax; };
    std::vector<Box> box(n);
    for (std::size_t i = 0; i < n; ++i) box[i] = Box{std::min(segs[i].x0, segs[i].x1) - kMeet, std::max(segs[i].x0, segs[i].x1) + kMeet, std::min(segs[i].y0, segs[i].y1) - kMeet, std::max(segs[i].y0, segs[i].y1) + kMeet};
    std::vector<std::uint32_t> order(n);
    for (std::uint32_t i = 0; i < n; ++i) order[i] = i;
    std::sort(order.begin(), order.end(), [&](std::uint32_t a, std::uint32_t b) { return box[a].ymin != box[b].ymin ? box[a].ymin < box[b].ymin : a < b; });
    std::vector<std::vector<float>> cuts(n);
    for (std::size_t oi = 0; oi < n; ++oi) {
        const std::uint32_t i = order[oi];
        const Seg& a = segs[i];
        for (std::size_t oj = oi + 1; oj < n && box[order[oj]].ymin <= box[i].ymax; ++oj) {
            const std::uint32_t j = order[oj];
            if (box[j].xmin > box[i].xmax || box[j].xmax < box[i].xmin) continue;
            const Seg& b = segs[j];
            const float rx = a.x1 - a.x0, ry = a.y1 - a.y0, sx = b.x1 - b.x0, sy = b.y1 - b.y0;
            const float den = rx * sy - ry * sx;
            if (den != 0) {
                const float qx = b.x0 - a.x0, qy = b.y0 - a.y0;
                const float t = (qx * sy - qy * sx) / den, u = (qx * ry - qy * rx) / den;
                if (t >= 0 && t <= 1 && u >= 0 && u <= 1) { cut_at(a, t, cuts[i]); cut_at(b, u, cuts[j]); }
            }
            touch(a, b.x0, b.y0, cuts[i]); touch(a, b.x1, b.y1, cuts[i]);
            touch(b, a.x0, a.y0, cuts[j]); touch(b, a.x1, a.y1, cuts[j]);
        }
    }
    for (std::size_t i = 0; i < n; ++i) {
        const Seg& s = segs[i];
        std::vector<float>& c = cuts[i];
        std::sort(c.begin(), c.end());
        const float seg_len = std::sqrt((s.x1 - s.x0) * (s.x1 - s.x0) + (s.y1 - s.y0) * (s.y1 - s.y0));
        float t0 = 0, x0 = s.x0, y0 = s.y0;
        for (std::size_t k = 0; k <= c.size(); ++k) {
            const bool last = k == c.size();
            const float t1 = last ? 1.0f : c[k];
            if (!last && (t1 - t0) * seg_len <= kMeet) continue;  // one point found by two formulas is one cut
            const float x1 = last ? s.x1 : s.x0 + t1 * (s.x1 - s.x0), y1 = last ? s.y1 : s.y0 + t1 * (s.y1 - s.y0);
            const float dx = x1 - x0, dy = y1 - y0;
            const float len = std::sqrt(dx * dx + dy * dy);
            if (len > kMeet) {
                const float h = std::min(kSide, len * 0.25f) / len;
                const float mx = (x0 + x1) * 0.5f, my = (y0 + y1) * 0.5f;
                const bool left = winding_at(segs, mx - dy * h, my + dx * h) != 0, right = winding_at(segs, mx + dy * h, my - dx * h) != 0;
                if (left != right) out.push_back(Seg{x0, y0, x1, y1});
            }
            t0 = t1; x0 = x1; y0 = y1;
        }
    }
}

}  // namespace

namespace detail {
void flatten_outline(const GlyphOutline& outline, float scale, std::vector<Segment>& segments) { flatten(outline, scale, segments); }
}  // namespace detail

bool render_sdf(const Font& font, std::uint16_t glyph, float pixel_size, float radius, GlyphBitmap& out) {
    GlyphOutline o;
    if (!font.outline(glyph, o)) return false;
    render_outline_sdf(o, pixel_size / static_cast<float>(font.units_per_em()), radius, out);
    return true;
}

void render_outline_sdf(const GlyphOutline& outline, float scale, float radius, GlyphBitmap& out) {
    std::vector<Seg> segs;
    flatten(outline, scale, segs);
    out = GlyphBitmap{};
    if (segs.empty()) return;  // a space
    float xmin = 1e9f, ymin = 1e9f, xmax = -1e9f, ymax = -1e9f;
    for (const Seg& s : segs) { xmin = std::min({xmin, s.x0, s.x1}); xmax = std::max({xmax, s.x0, s.x1}); ymin = std::min({ymin, s.y0, s.y1}); ymax = std::max({ymax, s.y0, s.y1}); }
    const float pad = radius + 1;
    const int x0 = jage::core::saturate_cast<int>(std::floor(xmin - pad)), y0 = jage::core::saturate_cast<int>(std::floor(ymin - pad)), x1 = jage::core::saturate_cast<int>(std::ceil(xmax + pad)), y1 = jage::core::saturate_cast<int>(std::ceil(ymax + pad));
    out.width = static_cast<std::uint32_t>(x1 - x0);
    out.height = static_cast<std::uint32_t>(y1 - y0);
    out.bearing_x = static_cast<float>(x0);
    out.bearing_y = static_cast<float>(y1);  // top edge above the baseline (y up in font space)
    out.pixels.assign(static_cast<std::size_t>(out.width) * out.height, 0);
    // the distance is to the filled shape's boundary, the sign from the winding of every contour
    std::vector<Seg> edge;
    union_boundary(segs, edge);
    // A pixel saturates at the radius: each row keeps only segments within that band, the sign comes from the row's crossings.
    struct Bounds { float xmin, xmax, ymin, ymax; };
    std::vector<Bounds> bounds(edge.size());
    for (std::size_t i = 0; i < edge.size(); ++i) bounds[i] = Bounds{std::min(edge[i].x0, edge[i].x1), std::max(edge[i].x0, edge[i].x1), std::min(edge[i].y0, edge[i].y1), std::max(edge[i].y0, edge[i].y1)};
    const float reach = radius * 1.05f + 0.01f;
    std::vector<std::uint32_t> near_row;
    std::vector<Crossing> crossings;
    for (std::uint32_t py = 0; py < out.height; ++py) {
        const float sy = static_cast<float>(y1) - static_cast<float>(py) - 0.5f;  // rows top-down
        near_row.clear();
        for (std::uint32_t i = 0; i < edge.size(); ++i) if (bounds[i].ymax >= sy - reach && bounds[i].ymin <= sy + reach) near_row.push_back(i);
        row_crossings(segs, sy, crossings);
        for (std::uint32_t px = 0; px < out.width; ++px) {
            const float sx = static_cast<float>(x0) + static_cast<float>(px) + 0.5f;
            float d = 1e9f;
            for (const std::uint32_t i : near_row) if (bounds[i].xmax >= sx - reach && bounds[i].xmin <= sx + reach) d = std::min(d, seg_distance(edge[i], sx, sy));
            int w = 0;
            for (const Crossing& c : crossings) if (c.x > sx) w += c.step;
            const bool inside = w != 0;
            const float signed_d = inside ? d : -d;
            const float v = std::clamp(signed_d / radius * 0.5f + 0.5f, 0.0f, 1.0f);
            out.pixels[static_cast<std::size_t>(py) * out.width + px] = static_cast<std::uint8_t>(jage::core::saturate_cast<long>(std::round(v * 255.0f)));
        }
    }
}

std::vector<std::pair<std::uint32_t, std::uint32_t>> script_ranges(std::string_view script) {
    if (script == "latin") return {{0x20, 0x7E}, {0xA0, 0xFF}};
    if (script == "latin-ext") return {{0x20, 0x7E}, {0xA0, 0x24F}, {0x2000, 0x206F}, {0x20A0, 0x20CF}};
    if (script == "cyrillic") return {{0x20, 0x7E}, {0x400, 0x4FF}};
    if (script == "greek") return {{0x20, 0x7E}, {0x370, 0x3FF}};
    if (script == "cjk") return {{0x20, 0x7E}, {0x3000, 0x30FF}, {0x4E00, 0x9FFF}};
    if (script == "arabic") return {{0x20, 0x7E}, {0x600, 0x6FF}, {0x750, 0x77F}, {0x8A0, 0x8FF}, {0xFB50, 0xFDFF}, {0xFE70, 0xFEFF}};  // letters, Persian and Urdu extensions, presentation forms A and B
    if (script == "hebrew") return {{0x20, 0x7E}, {0x590, 0x5FF}};
    if (script == "emoji") return {{0x20, 0x7E}, {0x2600, 0x27BF}, {0x1F300, 0x1FAFF}};
    if (script == "all") return {{0x20, 0x10FFFF}};
    return {{0x20, 0x7E}};
}

bool build_atlas(const Font& font, const AtlasTarget& target, FontAtlas& out, std::string& error) {
    std::vector<std::pair<std::uint32_t, std::uint32_t>> ranges = target.ranges.empty() ? font.coverage() : target.ranges;
    std::vector<std::uint32_t> cps;
    for (const auto& [a, b] : ranges) for (std::uint32_t c = a; c <= b && cps.size() < 65536; ++c) if (font.glyph_index(c) != 0) cps.push_back(c);
    if (target.ranges.empty() && cps.size() > 2048) cps.resize(2048);
    if (cps.empty()) { error = "atlas: the font covers none of the requested codepoints"; return false; }
    struct Item { std::uint32_t cp; std::uint16_t g; GlyphBitmap bmp; };
    std::vector<Item> items;
    std::unordered_map<std::uint16_t, std::size_t> by_glyph;
    for (const std::uint32_t cp : cps) {
        const std::uint16_t g = font.glyph_index(cp);
        if (by_glyph.contains(g)) { items.push_back(Item{cp, g, items[by_glyph[g]].bmp}); continue; }
        Item it{cp, g, {}};
        if (!render_sdf(font, g, target.pixel_size, target.radius, it.bmp)) { error = "atlas: glyph outline failed"; return false; }
        by_glyph[g] = items.size();
        items.push_back(std::move(it));
    }
    // shelf packing, tallest first; equal heights keep code point order, so the layout is the same on every standard library
    std::vector<std::size_t> order(items.size());
    for (std::size_t i = 0; i < order.size(); ++i) order[i] = i;
    std::sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) { return items[a].bmp.height != items[b].bmp.height ? items[a].bmp.height > items[b].bmp.height : a < b; });
    const std::uint32_t width = target.max_width;
    std::uint32_t shelf_y = 0, shelf_h = 0, cursor_x = 0;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> pos(items.size());
    for (const std::size_t i : order) {
        const GlyphBitmap& b = items[i].bmp;
        if (b.width == 0) { pos[i] = {0, 0}; continue; }
        if (cursor_x + b.width + 1 > width) { shelf_y += shelf_h + 1; cursor_x = 0; shelf_h = 0; }
        if (b.width + 1 > width) { error = "atlas: a glyph is wider than the atlas"; return false; }
        pos[i] = {cursor_x, shelf_y};
        cursor_x += b.width + 1;
        shelf_h = std::max(shelf_h, b.height);
    }
    const std::uint32_t height = shelf_y + shelf_h + 1;
    if (height > 8192) { error = "atlas: taller than 8192 (split the coverage)"; return false; }
    out = FontAtlas{};
    out.width = width; out.height = height;
    out.pixel_size = target.pixel_size; out.radius = target.radius;
    const float scale = target.pixel_size / static_cast<float>(font.units_per_em());
    out.ascender = font.ascender() * scale; out.descender = font.descender() * scale; out.line_gap = font.line_gap() * scale;
    out.pixels.assign(static_cast<std::size_t>(width) * height, 0);
    for (std::size_t i = 0; i < items.size(); ++i) {
        const Item& it = items[i];
        AtlasGlyph ag;
        ag.codepoint = it.cp; ag.glyph = it.g;
        ag.x = pos[i].first; ag.y = pos[i].second; ag.width = it.bmp.width; ag.height = it.bmp.height;
        ag.bearing_x = it.bmp.bearing_x; ag.bearing_y = it.bmp.bearing_y;
        ag.advance = font.metrics(it.g).advance * scale;
        for (std::uint32_t y = 0; y < it.bmp.height; ++y) std::memcpy(out.pixels.data() + static_cast<std::size_t>(ag.y + y) * width + ag.x, it.bmp.pixels.data() + static_cast<std::size_t>(y) * it.bmp.width, it.bmp.width);
        out.glyphs.push_back(ag);
    }
    // Kerning: walk the font's own pairs, expanded to the atlas entries and ordered by (left entry, right entry).
    std::unordered_map<std::uint16_t, std::vector<std::uint32_t>> entries_of;
    for (std::size_t i = 0; i < out.glyphs.size(); ++i) entries_of[out.glyphs[i].glyph].push_back(static_cast<std::uint32_t>(i));
    struct Pair { std::uint32_t li, ri; float value; };
    std::vector<Pair> pairs;
    out.kerning_pairs_scanned = 0;
    for (const auto& [key, value] : font.kerning_table()) {
        ++out.kerning_pairs_scanned;
        if (value == 0) continue;
        const auto l = entries_of.find(static_cast<std::uint16_t>(key >> 16));
        const auto r = entries_of.find(static_cast<std::uint16_t>(key & 0xFFFFu));
        if (l == entries_of.end() || r == entries_of.end()) continue;
        for (const std::uint32_t li : l->second) for (const std::uint32_t ri : r->second) pairs.push_back({li, ri, value});
    }
    std::sort(pairs.begin(), pairs.end(), [](const Pair& a, const Pair& b) { return a.li != b.li ? a.li < b.li : a.ri < b.ri; });
    out.kerning.reserve(pairs.size());
    for (const Pair& p : pairs) out.kerning.emplace_back(kerning_key(out.glyphs[p.li].codepoint, out.glyphs[p.ri].codepoint), p.value * scale);
    return true;
}

std::vector<std::uint8_t> serialize_atlas(const FontAtlas& a) {
    std::vector<std::uint8_t> out(reinterpret_cast<const std::uint8_t*>("JAGEFNT2"), reinterpret_cast<const std::uint8_t*>("JAGEFNT2") + 8);
    auto u32 = [&](std::uint32_t v) { const auto* p = reinterpret_cast<const std::uint8_t*>(&v); out.insert(out.end(), p, p + 4); };
    auto f32 = [&](float v) { const auto* p = reinterpret_cast<const std::uint8_t*>(&v); out.insert(out.end(), p, p + 4); };
    u32(a.width); u32(a.height); f32(a.pixel_size); f32(a.radius); f32(a.ascender); f32(a.descender); f32(a.line_gap);
    u32(static_cast<std::uint32_t>(a.glyphs.size())); u32(static_cast<std::uint32_t>(a.kerning.size()));
    for (const AtlasGlyph& g : a.glyphs) { u32(g.codepoint); u32(g.glyph); u32(g.x); u32(g.y); u32(g.width); u32(g.height); f32(g.bearing_x); f32(g.bearing_y); f32(g.advance); }
    for (const auto& [k, v] : a.kerning) { u32(static_cast<std::uint32_t>(k >> 32)); u32(static_cast<std::uint32_t>(k)); f32(v); }
    out.insert(out.end(), a.pixels.begin(), a.pixels.end());
    return out;
}

bool deserialize_atlas(std::span<const std::uint8_t> b, FontAtlas& a) {
    if (b.size() < 44 || std::memcmp(b.data(), "JAGEFNT2", 8) != 0) return false;
    std::size_t p = 8;
    auto u32 = [&]() { std::uint32_t v; std::memcpy(&v, b.data() + p, 4); p += 4; return v; };
    auto f32 = [&]() { float v; std::memcpy(&v, b.data() + p, 4); p += 4; return v; };
    a = FontAtlas{};
    a.width = u32(); a.height = u32(); a.pixel_size = f32(); a.radius = f32(); a.ascender = f32(); a.descender = f32(); a.line_gap = f32();
    const std::uint32_t ng = u32(), nk = u32();
    // each count is checked against what is left, never as a sum that can wrap; the sides stay where the image decoders put them
    if (a.width > kMaxImageSide || a.height > kMaxImageSide) return false;
    std::size_t rest = b.size() - p;
    if (ng > rest / 36) return false;
    rest -= static_cast<std::size_t>(ng) * 36;
    if (nk > rest / 12) return false;
    rest -= static_cast<std::size_t>(nk) * 12;
    if (static_cast<std::size_t>(a.width) * a.height > rest) return false;
    for (std::uint32_t i = 0; i < ng; ++i) { AtlasGlyph g; g.codepoint = u32(); g.glyph = static_cast<std::uint16_t>(u32()); g.x = u32(); g.y = u32(); g.width = u32(); g.height = u32(); g.bearing_x = f32(); g.bearing_y = f32(); g.advance = f32(); a.glyphs.push_back(g); }
    for (std::uint32_t i = 0; i < nk; ++i) { const std::uint64_t hi = u32(); const std::uint64_t lo = u32(); const float v = f32(); a.kerning.emplace_back(hi << 32 | lo, v); }
    a.pixels.assign(b.begin() + static_cast<std::ptrdiff_t>(p), b.begin() + static_cast<std::ptrdiff_t>(p + static_cast<std::size_t>(a.width) * a.height));
    return true;
}

core::Sha256 font_derivation_key(const core::Sha256& font_hash, const AtlasTarget& t) {
    DerivationKey k;
    k.input("font", font_hash);
    k.input("encoder", "jage-font-sdf");
    k.input("version", static_cast<std::uint64_t>(kFontEncoderVersion));
    k.input("pixel_size", static_cast<std::uint64_t>(std::bit_cast<std::uint32_t>(t.pixel_size)));
    k.input("radius", static_cast<std::uint64_t>(std::bit_cast<std::uint32_t>(t.radius)));
    k.input("max_width", static_cast<std::uint64_t>(t.max_width));
    for (const auto& [a, b] : t.ranges) { k.input("range", static_cast<std::uint64_t>(a) << 32 | b); }
    return k.finish();
}

bool derive_atlas(DerivationCache& cache, const Font& font, const core::Sha256& font_hash, const AtlasTarget& target, FontAtlas& out, std::string& error) {
    std::vector<std::uint8_t> bytes;
    const bool ok = cache.derive(font_derivation_key(font_hash, target), [&](std::vector<std::uint8_t>& produced) {
        FontAtlas a;
        if (!build_atlas(font, target, a, error)) return false;
        produced = serialize_atlas(a);
        return true;
    }, bytes);
    if (!ok) { if (error.empty()) error = "font derivation failed"; return false; }
    if (!deserialize_atlas(bytes, out)) { error = "font derivation: corrupt cache entry"; return false; }
    return true;
}

namespace {

void import_font(const ImportInput& in, ImportOutput& out) {
    Font f;
    std::string error;
    if (!f.load(in.bytes, error)) { out.error = error; return; }
    if (const std::string file = platform::join(in.intermediate_dir, "font.bin"); !platform::write_file(file, in.bytes)) { out.error = "cannot write the intermediate: " + platform::write_failure(file); return; }
    out.kind = Kind::Font;
    out.files = {"font.bin"};
    core::json::Object meta;
    meta.emplace_back("family", core::json::Value(std::string(f.family())));
    meta.emplace_back("style", core::json::Value(std::string(f.style())));
    meta.emplace_back("glyphs", core::json::Value(static_cast<std::int64_t>(f.glyph_count())));
    meta.emplace_back("units_per_em", core::json::Value(static_cast<std::int64_t>(f.units_per_em())));
    meta.emplace_back("outlines", core::json::Value(f.cff() ? "cff" : "truetype"));
    core::json::Array cov;
    for (const auto& [a, b] : f.coverage()) cov.emplace_back(core::json::Array{core::json::Value(static_cast<std::int64_t>(a)), core::json::Value(static_cast<std::int64_t>(b))});
    meta.emplace_back("coverage", core::json::Value(std::move(cov)));
    out.metadata = core::json::Value(std::move(meta));
}

int cmd_font_atlas(std::span<const std::string_view> args) {
    if (args.empty()) { std::printf("usage: jage font-atlas <font.ttf|otf> [--size 48] [--radius 6] [--script latin|latin-ext|cyrillic|greek|cjk|all] [--out atlas.png]\n"); return 2; }
    std::vector<std::uint8_t> bytes;
    Font f;
    std::string error;
    if (!platform::read_file(args[0], bytes) || !f.load(bytes, error)) { std::printf("cannot load: %s\n", error.c_str()); return 1; }
    AtlasTarget t;
    t.ranges = script_ranges("latin");
    std::string outp;
    for (std::size_t i = 1; i < args.size(); ++i) {
        if (args[i] == "--size" && i + 1 < args.size()) t.pixel_size = static_cast<float>(std::atof(std::string(args[++i]).c_str()));
        else if (args[i] == "--radius" && i + 1 < args.size()) t.radius = static_cast<float>(std::atof(std::string(args[++i]).c_str()));
        else if (args[i] == "--script" && i + 1 < args.size()) t.ranges = script_ranges(args[++i]);
        else if (args[i] == "--out" && i + 1 < args.size()) outp = std::string(args[++i]);
    }
    DerivationCache cache(platform::join(platform::engine_cache_directory(), "derived"));
    FontAtlas a;
    if (!derive_atlas(cache, f, core::sha256(bytes), t, a, error)) { std::printf("%s\n", error.c_str()); return 1; }
    std::printf("%s %s: %u glyphs, %s outlines, atlas %ux%u, %zu glyph entries, %zu kerning pairs, %s\n", std::string(f.family()).c_str(), std::string(f.style()).c_str(), f.glyph_count(), f.cff() ? "cff" : "truetype", a.width, a.height, a.glyphs.size(), a.kerning.size(), cache.hits() > 0 ? "cache hit" : "cache miss");
    if (!outp.empty()) {
        Image img;
        img.width = a.width; img.height = a.height; img.format = PixelFormat::RGBA8; img.srgb = false;
        img.pixels.resize(static_cast<std::size_t>(a.width) * a.height * 4);
        for (std::size_t i = 0; i < a.pixels.size(); ++i) { img.pixels[i * 4] = img.pixels[i * 4 + 1] = img.pixels[i * 4 + 2] = a.pixels[i]; img.pixels[i * 4 + 3] = 255; }
        if (!platform::write_file(outp, encode_png(img))) { std::printf("cannot write %s: %s\n", outp.c_str(), platform::write_failure(outp).c_str()); return 1; }
    }
    return 0;
}

}  // namespace

void register_font_importer() {
    register_importer(Importer{"font", {".ttf", ".otf", ".ttc"}, 2, Kind::Font, &import_font});
}

}  // namespace jage::assets

JAGE_COMMAND("font-atlas", "assets", "build a signed-distance-field atlas for a font and script coverage", "<font> [--size 48] [--radius 6] [--script latin] [--out atlas.png]", &jage::assets::cmd_font_atlas, None,
             {.values = "size radius script", .paths = "out", .first = 1});
