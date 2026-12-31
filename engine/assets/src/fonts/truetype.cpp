// TrueType and OpenType parsing, own code; CFF outlines are in cff.cpp.
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <numeric>
#include <optional>
#include <unordered_set>
#include <utility>

#include "font_internal.hpp"
#include "jage/assets/font.hpp"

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
std::uint16_t u16(const std::uint8_t* p) { return static_cast<std::uint16_t>(p[0] << 8 | p[1]); }
std::int16_t s16(const std::uint8_t* p) { return static_cast<std::int16_t>(u16(p)); }
std::uint32_t u32(const std::uint8_t* p) { return static_cast<std::uint32_t>(p[0]) << 24 | static_cast<std::uint32_t>(p[1]) << 16 | static_cast<std::uint32_t>(p[2]) << 8 | p[3]; }

constexpr std::size_t kMaxCmapCodePoints = 0x110000;      // every Unicode scalar value once
constexpr std::size_t kMaxKerningPairs = std::size_t{1} << 20;
constexpr std::size_t kMaxKerningWork = std::size_t{1} << 24;  // pair records and glyph pairs visited by parse_kern and parse_gpos
constexpr std::size_t kMaxGlyphComponents = 1024;            // glyf_outline calls for one outline, composites included
constexpr std::size_t kMaxGlyphPoints = std::size_t{1} << 20;
constexpr std::size_t kMaxGlyphContours = std::size_t{1} << 16;
constexpr std::size_t kContourDecodeWork = 64;
constexpr int kMaxCompositeDepth = 8;            // composites nested in one another
constexpr std::uint16_t kUseMyMetrics = 0x0200;  // component flag: the composite takes this component's phantom points
}  // namespace

const Font::Table* Font::table(const char* tag) const noexcept JAGE_LIFETIMEBOUND {
    if (buffers_ == nullptr) return nullptr;
    const auto it = buffers_->tables.find(tag);
    return it == buffers_->tables.end() ? nullptr : &it->second;
}

const std::unordered_map<std::uint32_t, float>& Font::kerning_table() const noexcept JAGE_LIFETIMEBOUND {
    static const std::unordered_map<std::uint32_t, float> empty;
    return buffers_ != nullptr ? buffers_->kern : empty;
}

bool Font::load(std::span<const std::uint8_t> bytes, std::string& error) {
    static std::atomic<std::uint64_t> serials{0};
    serial_ = serials.fetch_add(1, std::memory_order_relaxed) + 1;
    auto buf = std::make_shared<detail::FontBuffers>();
    buf->data.assign(bytes.begin(), bytes.end());
    buffers_ = buf;
    family_.clear(); style_.clear();
    layout_.reset(); color_.reset(); var_.reset();
    variation_.clear(); normalized_.clear(); variation_key_ = 0;
    const auto& data = buf->data;
    if (data.size() < 12) { error = "font: too short"; return false; }
    std::size_t base = 0;
    if (std::memcmp(data.data(), "ttcf", 4) == 0) {  // the first face of a collection
        if (data.size() < 16) { error = "font: bad collection"; return false; }
        if (u32(data.data() + 8) == 0) { error = "font: collection without faces"; return false; }
        base = u32(data.data() + 12);
    }
    if (base > data.size() || data.size() - base < 12) { error = "font: bad collection offset"; return false; }
    const std::uint32_t tag = u32(data.data() + base);
    if (tag != 0x00010000 && tag != 0x74727565 && tag != 0x4F54544F) { error = "font: not a TrueType or OpenType file"; return false; }
    const std::uint16_t n = u16(data.data() + base + 4);
    if (base + 12 + static_cast<std::size_t>(n) * 16 > data.size()) { error = "font: truncated table directory"; return false; }
    const detail::Reader file(data.data(), data.size());
    for (std::uint16_t i = 0; i < n; ++i) {
        const std::uint8_t* e = data.data() + base + 12 + static_cast<std::size_t>(i) * 16;
        Table t{u32(e + 8), u32(e + 12)};
        if (!file.has(t.offset, t.length)) continue;
        buf->tables[std::string(reinterpret_cast<const char*>(e), 4)] = t;
    }
    const Table *head = table("head"), *hhea = table("hhea"), *maxp = table("maxp"), *hmtx = table("hmtx");
    if (head == nullptr || hhea == nullptr || maxp == nullptr || hmtx == nullptr) { error = "font: missing head, hhea, maxp or hmtx"; return false; }
    if (head->length < 54 || hhea->length < 36 || maxp->length < 6) { error = "font: truncated head, hhea or maxp"; return false; }
    upem_ = u16(data.data() + head->offset + 18);
    index_to_loc_ = s16(data.data() + head->offset + 50);
    ascender_ = s16(data.data() + hhea->offset + 4);
    descender_ = s16(data.data() + hhea->offset + 6);
    line_gap_ = s16(data.data() + hhea->offset + 8);
    hmetrics_ = u16(data.data() + hhea->offset + 34);
    glyph_count_ = u16(data.data() + maxp->offset + 4);
    // FreeType's choice: typo metrics under USE_TYPO_METRICS, typo then win only when hhea has none
    if (const Table* os2 = table("OS/2"); os2 != nullptr && os2->length >= 78) {
        const std::uint8_t* o = data.data() + os2->offset;
        const std::int16_t ta = s16(o + 68), td = s16(o + 70), tg = s16(o + 72);
        const bool use_typo = (u16(o + 62) & 0x80u) != 0, hhea_empty = ascender_ == 0 && descender_ == 0;
        if (use_typo || (hhea_empty && (ta != 0 || td != 0))) { ascender_ = ta; descender_ = td; line_gap_ = tg; }
        else if (hhea_empty) { ascender_ = u16(o + 74); descender_ = -static_cast<float>(u16(o + 76)); line_gap_ = 0; }
    }
    cff_ = table("CFF ") != nullptr && table("glyf") == nullptr;
    if (cff_ && !parse_cff(error)) return false;
    if (!cff_ && (table("loca") == nullptr || table("glyf") == nullptr)) { error = "font: no glyf or CFF outlines"; return false; }
    if (!parse_cmap(*buf, error)) return false;
    (void)parse_gpos(*buf);
    (void)parse_kern(*buf);
    auto span_of = [&](const char* tag, std::uint32_t& offset, std::uint32_t& length) { const Table* t = table(tag); offset = t != nullptr ? t->offset : 0; length = t != nullptr ? t->length : 0; };
    std::uint32_t gdef_at, gdef_len, gsub_at, gsub_len, gpos_at, gpos_len;
    span_of("GDEF", gdef_at, gdef_len); span_of("GSUB", gsub_at, gsub_len); span_of("GPOS", gpos_at, gpos_len);
    layout_ = detail::parse_layout(file, gdef_at, gdef_len, gsub_at, gsub_len, gpos_at, gpos_len);
    std::uint32_t color_at[5], color_len[5];
    const char* const color_tags[5] = {"COLR", "CPAL", "CBLC", "CBDT", "sbix"};
    for (int i = 0; i < 5; ++i) span_of(color_tags[i], color_at[i], color_len[i]);
    color_ = detail::parse_color(file, color_at, color_len, glyph_count_);
    std::uint32_t var_at[5], var_len[5];
    const char* const var_tags[5] = {"fvar", "avar", "HVAR", "gvar", "trak"};
    for (int i = 0; i < 5; ++i) span_of(var_tags[i], var_at[i], var_len[i]);
    var_ = detail::parse_variation(file, var_at, var_len, glyph_count_);
    // family and style from the name table (platform 3 Unicode or platform 1 Mac)
    if (const Table* name = table("name"); name != nullptr && name->length >= 6) {
        const std::uint8_t* t = data.data() + name->offset;
        const std::uint16_t count = u16(t + 2), storage = u16(t + 4);
        for (std::uint16_t i = 0; i < count; ++i) {
            if (6 + (static_cast<std::size_t>(i) + 1) * 12 > name->length) break;
            const std::uint8_t* r = t + 6 + static_cast<std::size_t>(i) * 12;
            const std::uint16_t platform = u16(r), encoding = u16(r + 2), id = u16(r + 6), len = u16(r + 8), off = u16(r + 10);
            if (id != 1 && id != 2) continue;
            if (static_cast<std::size_t>(storage) + off + len > name->length) continue;
            const std::uint8_t* s = data.data() + name->offset + storage + off;
            std::string value;
            if (platform == 3 || (platform == 0)) { for (std::uint16_t k = 0; k + 1 < len; k += 2) { const std::uint16_t c = u16(s + k); value += c < 128 ? static_cast<char>(c) : '?'; } }
            else if (platform == 1 && encoding == 0) value.assign(reinterpret_cast<const char*>(s), len);
            else continue;
            std::string& dst = id == 1 ? family_ : style_;
            if (dst.empty() || platform == 3) dst = value;
        }
    }
    detect_pixel_cell();
    return true;
}

// A pixel font: on-curve points, axis-aligned edges, every coordinate on one grid of at most 64 cells to the em.
void Font::detect_pixel_cell() {
    pixel_cell_ = 0;
    constexpr std::uint16_t kMaxGlyphs = 4096;
    constexpr int kMaxCellsPerEm = 64;
    if (cff_ || upem_ == 0 || glyph_count_ == 0 || glyph_count_ > kMaxGlyphs) return;
    std::uint32_t cell = 0;
    GlyphOutline o;
    for (std::uint16_t gid = 0; gid < glyph_count_; ++gid) {
        if (!outline(gid, o) || o.cubic) return;
        for (const std::vector<GlyphPoint>& c : o.contours) {
            for (std::size_t i = 0; i < c.size(); ++i) {
                const GlyphPoint& a = c[i];
                const GlyphPoint& b = c[(i + 1) % c.size()];
                if (!a.on_curve || (a.x != b.x && a.y != b.y)) return;
                for (const float v : {a.x, a.y}) {
                    if (v != std::floor(v) || std::fabs(v) > 32767.0f) return;
                    cell = std::gcd(cell, static_cast<std::uint32_t>(std::fabs(v)));
                }
                if (cell != 0 && upem_ / cell > static_cast<std::uint32_t>(kMaxCellsPerEm)) return;
            }
        }
    }
    pixel_cell_ = static_cast<float>(cell);
}

bool Font::parse_cmap(detail::FontBuffers& buf, std::string& error) {
    const Table* cmap = table("cmap");
    if (cmap == nullptr) { error = "font: no cmap"; return false; }
    if (cmap->length < 4) { error = "font: truncated cmap"; return false; }
    const std::uint8_t* t = buf.data.data() + cmap->offset;
    const std::uint16_t n = u16(t + 2);
    const std::uint8_t* best = nullptr;
    int best_score = -1;
    for (std::uint16_t i = 0; i < n; ++i) {
        if (4 + (static_cast<std::size_t>(i) + 1) * 8 > cmap->length) break;
        const std::uint8_t* r = t + 4 + static_cast<std::size_t>(i) * 8;
        const std::uint16_t platform = u16(r), encoding = u16(r + 2);
        const std::uint32_t off = u32(r + 4);
        if (!detail::Reader(t, cmap->length).has(off, 4)) continue;
        const std::uint8_t* sub = t + off;
        const std::uint16_t format = u16(sub);
        int score = -1;
        if (platform == 3 && encoding == 10 && format == 12) score = 4;
        else if (platform == 0 && format == 12) score = 3;
        else if (platform == 3 && encoding == 1 && format == 4) score = 2;
        else if (platform == 0 && (format == 4 || format == 6)) score = 1;
        else if (platform == 1 && format == 0) score = 0;
        if (score > best_score) { best_score = score; best = sub; }
    }
    if (best == nullptr) { error = "font: no usable cmap subtable"; return false; }
    // a subtable ends with the cmap table; glyphs at or past the glyph count are not mapped
    const std::size_t room = static_cast<std::size_t>(t + cmap->length - best);
    const std::uint16_t format = u16(best);
    if ((format == 0 && room < 262) || (format == 4 && room < 16) || (format == 6 && room < 10) || (format == 12 && room < 16)) { error = "font: truncated cmap"; return false; }
    auto map = [&](std::uint32_t c, std::uint32_t g) { if (g != 0 && g < glyph_count_) buf.cmap[c] = static_cast<std::uint16_t>(g); };
    if (format == 0) { for (std::uint32_t c = 0; c < 256; ++c) map(c, best[6 + c]); }
    else if (format == 4) {
        const std::uint16_t segx2 = u16(best + 6);
        if (16 + static_cast<std::size_t>(segx2) * 4 > room) { error = "font: truncated cmap"; return false; }
        const std::uint8_t *ends = best + 14, *starts = ends + segx2 + 2, *deltas = starts + segx2, *ranges = deltas + segx2;
        std::size_t visited = 0;
        for (std::uint16_t s = 0; s < segx2 / 2; ++s) {
            const std::uint16_t e = u16(ends + s * 2), st = u16(starts + s * 2), delta = u16(deltas + s * 2), ro = u16(ranges + s * 2);
            if (st > e) continue;
            visited += static_cast<std::size_t>(e - st) + 1;
            if (visited > 2 * 0x10000) { error = "font: cmap format 4 segments cover more than 131072 code points"; return false; }
            const std::size_t range_at = static_cast<std::size_t>(ranges - best) + static_cast<std::size_t>(s) * 2 + ro;
            for (std::uint32_t c = st; c <= e && c != 0xFFFF; ++c) {
                std::uint16_t g;
                if (ro == 0) g = static_cast<std::uint16_t>(c + delta);
                else { const std::size_t at = range_at + (c - st) * 2; if (at + 2 > room) continue; g = u16(best + at); if (g != 0) g = static_cast<std::uint16_t>(g + delta); }
                map(c, g);
            }
        }
    } else if (format == 6) {
        const std::uint16_t first = u16(best + 6), count = u16(best + 8);
        for (std::uint16_t i = 0; i < count && 10 + static_cast<std::size_t>(i) * 2 + 2 <= room; ++i) map(static_cast<std::uint32_t>(first) + i, u16(best + 10 + i * 2));
    } else if (format == 12) {
        const std::uint32_t groups = u32(best + 12);
        std::size_t visited = 0;
        for (std::uint32_t g = 0; g < groups && 16 + (static_cast<std::size_t>(g) + 1) * 12 <= room; ++g) {
            const std::uint8_t* r = best + 16 + static_cast<std::size_t>(g) * 12;
            const std::uint32_t sc = u32(r), ec = u32(r + 4), sg = u32(r + 8);
            if (ec < sc || ec >= kMaxCmapCodePoints) continue;
            visited += static_cast<std::size_t>(ec - sc) + 1;
            if (visited > kMaxCmapCodePoints) { error = "font: cmap format 12 groups cover more than 1114112 code points"; return false; }
            for (std::uint32_t c = sc; c <= ec; ++c) map(c, static_cast<std::uint64_t>(sg) + (c - sc) < glyph_count_ ? sg + (c - sc) : 0);
        }
    } else { error = "font: unsupported cmap format"; return false; }
    return true;
}

bool Font::is_variable() const noexcept { return var_ != nullptr && !var_->axes.empty(); }

std::span<const VariationAxis> Font::variation_axes() const noexcept JAGE_LIFETIMEBOUND {
    return var_ != nullptr ? std::span<const VariationAxis>(var_->axes) : std::span<const VariationAxis>();
}

const VariationAxis* Font::find_axis(std::uint32_t tag) const noexcept JAGE_LIFETIMEBOUND {
    if (var_ == nullptr) return nullptr;
    for (const VariationAxis& a : var_->axes) if (a.tag == tag) return &a;
    return nullptr;
}

std::shared_ptr<const Font> Font::instantiate(std::span<const VariationCoord> coords) const {
    auto out = std::make_shared<Font>(*this);
    out->variation_.clear();
    out->normalized_.clear();
    out->variation_key_ = 0;
    if (var_ != nullptr && !var_->axes.empty() && !coords.empty()) {
        detail::normalize_variation(*var_, coords, out->variation_, out->normalized_, out->variation_key_);
    }
    return out;
}

bool Font::has_tracking() const noexcept { return var_ != nullptr && var_->has_trak(); }

float Font::tracking(float point_size) const noexcept { return var_ != nullptr ? detail::trak_value(*var_, point_size) : 0.0f; }

std::uint16_t Font::glyph_index(std::uint32_t codepoint) const noexcept {
    if (buffers_ == nullptr) return 0;
    const auto it = buffers_->cmap.find(codepoint);
    return it == buffers_->cmap.end() ? 0 : it->second;
}

std::vector<std::pair<std::uint32_t, std::uint32_t>> Font::coverage() const {
    if (buffers_ == nullptr) return {};
    std::vector<std::uint32_t> cps;
    cps.reserve(buffers_->cmap.size());
    for (const auto& [c, g] : buffers_->cmap) cps.push_back(c);
    std::sort(cps.begin(), cps.end());
    std::vector<std::pair<std::uint32_t, std::uint32_t>> out;
    for (const std::uint32_t c : cps) { if (!out.empty() && out.back().second + 1 == c) out.back().second = c; else out.emplace_back(c, c); }
    return out;
}

namespace {
// The number of points a glyph's deltas are for; `metrics_component` becomes the component whose metrics a composite takes.
std::uint32_t glyf_point_count(const std::uint8_t* data, std::uint32_t loca_off, std::uint32_t loca_len, std::int16_t index_to_loc, std::uint32_t glyf_off, std::uint32_t glyf_len, std::uint16_t glyph, std::optional<std::uint16_t>& metrics_component) noexcept {
    metrics_component.reset();
    std::uint32_t start = 0, end = 0;
    if (index_to_loc == 0) {
        if (static_cast<std::size_t>(glyph) * 2 + 4 > loca_len) return 0;
        start = u16(data + loca_off + glyph * 2) * 2u;
        end = u16(data + loca_off + glyph * 2 + 2) * 2u;
    } else {
        if (static_cast<std::size_t>(glyph) * 4 + 8 > loca_len) return 0;
        start = u32(data + loca_off + glyph * 4);
        end = u32(data + loca_off + glyph * 4 + 4);
    }
    if (end <= start || end > glyf_len || end - start < 10) return 0;
    const std::uint8_t* g = data + glyf_off + start;
    const std::uint8_t* limit = data + glyf_off + end;
    const std::int16_t ncont = s16(g);
    if (ncont == 0) return 0;
    if (ncont > 0) {
        if (10u + static_cast<std::size_t>(ncont) * 2u > end - start) return 0;
        return static_cast<std::uint32_t>(u16(g + 10u + static_cast<std::size_t>(ncont - 1) * 2u)) + 1u;
    }
    const std::uint8_t* p = g + 10;
    std::uint16_t comps = 0;
    while (p + 4 <= limit && comps < kMaxGlyphComponents) {
        const std::uint16_t flags = u16(p);
        if ((flags & kUseMyMetrics) != 0) metrics_component = u16(p + 2);
        p += 4 + ((flags & 1u) != 0 ? 4u : 2u);
        if (flags & 8u) p += 2;
        else if (flags & 0x40u) p += 4;
        else if (flags & 0x80u) p += 8;
        ++comps;
        if (!(flags & 0x20u)) break;
    }
    return comps;
}

float hmtx_advance(const std::uint8_t* hmtx, std::uint32_t length, std::uint16_t metrics, std::uint16_t glyph) noexcept {
    const std::size_t at = static_cast<std::size_t>(std::min<std::uint16_t>(glyph, static_cast<std::uint16_t>(metrics - 1))) * 4;
    return at + 4 <= length ? static_cast<float>(u16(hmtx + at)) : 0.0f;
}
float hmtx_bearing(const std::uint8_t* hmtx, std::uint32_t length, std::uint16_t metrics, std::uint16_t glyph) noexcept {
    const std::size_t at = glyph < metrics ? static_cast<std::size_t>(glyph) * 4 + 2 : static_cast<std::size_t>(metrics) * 4 + static_cast<std::size_t>(glyph - metrics) * 2;
    return at + 2 <= length ? static_cast<float>(s16(hmtx + at)) : 0.0f;
}
}  // namespace

// Without HVAR a varied glyph's metrics are its phantom points', a component's with USE_MY_METRICS; false when no deltas move them.
bool Font::gvar_metrics(std::uint16_t glyph, std::span<const float> normalized, float& advance, float& bearing, std::size_t& room) const noexcept {
    const Table *hmtx = table("hmtx"), *loca = table("loca"), *glyf = table("glyf");
    if (cff_ || !var_->has_gvar() || hmtx == nullptr || hmetrics_ == 0 || loca == nullptr || glyf == nullptr) return false;
    const std::uint8_t* data = buffers_->data.data();
    std::uint16_t source = glyph;
    std::optional<std::uint16_t> component;
    std::uint32_t points = glyf_point_count(data, loca->offset, loca->length, index_to_loc_, glyf->offset, glyf->length, source, component);
    for (int depth = 0; depth < kMaxCompositeDepth && component && *component < glyph_count_; ++depth) {
        source = *component;
        points = glyf_point_count(data, loca->offset, loca->length, index_to_loc_, glyf->offset, glyf->length, source, component);
    }
    float advance_delta = 0.0f, bearing_delta = 0.0f;
    const bool moved = detail::gvar_phantom_deltas(detail::Reader(data, buffers_->data.size()), *var_, source, points, normalized, advance_delta, bearing_delta, room);
    if (!moved && source == glyph) return false;
    advance = std::max(0.0f, hmtx_advance(data + hmtx->offset, hmtx->length, hmetrics_, source) + advance_delta);
    bearing = hmtx_bearing(data + hmtx->offset, hmtx->length, hmetrics_, source) + bearing_delta;
    return true;
}

float Font::advance(std::uint16_t glyph) const noexcept {
    std::size_t room = static_cast<std::size_t>(-1);
    return advance_at(glyph, normalized_, room);
}

float Font::advance_at(std::uint16_t glyph, std::span<const float> normalized, std::size_t& room) const noexcept {
    if (buffers_ == nullptr) return 0.0f;
    const Table* hmtx = table("hmtx");
    if (hmtx == nullptr || hmetrics_ == 0) return 0.0f;
    float adv = hmtx_advance(buffers_->data.data() + hmtx->offset, hmtx->length, hmetrics_, glyph);
    if (!normalized.empty() && var_ != nullptr) {
        float adv_delta = 0.0f, bearing = 0.0f;
        if (detail::hvar_advance_delta(detail::Reader(buffers_->data.data(), buffers_->data.size()), *var_, glyph, normalized, adv_delta, room)) adv = std::max(0.0f, adv + adv_delta);
        else (void)gvar_metrics(glyph, normalized, adv, bearing, room);
    }
    return adv;
}

GlyphMetrics Font::metrics(std::uint16_t glyph) const noexcept {
    GlyphMetrics m;
    if (buffers_ == nullptr) return m;
    const Table* hmtx = table("hmtx");
    if (hmtx == nullptr || hmetrics_ == 0) return m;
    m.advance = hmtx_advance(buffers_->data.data() + hmtx->offset, hmtx->length, hmetrics_, glyph);
    m.lsb = hmtx_bearing(buffers_->data.data() + hmtx->offset, hmtx->length, hmetrics_, glyph);
    if (!normalized_.empty() && var_ != nullptr) {
        const detail::Reader file(buffers_->data.data(), buffers_->data.size());
        float adv_delta = 0.0f, lsb_delta = 0.0f;
        std::size_t room = static_cast<std::size_t>(-1);
        if (detail::hvar_advance_delta(file, *var_, glyph, normalized_, adv_delta, room)) {
            m.advance = std::max(0.0f, m.advance + adv_delta);
            if (detail::hvar_lsb_delta(file, *var_, glyph, normalized_, lsb_delta, room)) m.lsb += lsb_delta;
        } else {
            (void)gvar_metrics(glyph, normalized_, m.advance, m.lsb, room);
        }
    }
    GlyphOutline o;
    if (outline(glyph, o)) {
        bool first = true;
        for (const auto& c : o.contours) for (const GlyphPoint& p : c) { if (first) { m.xmin = m.xmax = p.x; m.ymin = m.ymax = p.y; first = false; } m.xmin = std::min(m.xmin, p.x); m.xmax = std::max(m.xmax, p.x); m.ymin = std::min(m.ymin, p.y); m.ymax = std::max(m.ymax, p.y); }
    }
    return m;
}

namespace detail {
bool font_outline_work(const Font& font, std::uint16_t glyph, GlyphOutline& out, std::size_t& work) {
    out.contours.clear();
    out.cubic = font.cff_;
    work = 0;
    if (font.buffers_ == nullptr || glyph >= font.glyph_count_) return false;
    std::size_t budget = kMaxGlyphComponents, points = 0, gvar_room = kMaxGvarWork;
    if (font.cff_) return font.cff_outline(glyph, out, &work);
    float origin = 0;
    if (font.glyf_outline(glyph, out, 0, budget, points, gvar_room, 1, 0, 0, 1, 0, 0, origin, &work)) {
        if (origin != 0.0f) for (std::vector<GlyphPoint>& contour : out.contours) for (GlyphPoint& point : contour) point.x -= origin;
        return true;
    }
    out.contours.clear();
    return false;
}
}  // namespace detail

bool Font::outline(std::uint16_t glyph, GlyphOutline& out) const {
    std::size_t work = 0;
    return detail::font_outline_work(*this, glyph, out, work);
}

bool Font::glyf_outline(std::uint16_t glyph, GlyphOutline& out, int depth, std::size_t& budget, std::size_t& points, std::size_t& gvar_room, float a, float b, float c, float d, float dx, float dy, float& origin, std::size_t* work) const {
    origin = 0.0f;
    if (depth > kMaxCompositeDepth || budget == 0 || buffers_ == nullptr) return false;
    --budget;
    if (work != nullptr) *work += 1;
    const Table *loca = table("loca"), *glyf = table("glyf");
    if (loca == nullptr || glyf == nullptr) return false;
    const auto& data = buffers_->data;
    std::uint32_t start, end;
    if (index_to_loc_ == 0) { if (static_cast<std::size_t>(glyph) * 2 + 4 > loca->length) return false; start = u16(data.data() + loca->offset + glyph * 2) * 2u; end = u16(data.data() + loca->offset + glyph * 2 + 2) * 2u; }
    else { if (static_cast<std::size_t>(glyph) * 4 + 8 > loca->length) return false; start = u32(data.data() + loca->offset + glyph * 4); end = u32(data.data() + loca->offset + glyph * 4 + 4); }
    if (end <= start) return true;  // empty glyph (space)
    if (end > glyf->length || end - start < 10) return false;
    const std::uint8_t* g = data.data() + glyf->offset + start;
    const std::uint8_t* limit = data.data() + glyf->offset + end;
    const std::int16_t ncont = s16(g);
    auto emit = [&](float x, float y, bool on, std::vector<GlyphPoint>& contour) { contour.push_back(GlyphPoint{a * x + c * y + dx, b * x + d * y + dy, on}); };
    if (ncont >= 0) {
        const std::uint8_t* p = g + 10;
        if (static_cast<std::size_t>(limit - p) < static_cast<std::size_t>(ncont) * 2 + 2) return false;
        std::vector<std::uint16_t> ends(static_cast<std::size_t>(ncont));
        for (int i = 0; i < ncont; ++i) {
            const std::uint16_t end_pt = u16(p);
            p += 2;
            if (i > 0 && end_pt < ends[static_cast<std::size_t>(i - 1)]) return false;
            ends[static_cast<std::size_t>(i)] = end_pt;
        }
        const std::uint32_t npts = ncont > 0 ? static_cast<std::uint32_t>(ends.back()) + 1u : 0u;
        const std::uint16_t ilen = u16(p);
        if (static_cast<std::size_t>(limit - p) < 2 + static_cast<std::size_t>(ilen)) return false;
        p += 2 + ilen;
        if (work != nullptr) *work += static_cast<std::size_t>(ncont) * 2;
        if (points + npts > kMaxGlyphPoints) return false;
        std::vector<std::uint8_t> flags(npts);
        for (std::uint32_t i = 0; i < npts;) { if (p >= limit) { if (work != nullptr) *work += i; return false; } const std::uint8_t f = *p++; flags[i++] = f; if (f & 8) { if (p >= limit) { if (work != nullptr) *work += i; return false; } std::uint8_t r = *p++; while (r-- > 0 && i < npts) flags[i++] = f; } }
        if (work != nullptr) *work += npts;
        std::vector<float> xs(npts), ys(npts);
        float v = 0;
        for (std::uint32_t i = 0; i < npts; ++i) { const std::uint8_t f = flags[i]; if (f & 2) { if (p >= limit) { if (work != nullptr) *work += i; return false; } const float dxv = *p++; v += (f & 16) ? dxv : -dxv; } else if (!(f & 16)) { if (p + 2 > limit) { if (work != nullptr) *work += i; return false; } v += s16(p); p += 2; } xs[i] = v; }
        if (work != nullptr) *work += npts;
        v = 0;
        for (std::uint32_t i = 0; i < npts; ++i) { const std::uint8_t f = flags[i]; if (f & 4) { if (p >= limit) { if (work != nullptr) *work += i; return false; } const float dyv = *p++; v += (f & 32) ? dyv : -dyv; } else if (!(f & 32)) { if (p + 2 > limit) { if (work != nullptr) *work += i; return false; } v += s16(p); p += 2; } ys[i] = v; }
        if (work != nullptr) *work += npts;
        if (!normalized_.empty() && var_ != nullptr && var_->has_gvar()) {
            const std::size_t before = gvar_room;
            const bool varied = detail::gvar_apply_simple(detail::Reader(data.data(), data.size()), *var_, glyph, normalized_, ends, xs, ys, origin, gvar_room);
            if (work != nullptr) *work += before - gvar_room;
            if (!varied) return false;
        }
        std::uint32_t s = 0;
        for (int ci = 0; ci < ncont; ++ci) {
            std::vector<GlyphPoint> contour;
            const std::uint32_t end_pt = ends[static_cast<std::size_t>(ci)];
            for (std::uint32_t i = s; i <= end_pt && i < npts; ++i) emit(xs[i], ys[i], (flags[i] & 1) != 0, contour);
            s = std::max(s, end_pt + 1u);
            if (!contour.empty()) {
                if (out.contours.size() >= kMaxGlyphContours) return false;
                points += contour.size();
                if (work != nullptr) *work += kContourDecodeWork;
                out.contours.push_back(std::move(contour));
            }
        }
        return true;
    }
    // composite
    struct Comp { std::uint16_t flags = 0, gi = 0; float ca = 1, cb = 0, cc = 0, cd = 1, cdx = 0, cdy = 0; };
    std::vector<Comp> comps;
    const std::uint8_t* p = g + 10;
    while (true) {
        if (p + 4 > limit) return false;
        Comp cp;
        cp.flags = u16(p); cp.gi = u16(p + 2);
        p += 4;
        float arg1, arg2;
        if (cp.flags & 1) { if (p + 4 > limit) return false; arg1 = s16(p); arg2 = s16(p + 2); p += 4; }
        else { if (p + 2 > limit) return false; arg1 = static_cast<std::int8_t>(p[0]); arg2 = static_cast<std::int8_t>(p[1]); p += 2; }
        auto f2 = [&](const std::uint8_t* q) { return static_cast<float>(s16(q)) / 16384.0f; };
        if (cp.flags & 8) { if (p + 2 > limit) return false; cp.ca = cp.cd = f2(p); p += 2; }
        else if (cp.flags & 0x40) { if (p + 4 > limit) return false; cp.ca = f2(p); cp.cd = f2(p + 2); p += 4; }
        else if (cp.flags & 0x80) { if (p + 8 > limit) return false; cp.ca = f2(p); cp.cb = f2(p + 2); cp.cc = f2(p + 4); cp.cd = f2(p + 6); p += 8; }
        if (cp.flags & 2) { cp.cdx = arg1; cp.cdy = arg2; }  // point matching (flags without 2) is treated as zero offset
        comps.push_back(cp);
        if (comps.size() > kMaxGlyphComponents) return false;
        if (!(cp.flags & 0x20)) break;
    }
    std::vector<float> comp_dx, comp_dy;
    if (!normalized_.empty() && var_ != nullptr && var_->has_gvar()) {
        const std::size_t before = gvar_room;
        const bool varied = detail::gvar_apply_composite(detail::Reader(data.data(), data.size()), *var_, glyph, normalized_, comps.size(), comp_dx, comp_dy, origin, gvar_room);
        if (work != nullptr) *work += before - gvar_room;
        if (!varied) return false;
    }
    for (std::size_t ci = 0; ci < comps.size(); ++ci) {
        const Comp& cp = comps[ci];
        const float cdx = cp.cdx + ((cp.flags & 2) != 0 && ci < comp_dx.size() ? comp_dx[ci] : 0.0f);
        const float cdy = cp.cdy + ((cp.flags & 2) != 0 && ci < comp_dy.size() ? comp_dy[ci] : 0.0f);
        // compose: new = parent * child
        const float na = a * cp.ca + c * cp.cb, nb = b * cp.ca + d * cp.cb, nc = a * cp.cc + c * cp.cd, nd = b * cp.cc + d * cp.cd;
        const float ndx = a * cdx + c * cdy + dx, ndy = b * cdx + d * cdy + dy;
        float component_origin = 0.0f;
        if (cp.gi >= glyph_count_ || !glyf_outline(cp.gi, out, depth + 1, budget, points, gvar_room, na, nb, nc, nd, ndx, ndy, component_origin, work)) return false;
        if ((cp.flags & kUseMyMetrics) != 0) origin = component_origin;
    }
    return true;
}

bool Font::parse_kern(detail::FontBuffers& buf) {
    const Table* kern = table("kern");
    if (kern == nullptr || kern->length < 4) return false;
    const std::uint8_t* t = buf.data.data() + kern->offset;
    if (u16(t) != 0) return false;
    const std::uint16_t ntables = u16(t + 2);
    std::size_t at = 4, work = 0;
    decltype(buf.kern) legacy;
    for (std::uint16_t i = 0; i < ntables && kern->length - at >= 6; ++i) {
        const std::uint8_t* p = t + at;
        // The last subtable can outgrow its 16-bit length.
        const std::size_t len = i + 1 == ntables ? kern->length - at : u16(p + 2);
        const std::uint16_t cov = u16(p + 4);
        if (len < 6 || len > kern->length - at) break;
        at += len;
        if (u16(p) != 0 || (cov != 0x0001 && cov != 0x0009) || len < 14) continue;
        const std::size_t npairs = std::min<std::size_t>(u16(p + 6), (len - 14) / 6);
        for (std::size_t k = 0; k < npairs; ++k) {
            if (++work > kMaxKerningWork || buf.kern.size() + legacy.size() >= kMaxKerningPairs) return false;
            const std::uint8_t* pair = p + 14 + k * 6;
            const std::uint16_t left = u16(pair), right = u16(pair + 2);
            if (left >= glyph_count_ || right >= glyph_count_) continue;
            const std::uint32_t key = static_cast<std::uint32_t>(left) << 16 | right;
            if (buf.kern.contains(key)) continue;
            float& advance = legacy[key];
            advance = (cov & 8) ? s16(pair + 4) : advance + s16(pair + 4);
        }
    }
    buf.kern.merge(legacy);
    return true;
}

namespace {
int value_record_size(std::uint16_t fmt) { int n = 0; for (int i = 0; i < 8; ++i) if (fmt & (1 << i)) ++n; return n * 2; }
float x_advance_of(const std::uint8_t* rec, std::uint16_t fmt) { int idx = 0; for (int i = 0; i < 8; ++i) { if (!(fmt & (1 << i))) continue; if (i == 2) return s16(rec + idx * 2); ++idx; } return 0; }
}  // namespace

// Pair adjustment (lookup type 2, formats 1 and 2) into buf.kern; offsets are checked against the table, and the pairs and the work are capped.
bool Font::parse_gpos(detail::FontBuffers& buf) {
    const Table* gpos = table("GPOS");
    if (gpos == nullptr || gpos->length < 10) return false;
    if (glyph_count_ == 0) return true;
    const std::uint8_t* t = buf.data.data() + gpos->offset;
    const std::size_t len = gpos->length;
    auto fits = [&](std::size_t at, std::size_t n) { return at <= len && n <= len - at; };
    auto r16 = [&](std::size_t at) { return u16(t + at); };
    std::size_t work = 0;
    auto spend = [&](std::size_t n) { work += n; return work <= kMaxKerningWork; };
    auto add = [&](std::uint16_t l, std::uint16_t r, float adv) {
        if (!spend(1) || buf.kern.size() >= kMaxKerningPairs) return false;
        if (l < glyph_count_ && r < glyph_count_) buf.kern.emplace(static_cast<std::uint32_t>(l) << 16 | r, adv);
        return true;
    };
    // the glyphs of a coverage table in coverage order; a coverage listing more glyphs than the font has is refused
    auto coverage = [&](std::size_t cov, std::vector<std::uint16_t>& glyphs) {
        glyphs.clear();
        if (!fits(cov, 4)) return true;
        const std::uint16_t cf = r16(cov), cc = r16(cov + 2);
        if (cf == 1) {
            const std::size_t n = std::min<std::size_t>(cc, (len - (cov + 4)) / 2);
            if (n > glyph_count_ || !spend(n)) return false;
            glyphs.reserve(n);
            for (std::size_t i = 0; i < n; ++i) glyphs.push_back(r16(cov + 4 + i * 2));
        } else if (cf == 2) {
            const std::size_t n = std::min<std::size_t>(cc, (len - (cov + 4)) / 6);
            for (std::size_t i = 0; i < n; ++i) {
                if (!spend(1)) return false;
                const std::uint16_t first = r16(cov + 4 + i * 6), last = r16(cov + 6 + i * 6);
                if (last < first) continue;
                const std::size_t span = static_cast<std::size_t>(last - first) + 1;
                if (glyphs.size() + span > glyph_count_ || !spend(span)) return false;
                for (std::uint32_t g = first; g <= last; ++g) glyphs.push_back(static_cast<std::uint16_t>(g));
            }
        }
        return true;
    };

    const std::size_t ll = r16(8);
    if (!fits(ll, 2)) return false;
    const std::size_t max_lookups = std::min<std::size_t>(r16(ll), (len - (ll + 2)) / 2);

    // class scratch reused across subtables; generation stamps replace zeroing
    std::vector<std::uint16_t> left, cls1;
    std::vector<std::uint32_t> cls1_gen, cls2_gen, c2_want_gen;
    std::uint32_t gen1 = 0, gen2 = 0, want_gen = 0;
    std::vector<std::pair<std::uint16_t, std::uint16_t>> left_pairs, right_pairs;
    struct ActiveCell { std::size_t lb, le; std::uint16_t c2; float adv; };
    std::vector<ActiveCell> active_cells;
    std::unordered_set<std::size_t> seen_subtables;

    auto ensure_cls1 = [&]() -> bool {
        if (cls1.size() >= glyph_count_) return true;
        if (!spend(static_cast<std::size_t>(glyph_count_) * 2)) return false;
        cls1.assign(glyph_count_, 0);
        cls1_gen.assign(glyph_count_, 0);
        return true;
    };
    auto ensure_cls2 = [&]() -> bool {
        if (cls2_gen.size() >= glyph_count_) return true;
        if (!spend(glyph_count_)) return false;
        cls2_gen.assign(glyph_count_, 0);
        return true;
    };
    auto bump_gen = [&](std::uint32_t& gen, std::vector<std::uint32_t>& stamps) -> bool {
        if (++gen != 0) return true;
        if (!spend(stamps.size())) return false;
        stamps.assign(stamps.size(), 0);
        gen = 1;
        return true;
    };

    for (std::size_t li = 0; li < max_lookups; ++li) {
        if (!spend(1)) return false;
        const std::size_t lookup = ll + r16(ll + 2 + li * 2);
        if (!fits(lookup, 6)) continue;
        const std::uint16_t type = r16(lookup);
        const std::size_t max_subs = std::min<std::size_t>(r16(lookup + 4), (len - (lookup + 6)) / 2);
        for (std::size_t si = 0; si < max_subs; ++si) {
            if (!spend(1)) return false;
            std::size_t sub = lookup + r16(lookup + 6 + si * 2);
            std::uint16_t stype = type;
            if (stype == 9) { if (!fits(sub, 8)) continue; stype = r16(sub + 2); sub += u32(t + sub + 4); }  // extension
            if (stype != 2 || !fits(sub, 10)) continue;
            const std::uint16_t format = r16(sub), vf1 = r16(sub + 4), vf2 = r16(sub + 6);
            const std::size_t rec1 = static_cast<std::size_t>(value_record_size(vf1)), rec2 = static_cast<std::size_t>(value_record_size(vf2));
            if (!(vf1 & 4)) continue;  // only x-advance kerning
            if (format == 1) {
                if (!seen_subtables.insert(sub).second) continue;
                if (!coverage(sub + r16(sub + 2), left)) { if (work > kMaxKerningWork) return false; continue; }
                const std::size_t max_sets = std::min<std::size_t>({static_cast<std::size_t>(r16(sub + 8)), left.size(), (len - (sub + 10)) / 2});
                for (std::size_t s = 0; s < max_sets; ++s) {
                    if (!spend(1)) return false;
                    const std::size_t set = sub + r16(sub + 10 + s * 2);
                    if (!fits(set, 2)) continue;
                    const std::uint16_t npairs = r16(set);
                    for (std::size_t k = 0, pr = set + 2; k < npairs && fits(pr, 2 + rec1 + rec2); ++k, pr += 2 + rec1 + rec2) {
                        const float adv = x_advance_of(t + pr + 2, vf1);
                        if (adv != 0 ? !add(left[s], r16(pr), adv) : !spend(1)) return false;
                    }
                }
            } else if (format == 2 && fits(sub, 16)) {
                const std::uint16_t c1n = r16(sub + 12), c2n = r16(sub + 14);
                if (c1n == 0 || c2n == 0) continue;
                if (!coverage(sub + r16(sub + 2), left)) { if (work > kMaxKerningWork) return false; continue; }
                if (left.empty()) continue;
                // charge the declared class-table headers before skipping duplicate subtable offsets
                if (!spend(std::size_t{c1n} + c2n)) return false;
                if (!seen_subtables.insert(sub).second) continue;

                // classify only the covered left glyphs
                const std::size_t cd1 = sub + r16(sub + 8);
                left_pairs.clear();
                if (!spend(left.size())) return false;
                const std::uint16_t cd1_fmt = fits(cd1, 4) ? r16(cd1) : 0;
                if (cd1_fmt == 1 && fits(cd1, 6)) {
                    const std::uint16_t first = r16(cd1 + 2);
                    const std::size_t count = std::min<std::size_t>(r16(cd1 + 4), (len - (cd1 + 6)) / 2);
                    for (const std::uint16_t lg : left) {
                        if (lg >= glyph_count_) continue;
                        const std::uint16_t c = (lg >= first && static_cast<std::size_t>(lg - first) < count) ? r16(cd1 + 6 + static_cast<std::size_t>(lg - first) * 2) : 0;
                        if (c < c1n) left_pairs.emplace_back(c, lg);
                    }
                } else if (cd1_fmt == 2) {
                    const std::size_t count = std::min<std::size_t>(r16(cd1 + 2), (len - (cd1 + 4)) / 6);
                    if (count == 0) {
                        for (const std::uint16_t lg : left) if (lg < glyph_count_) left_pairs.emplace_back(std::uint16_t{0}, lg);
                    } else if (count <= static_cast<std::size_t>(glyph_count_) / left.size()) {
                        for (const std::uint16_t lg : left) {
                            if (lg >= glyph_count_) continue;
                            std::uint16_t c = 0;
                            for (std::size_t i = 0; i < count; ++i) {
                                if (!spend(1)) return false;
                                const std::uint16_t first = r16(cd1 + 4 + i * 6), last = r16(cd1 + 6 + i * 6);
                                if (lg >= first && lg <= last) { c = r16(cd1 + 8 + i * 6); break; }
                            }
                            if (c < c1n) left_pairs.emplace_back(c, lg);
                        }
                    } else {
                        if (!ensure_cls1() || !bump_gen(gen1, cls1_gen)) return false;
                        for (std::size_t i = count; i-- > 0;) {
                            if (!spend(1)) return false;
                            const std::uint16_t first = r16(cd1 + 4 + i * 6);
                            const std::uint16_t last = std::min<std::uint16_t>(r16(cd1 + 6 + i * 6), static_cast<std::uint16_t>(glyph_count_ - 1));
                            if (last < first) continue;
                            if (!spend(static_cast<std::size_t>(last - first) + 1)) return false;
                            const std::uint16_t val = r16(cd1 + 8 + i * 6);
                            for (std::uint32_t g = first; g <= last; ++g) { cls1[g] = val; cls1_gen[g] = gen1; }
                        }
                        for (const std::uint16_t lg : left) {
                            if (lg >= glyph_count_) continue;
                            const std::uint16_t c = cls1_gen[lg] == gen1 ? cls1[lg] : 0;
                            if (c < c1n) left_pairs.emplace_back(c, lg);
                        }
                    }
                } else {
                    for (const std::uint16_t lg : left) if (lg < glyph_count_) left_pairs.emplace_back(std::uint16_t{0}, lg);
                }
                if (left_pairs.empty()) continue;
                std::stable_sort(left_pairs.begin(), left_pairs.end(), [](const auto& a, const auto& b) { return a.first < b.first; });

                // Scan class-pair records for active left classes before touching classDef2.
                active_cells.clear();
                bool need_c2_zero = false;
                std::uint16_t max_active_c2 = 0;
                const std::size_t stride = rec1 + rec2;
                for (std::size_t lb = 0; lb < left_pairs.size();) {
                    const std::uint16_t c1 = left_pairs[lb].first;
                    std::size_t le = lb + 1;
                    while (le < left_pairs.size() && left_pairs[le].first == c1) ++le;
                    const std::size_t row_off = static_cast<std::size_t>(c1) * c2n * stride;
                    if (!fits(sub + 16, row_off) || !fits(sub + 16 + row_off, rec1)) break;
                    const std::size_t row = sub + 16 + row_off;
                    for (std::size_t c2 = 0; c2 < c2n; ++c2) {
                        const std::size_t rec = row + c2 * stride;
                        if (!fits(rec, rec1)) break;
                        if (!spend(1)) return false;
                        const float adv = x_advance_of(t + rec, vf1);
                        if (adv == 0) continue;
                        const auto c2_u16 = static_cast<std::uint16_t>(c2);
                        active_cells.push_back(ActiveCell{lb, le, c2_u16, adv});
                        if (c2 == 0) need_c2_zero = true;
                        if (c2_u16 > max_active_c2) max_active_c2 = c2_u16;
                    }
                    lb = le;
                }
                if (active_cells.empty()) continue;

                // Collect right glyphs only for right classes that carry a non-zero advance.
                if (c2_want_gen.size() <= max_active_c2) c2_want_gen.resize(static_cast<std::size_t>(max_active_c2) + 1, 0);
                if (!bump_gen(want_gen, c2_want_gen)) return false;
                for (const ActiveCell& cell : active_cells) c2_want_gen[cell.c2] = want_gen;

                right_pairs.clear();
                const std::size_t cd2 = sub + r16(sub + 10);
                const std::uint16_t cd2_fmt = fits(cd2, 4) ? r16(cd2) : 0;
                if (cd2_fmt == 1 && fits(cd2, 6)) {
                    const std::uint16_t first = r16(cd2 + 2);
                    const std::size_t count = std::min<std::size_t>(r16(cd2 + 4), (len - (cd2 + 6)) / 2);
                    if (need_c2_zero && (!ensure_cls2() || !bump_gen(gen2, cls2_gen))) return false;
                    if (!spend(count)) return false;
                    for (std::size_t i = 0; i < count && static_cast<std::size_t>(first) + i < glyph_count_; ++i) {
                        const auto g = static_cast<std::uint16_t>(first + i);
                        const std::uint16_t c = r16(cd2 + 6 + i * 2);
                        if (need_c2_zero) cls2_gen[g] = gen2;
                        if (c <= max_active_c2 && c2_want_gen[c] == want_gen) right_pairs.emplace_back(c, g);
                    }
                    if (need_c2_zero) {
                        if (!spend(glyph_count_)) return false;
                        for (std::uint32_t g = 0; g < glyph_count_; ++g)
                            if (cls2_gen[g] != gen2) right_pairs.emplace_back(std::uint16_t{0}, static_cast<std::uint16_t>(g));
                    }
                } else if (cd2_fmt == 2) {
                    const std::size_t count = std::min<std::size_t>(r16(cd2 + 2), (len - (cd2 + 4)) / 6);
                    if (count > 0 || need_c2_zero) {
                        if (!ensure_cls2() || !bump_gen(gen2, cls2_gen)) return false;
                        for (std::size_t i = 0; i < count; ++i) {
                            if (!spend(1)) return false;
                            const std::uint16_t first = r16(cd2 + 4 + i * 6);
                            const std::uint16_t last = std::min<std::uint16_t>(r16(cd2 + 6 + i * 6), static_cast<std::uint16_t>(glyph_count_ - 1));
                            if (last < first) continue;
                            if (!spend(static_cast<std::size_t>(last - first) + 1)) return false;
                            const std::uint16_t val = r16(cd2 + 8 + i * 6);
                            const bool want = val <= max_active_c2 && c2_want_gen[val] == want_gen;
                            for (std::uint32_t g = first; g <= last; ++g) {
                                if (cls2_gen[g] == gen2) continue;  // first range wins
                                cls2_gen[g] = gen2;
                                if (want) right_pairs.emplace_back(val, static_cast<std::uint16_t>(g));
                            }
                        }
                        if (need_c2_zero) {
                            if (!spend(glyph_count_)) return false;
                            for (std::uint32_t g = 0; g < glyph_count_; ++g)
                                if (cls2_gen[g] != gen2) right_pairs.emplace_back(std::uint16_t{0}, static_cast<std::uint16_t>(g));
                        }
                    }
                } else if (need_c2_zero) {
                    if (!spend(glyph_count_)) return false;
                    right_pairs.reserve(glyph_count_);
                    for (std::uint32_t g = 0; g < glyph_count_; ++g) right_pairs.emplace_back(std::uint16_t{0}, static_cast<std::uint16_t>(g));
                }
                if (right_pairs.empty()) continue;
                std::sort(right_pairs.begin(), right_pairs.end());

                for (const ActiveCell& cell : active_cells) {
                    const auto lo = std::lower_bound(right_pairs.begin(), right_pairs.end(), std::pair<std::uint16_t, std::uint16_t>{cell.c2, std::uint16_t{0}});
                    if (lo == right_pairs.end() || lo->first != cell.c2) continue;  // a right class without glyphs pairs nothing
                    for (std::size_t li2 = cell.lb; li2 < cell.le; ++li2) {
                        for (auto it = lo; it != right_pairs.end() && it->first == cell.c2; ++it) {
                            if (!add(left_pairs[li2].second, it->second, cell.adv)) return false;
                        }
                    }
                }
            }
        }
    }
    return true;
}

float Font::kerning(std::uint16_t left, std::uint16_t right) const noexcept { if (buffers_ == nullptr) return 0.0f; const auto it = buffers_->kern.find(static_cast<std::uint32_t>(left) << 16 | right); return it == buffers_->kern.end() ? 0.0f : it->second; }

}  // namespace jage::assets
