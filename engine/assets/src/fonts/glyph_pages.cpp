#include "jage/assets/glyph_pages.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/platform/file.hpp"

namespace jage::assets {
namespace {

constexpr char kMagic[8] = {'J', 'A', 'G', 'E', 'G', 'P', 'S', '1'};
constexpr std::size_t kHeaderBytes = 8 + 4 + 32 + 4 + 4 + 4 + 4 + 4 + 4 + 4 + 4;
constexpr std::size_t kRecordBytes = 6 * 2 + 3 * 4;
constexpr std::size_t kPageHeaderBytes = 4 + 3 * 4;

struct Writer {
    std::vector<std::uint8_t> out;
    void u8(std::uint8_t v) { out.push_back(v); }
    void u16(std::uint32_t v) { u8(static_cast<std::uint8_t>(v)); u8(static_cast<std::uint8_t>(v >> 8)); }
    void u32(std::uint32_t v) { u16(v & 0xFFFFu); u16(v >> 16); }
    void f32(float v) { u32(std::bit_cast<std::uint32_t>(v)); }
    void bytes(std::span<const std::uint8_t> b) { out.insert(out.end(), b.begin(), b.end()); }
};
struct Reader {
    std::span<const std::uint8_t> in;
    std::size_t at = 0;
    [[nodiscard]] std::size_t left() const noexcept { return in.size() - at; }
    std::uint8_t u8() { return in[at++]; }
    std::uint16_t u16() { const std::uint16_t v = static_cast<std::uint16_t>(in[at] | in[at + 1] << 8); at += 2; return v; }
    std::uint32_t u32() { const std::uint32_t lo = u16(); return lo | static_cast<std::uint32_t>(u16()) << 16; }
    float f32() { return std::bit_cast<float>(u32()); }
};

// Whether the last page of the kind is at its kind's cap and has no room for a glyph of this size.
bool at_cap(const GlyphPageSet& set, GlyphPageKind kind, std::uint32_t width, std::uint32_t height) {
    const std::uint32_t size = set.page_size;
    std::size_t of_kind = 0;
    const GlyphPageData* last = nullptr;
    for (const GlyphPageData& p : set.pages) if (p.kind == kind) { ++of_kind; last = &p; }
    if (last == nullptr || of_kind < (kind == GlyphPageKind::Color ? kGlyphSetMaxColorPages : kGlyphSetMaxSdfPages)) return false;
    std::uint32_t cursor = last->cursor_x, shelf_y = last->shelf_y;
    if (cursor + width + 1 > size) { shelf_y += last->shelf_height + 1; cursor = 0; }
    return shelf_y + height + 1 > size;
}

// Shelf packing on the last page of the kind with a 1 px gap; a full page starts a new one, `capped` when the kind has no page left.
bool place(GlyphPageSet& set, GlyphPageKind kind, std::uint32_t width, std::uint32_t height, std::uint16_t& page, std::uint32_t& x, std::uint32_t& y, bool& capped) {
    const std::uint32_t size = set.page_size;
    if (width + 1 > size || height + 1 > size) return false;
    for (std::size_t i = set.pages.size(); i-- > 0;) {
        GlyphPageData& p = set.pages[i];
        if (p.kind != kind) continue;
        std::uint32_t cursor = p.cursor_x, shelf_y = p.shelf_y, shelf_h = p.shelf_height;
        if (cursor + width + 1 > size) { shelf_y += shelf_h + 1; cursor = 0; shelf_h = 0; }
        if (shelf_y + height + 1 <= size) {
            p.cursor_x = cursor + width + 1;
            p.shelf_y = shelf_y;
            p.shelf_height = std::max(shelf_h, height);
            page = static_cast<std::uint16_t>(i); x = cursor; y = shelf_y;
            p.pixels.resize(static_cast<std::size_t>(p.used_rows()) * size * p.bytes_per_pixel(), 0);
            return true;
        }
        break;
    }
    const std::size_t of_kind = static_cast<std::size_t>(std::count_if(set.pages.begin(), set.pages.end(), [&](const GlyphPageData& p) { return p.kind == kind; }));
    if (of_kind >= (kind == GlyphPageKind::Color ? kGlyphSetMaxColorPages : kGlyphSetMaxSdfPages)) { capped = true; return false; }
    GlyphPageData fresh;
    fresh.kind = kind;
    fresh.cursor_x = width + 1;
    fresh.shelf_height = height;
    fresh.pixels.assign(static_cast<std::size_t>(height) * size * fresh.bytes_per_pixel(), 0);
    set.pages.push_back(std::move(fresh));
    page = static_cast<std::uint16_t>(set.pages.size() - 1); x = 0; y = 0;
    return true;
}

bool parse_hex(std::string_view hex, core::Sha256& out) {
    if (hex.size() != 64) return false;
    auto nibble = [](char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1; };
    for (std::size_t i = 0; i < 32; ++i) {
        const int hi = nibble(hex[2 * i]), lo = nibble(hex[2 * i + 1]);
        if (hi < 0 || lo < 0) return false;
        out.bytes[i] = static_cast<std::uint8_t>(hi * 16 + lo);
    }
    return true;
}

// a file below assets/ or fonts/ as fold_relative folds it (`folded`); no backslash or colon, as every host reads the table
bool safe_file(std::string_view p, std::string& folded) {
    std::string error;
    if (!platform::fold_relative(p, folded, error)) return false;
    return (folded.starts_with("assets/") || folded.starts_with("fonts/")) && folded.find('\\') == std::string::npos && folded.find(':') == std::string::npos;
}

bool finite_positive(float v) noexcept { return std::isfinite(v) && v > 0; }

}  // namespace

const GlyphPageRecord* GlyphPageSet::find(std::uint16_t glyph) const noexcept JAGE_LIFETIMEBOUND {
    const auto it = std::lower_bound(records.begin(), records.end(), glyph, [](const GlyphPageRecord& r, std::uint16_t g) { return r.glyph < g; });
    return it != records.end() && it->glyph == glyph ? &*it : nullptr;
}

bool build_glyph_pages(const Font& font, const core::Sha256& font_hash, std::uint32_t face, std::span<const std::uint16_t> glyphs, const GlyphPageParams& params, GlyphPageSet& out, std::string& error) {
    out = GlyphPageSet{};
    if (font.pixel_cell() > 0) { error = "a pixel face has no glyph page set"; return false; }
    if (!finite_positive(params.sdf_size) || !finite_positive(params.radius) || !finite_positive(params.color_size) || params.page_size < 2 || params.page_size > kGlyphPageMaxSize) {
        error = "glyph page parameters out of range";
        return false;
    }
    out.font_hash = font_hash;
    out.face = face;
    out.font_glyphs = font.glyph_count();
    out.sdf_size = params.sdf_size;
    out.radius = params.radius;
    out.color_size = params.color_size;
    out.page_size = params.page_size;
    out.records.reserve(glyphs.size());
    const float upem = static_cast<float>(font.units_per_em());
    for (std::size_t i = 0; i < glyphs.size(); ++i) {
        const std::uint16_t gid = glyphs[i];
        if (gid == 0 || gid >= font.glyph_count() || (i > 0 && glyphs[i - 1] >= gid)) { error = "the glyph list is not ascending glyph ids of the font"; return false; }
        GlyphPageRecord rec;
        rec.glyph = gid;
        bool done = false, capped = false;
        if (font.has_color() && font.has_color_glyph(gid)) {
            ColorGlyph cg;
            std::uint16_t page = 0;
            std::uint32_t x = 0, y = 0;
            if (font.color_glyph(gid, params.color_size, cg) && cg.width > 0 && cg.height > 0 && place(out, GlyphPageKind::Color, cg.width, cg.height, page, x, y, capped)) {
                GlyphPageData& pg = out.pages[page];
                for (std::uint32_t row = 0; row < cg.height; ++row)
                    std::memcpy(pg.pixels.data() + (static_cast<std::size_t>(y + row) * params.page_size + x) * 4, cg.rgba.data() + static_cast<std::size_t>(row) * cg.width * 4, static_cast<std::size_t>(cg.width) * 4);
                rec.page = page;
                rec.x = static_cast<std::uint16_t>(x); rec.y = static_cast<std::uint16_t>(y);
                rec.width = static_cast<std::uint16_t>(cg.width); rec.height = static_cast<std::uint16_t>(cg.height);
                rec.bearing_x = cg.bearing_x; rec.bearing_y = cg.bearing_y;
                rec.advance = font.advance(gid) * (params.color_size / upem);
                done = true;
            }
        }
        if (capped) break;
        if (!done) {
            GlyphBitmap bmp;
            if (!render_sdf(font, gid, params.sdf_size, params.radius, bmp)) bmp = GlyphBitmap{};
            rec.advance = font.advance(gid) * (params.sdf_size / upem);
            std::uint16_t page = 0;
            std::uint32_t x = 0, y = 0;
            if (bmp.width > 0 && bmp.height > 0 && place(out, GlyphPageKind::Sdf, bmp.width, bmp.height, page, x, y, capped)) {
                GlyphPageData& pg = out.pages[page];
                for (std::uint32_t row = 0; row < bmp.height; ++row)
                    std::memcpy(pg.pixels.data() + static_cast<std::size_t>(y + row) * params.page_size + x, bmp.pixels.data() + static_cast<std::size_t>(row) * bmp.width, bmp.width);
                rec.page = page;
                rec.x = static_cast<std::uint16_t>(x); rec.y = static_cast<std::uint16_t>(y);
                rec.width = static_cast<std::uint16_t>(bmp.width); rec.height = static_cast<std::uint16_t>(bmp.height);
                rec.bearing_x = bmp.bearing_x; rec.bearing_y = bmp.bearing_y;
            }
        }
        if (capped) break;
        out.records.push_back(rec);
    }
    return true;
}

bool glyph_set_cut(const Font& font, const GlyphPageSet& set, std::span<const std::uint16_t> glyphs, const GlyphPageParams& params, GlyphPageKind& full) {
    const std::size_t n = set.records.size();
    if (n >= glyphs.size() || set.page_size != params.page_size) return false;
    for (std::size_t i = 0; i < n; ++i) if (set.records[i].glyph != glyphs[i]) return false;
    const std::uint16_t next = glyphs[n];
    const std::uint32_t size = set.page_size;
    // the writer's order: a colour glyph that fits a page goes to the colour pages, any other to the SDF pages
    if (font.has_color() && font.has_color_glyph(next)) {
        ColorGlyph cg;
        if (font.color_glyph(next, params.color_size, cg) && cg.width > 0 && cg.height > 0 && cg.width + 1 <= size && cg.height + 1 <= size) {
            full = GlyphPageKind::Color;
            return at_cap(set, GlyphPageKind::Color, cg.width, cg.height);
        }
    }
    GlyphBitmap bmp;
    if (!render_sdf(font, next, params.sdf_size, params.radius, bmp) || bmp.width == 0 || bmp.height == 0 || bmp.width + 1 > size || bmp.height + 1 > size) return false;
    full = GlyphPageKind::Sdf;
    return at_cap(set, GlyphPageKind::Sdf, bmp.width, bmp.height);
}

std::string glyph_cap_warning(std::string_view font, std::size_t taken, std::size_t listed, GlyphPageKind full) {
    const bool colour = full == GlyphPageKind::Color;
    return "glyph pages: the set of " + std::string(font) + " takes the first " + std::to_string(taken) + " of the " + std::to_string(listed) + " glyphs of its list, in ascending glyph id, as many as " +
           std::to_string(colour ? kGlyphSetMaxColorPages : kGlyphSetMaxSdfPages) + (colour ? " colour" : " SDF") + " pages hold; the " + std::to_string(listed - taken) +
           " left out are rasterised when a text first draws them; a project that draws them often gives those texts a second font or a subset font";
}

std::vector<std::uint8_t> write_glyph_pages(const GlyphPageSet& set) {
    Writer w;
    std::size_t total = kHeaderBytes + set.records.size() * kRecordBytes;
    for (const GlyphPageData& p : set.pages) total += kPageHeaderBytes + p.pixels.size();
    w.out.reserve(total);
    for (const char c : kMagic) w.u8(static_cast<std::uint8_t>(c));
    w.u32(kGlyphPageFormat);
    w.bytes(set.font_hash.bytes);
    w.u32(set.face);
    w.u32(set.font_glyphs);
    w.f32(set.sdf_size);
    w.f32(set.radius);
    w.f32(set.color_size);
    w.u32(set.page_size);
    w.u32(static_cast<std::uint32_t>(set.records.size()));
    w.u32(static_cast<std::uint32_t>(set.pages.size()));
    for (const GlyphPageRecord& r : set.records) {
        w.u16(r.glyph); w.u16(r.page); w.u16(r.x); w.u16(r.y); w.u16(r.width); w.u16(r.height);
        w.f32(r.bearing_x); w.f32(r.bearing_y); w.f32(r.advance);
    }
    for (const GlyphPageData& p : set.pages) {
        w.u8(static_cast<std::uint8_t>(p.kind)); w.u8(0); w.u8(0); w.u8(0);
        w.u32(p.cursor_x); w.u32(p.shelf_y); w.u32(p.shelf_height);
        w.bytes(p.pixels);
    }
    return std::move(w.out);
}

bool read_glyph_pages(std::span<const std::uint8_t> bytes, GlyphPageSet& out, std::string& error) {
    out = GlyphPageSet{};
    Reader r{bytes};
    if (bytes.size() < kHeaderBytes || std::memcmp(bytes.data(), kMagic, 8) != 0) { error = "is not a glyph page set"; return false; }
    r.at = 8;
    if (const std::uint32_t format = r.u32(); format != kGlyphPageFormat) { error = "is format " + std::to_string(format) + ", this engine reads format " + std::to_string(kGlyphPageFormat); return false; }
    std::memcpy(out.font_hash.bytes.data(), bytes.data() + r.at, 32);
    r.at += 32;
    out.face = r.u32();
    out.font_glyphs = r.u32();
    out.sdf_size = r.f32();
    out.radius = r.f32();
    out.color_size = r.f32();
    out.page_size = r.u32();
    const std::uint32_t records = r.u32(), pages = r.u32();
    if (out.font_glyphs == 0 || out.font_glyphs > kGlyphFontMaxGlyphs) { error = "names a font of " + std::to_string(out.font_glyphs) + " glyphs"; return false; }
    if (!finite_positive(out.sdf_size) || !finite_positive(out.radius) || !finite_positive(out.color_size)) { error = "has a size that is not a positive number"; return false; }
    if (out.page_size < 2 || out.page_size > kGlyphPageMaxSize) { error = "has pages of " + std::to_string(out.page_size) + " pixels"; return false; }
    if (pages > kGlyphSetMaxSdfPages + kGlyphSetMaxColorPages) { error = "has " + std::to_string(pages) + " pages, a set holds at most " + std::to_string(kGlyphSetMaxSdfPages + kGlyphSetMaxColorPages); return false; }
    if (records > r.left() / kRecordBytes) { error = "has " + std::to_string(records) + " records beyond its bytes"; return false; }
    if (pages > records) { error = "has more pages than records (" + std::to_string(pages) + " pages)"; return false; }
    out.records.resize(records);
    for (std::uint32_t i = 0; i < records; ++i) {
        GlyphPageRecord& g = out.records[i];
        g.glyph = r.u16(); g.page = r.u16(); g.x = r.u16(); g.y = r.u16(); g.width = r.u16(); g.height = r.u16();
        g.bearing_x = r.f32(); g.bearing_y = r.f32(); g.advance = r.f32();
        const std::string where = "record " + std::to_string(i) + " (glyph " + std::to_string(g.glyph) + ")";
        if (g.glyph == 0 || std::uint32_t{g.glyph} >= out.font_glyphs) { error = where + " is beyond the font's " + std::to_string(out.font_glyphs) + " glyphs"; return false; }
        if (i > 0 && out.records[i - 1].glyph >= g.glyph) { error = where + " is not in ascending glyph order"; return false; }
        if (!std::isfinite(g.bearing_x) || !std::isfinite(g.bearing_y) || !std::isfinite(g.advance)) { error = where + " has a metric that is not a number"; return false; }
        if (g.page == kGlyphNoPage) {
            if (g.x != 0 || g.y != 0 || g.width != 0 || g.height != 0) { error = where + " has a rectangle but no page"; return false; }
        } else if (std::uint32_t{g.page} >= pages) {
            error = where + " names page " + std::to_string(g.page) + " of " + std::to_string(pages);
            return false;
        } else if (g.width == 0 || g.height == 0) {
            error = where + " has an empty rectangle on a page";
            return false;
        } else if (std::uint32_t{g.width} + 1 > out.page_size || std::uint32_t{g.height} + 1 > out.page_size) {
            // the packer places only what fits with its 1 px gap
            error = where + " is " + std::to_string(g.width) + " x " + std::to_string(g.height) + ", more than a page of " + std::to_string(out.page_size) + " takes with its gap";
            return false;
        }
    }
    out.pages.resize(pages);
    std::vector<std::uint8_t> used(pages, 0);
    for (const GlyphPageRecord& g : out.records) if (g.page != kGlyphNoPage) used[g.page] = 1;
    for (std::uint32_t i = 0; i < pages; ++i) {
        GlyphPageData& p = out.pages[i];
        const std::string where = "page " + std::to_string(i);
        if (r.left() < kPageHeaderBytes) { error = where + " is beyond the bytes"; return false; }
        const std::uint8_t kind = r.u8();
        if (kind > 1 || r.u8() != 0 || r.u8() != 0 || r.u8() != 0) { error = where + " has an unknown kind"; return false; }
        p.kind = static_cast<GlyphPageKind>(kind);
        p.cursor_x = r.u32(); p.shelf_y = r.u32(); p.shelf_height = r.u32();
        if (p.cursor_x > out.page_size || p.shelf_y > out.page_size || p.shelf_height > out.page_size - p.shelf_y) { error = where + " has a shelf outside the page"; return false; }
        if (used[i] == 0) { error = where + " holds no glyph"; return false; }
        const std::size_t size = static_cast<std::size_t>(p.used_rows()) * out.page_size * p.bytes_per_pixel();
        if (size > r.left()) { error = where + "'s rows are beyond the bytes"; return false; }
        p.pixels.assign(bytes.begin() + static_cast<std::ptrdiff_t>(r.at), bytes.begin() + static_cast<std::ptrdiff_t>(r.at + size));
        r.at += size;
    }
    if (r.left() != 0) { error = "has " + std::to_string(r.left()) + " bytes after its last page"; return false; }
    std::uint32_t sdf_pages = 0, color_pages = 0;
    for (const GlyphPageData& p : out.pages) ++(p.kind == GlyphPageKind::Color ? color_pages : sdf_pages);
    if (sdf_pages > kGlyphSetMaxSdfPages || color_pages > kGlyphSetMaxColorPages) {
        error = "has " + std::to_string(sdf_pages) + " SDF and " + std::to_string(color_pages) + " colour pages, a set holds at most " + std::to_string(kGlyphSetMaxSdfPages) + " and " + std::to_string(kGlyphSetMaxColorPages);
        return false;
    }
    for (const GlyphPageRecord& g : out.records) {
        if (g.page == kGlyphNoPage) continue;
        const GlyphPageData& p = out.pages[g.page];
        if (static_cast<std::uint32_t>(g.x) + std::uint32_t{g.width} > out.page_size || static_cast<std::uint32_t>(g.y) + std::uint32_t{g.height} > p.used_rows()) {
            error = "glyph " + std::to_string(g.glyph) + "'s rectangle lies outside page " + std::to_string(g.page);
            return false;
        }
        // above the open shelf, or on it left of its cursor: the next glyph the run-time packer places never overwrites it
        const bool above = std::uint32_t{g.y} + g.height <= p.shelf_y;
        const bool on_shelf = g.y >= p.shelf_y && std::uint32_t{g.y} + g.height <= p.shelf_y + p.shelf_height && std::uint32_t{g.x} + g.width <= p.cursor_x;
        if (!above && !on_shelf) {
            error = "glyph " + std::to_string(g.glyph) + "'s rectangle lies where page " + std::to_string(g.page) + "'s shelf places the next glyph";
            return false;
        }
    }
    // the packer opens a page with the glyph that did not fit the kind's last page, at the new page's origin
    std::vector<const GlyphPageRecord*> origin(pages, nullptr);
    for (const GlyphPageRecord& g : out.records) {
        if (g.page == kGlyphNoPage || g.x != 0 || g.y != 0) continue;
        if (origin[g.page] != nullptr) { error = "page " + std::to_string(g.page) + " has two glyphs at its origin"; return false; }
        origin[g.page] = &g;
    }
    std::uint32_t last[2] = {kGlyphNoPage, kGlyphNoPage};
    for (std::uint32_t j = 0; j < pages; ++j) {
        if (origin[j] == nullptr) { error = "page " + std::to_string(j) + " has no glyph at its origin"; return false; }
        std::uint32_t& i = last[static_cast<std::size_t>(out.pages[j].kind)];
        if (i != kGlyphNoPage) {
            const GlyphPageData& p = out.pages[i];
            const std::uint32_t w = origin[j]->width, h = origin[j]->height;
            const std::uint32_t shelf_y = p.cursor_x + w + 1 > out.page_size ? p.shelf_y + p.shelf_height + 1 : p.shelf_y;
            if (w + 1 <= out.page_size && shelf_y + h + 1 <= out.page_size) {
                error = "page " + std::to_string(i) + " is not full: glyph " + std::to_string(origin[j]->glyph) + " at the origin of page " + std::to_string(j) + " fits on it";
                return false;
            }
        }
        i = j;
    }
    return true;
}

core::Sha256 glyph_list_hash(std::span<const std::uint16_t> glyphs) {
    std::vector<std::uint8_t> b;
    b.reserve(glyphs.size() * 2);
    for (const std::uint16_t g : glyphs) { b.push_back(static_cast<std::uint8_t>(g)); b.push_back(static_cast<std::uint8_t>(g >> 8)); }
    return core::sha256(b);
}

core::Sha256 glyph_pages_key(const core::Sha256& font_hash, std::uint32_t face, bool color, std::span<const std::uint16_t> glyphs, const GlyphPageParams& params) {
    DerivationKey k;
    k.input("font", font_hash);
    k.input("face", static_cast<std::uint64_t>(face));
    k.input("encoder", "jage-glyph-pages");
    k.input("version", static_cast<std::uint64_t>(kGlyphPageEncoderVersion));
    k.input("format", static_cast<std::uint64_t>(kGlyphPageFormat));
    k.input("sdf_size", static_cast<std::uint64_t>(std::bit_cast<std::uint32_t>(params.sdf_size)));
    k.input("radius", static_cast<std::uint64_t>(std::bit_cast<std::uint32_t>(params.radius)));
    k.input("page_size", static_cast<std::uint64_t>(params.page_size));
    if (color) {
        k.input("color_size", static_cast<std::uint64_t>(std::bit_cast<std::uint32_t>(params.color_size)));
        k.input("color_format", "rgba8");
    }
    k.input("glyphs", glyph_list_hash(glyphs));
    k.input("max_sdf_pages", static_cast<std::uint64_t>(kGlyphSetMaxSdfPages));
    k.input("max_color_pages", static_cast<std::uint64_t>(kGlyphSetMaxColorPages));
    if (!params.variation.empty()) {
        std::vector<VariationCoord> sorted(params.variation.begin(), params.variation.end());
        std::sort(sorted.begin(), sorted.end(), [](const VariationCoord& a, const VariationCoord& b) { return a.tag < b.tag; });
        k.input("variation_version", static_cast<std::uint64_t>(kFontVariationVersion));
        k.input("variation_count", static_cast<std::uint64_t>(sorted.size()));
        for (const VariationCoord& c : sorted) {
            const float v = c.value == 0.0f ? 0.0f : c.value;
            k.input("variation_axis", static_cast<std::uint64_t>(c.tag) << 32 | std::bit_cast<std::uint32_t>(v));
        }
    }
    return k.finish();
}

bool derive_glyph_pages(DerivationCache& cache, const Font& font, const core::Sha256& font_hash, std::uint32_t face, std::span<const std::uint16_t> glyphs, const GlyphPageParams& params,
                        GlyphPageSet& out, std::string& error) {
    GlyphPageParams effective = params;
    if (effective.variation.empty() && font.has_variation()) effective.variation.assign(font.variation().begin(), font.variation().end());
    const core::Sha256 key = glyph_pages_key(font_hash, face, font.has_color(), glyphs, effective);
    const auto produce = [&](std::vector<std::uint8_t>& produced) {
        GlyphPageSet set;
        if (!build_glyph_pages(font, font_hash, face, glyphs, params, set, error)) return false;
        produced = write_glyph_pages(set);
        return true;
    };
    std::vector<std::uint8_t> bytes;
    if (!cache.derive(key, produce, bytes)) { if (error.empty()) error = "the glyph page derivation failed"; return false; }
    std::string why;
    // the whole list, or its cut where a kind stands at its cap; any other shorter set is made again
    const auto taken = [&] {
        if (out.sdf_size != params.sdf_size || out.radius != params.radius || out.color_size != params.color_size) return false;
        if (out.records.size() == glyphs.size()) {
            for (std::size_t i = 0; i < glyphs.size(); ++i) if (out.records[i].glyph != glyphs[i]) return false;
            return out.page_size == params.page_size;
        }
        GlyphPageKind full = GlyphPageKind::Sdf;
        return glyph_set_cut(font, out, glyphs, params, full);
    };
    if (read_glyph_pages(bytes, out, why) && out.font_hash == font_hash && out.face == face && out.font_glyphs == font.glyph_count() && taken()) return true;
    // a cached set that does not read is made again and replaces it
    if (!produce(bytes)) return false;
    if (!cache.write(key, bytes) && !cache.read_only()) { error = "the glyph page set did not write to the derivation cache"; return false; }
    return read_glyph_pages(bytes, out, error);
}

std::span<const std::string_view> default_face_files() noexcept {
    static constexpr std::string_view files[] = {"NotoSansSC-Regular.otf", "NotoSansJP-Regular.otf", "NotoSansTC-Regular.otf", "NotoSansKR-Regular.otf", "NotoSansThai-Regular.ttf", "Noto-COLRv1.ttf"};
    return files;
}

bool parse_glyph_table(std::string_view text, GlyphTable& out, std::string& error) {
    using core::json::Type;
    using core::json::Value;
    out = GlyphTable{};
    Value doc;
    core::json::ParseError pe;
    if (!core::json::parse(text, doc, pe)) { error = "is not JSON: " + pe.message; return false; }
    if (doc.type() != Type::Object) { error = "is not an object"; return false; }
    const Value* format = doc.find("format");
    if (format == nullptr || format->type() != Type::Int) { error = "has no integer member 'format'"; return false; }
    if (format->as_int() != kGlyphTableFormat) { error = "is format " + std::to_string(format->as_int()) + ", this player reads format " + std::to_string(kGlyphTableFormat); return false; }
    const Value* sets = doc.find("sets");
    if (sets == nullptr || sets->type() != Type::Array) { error = "has no array member 'sets'"; return false; }
    for (const Value& s : sets->as_array()) {
        const std::string where = "set " + std::to_string(out.sets.size());
        if (s.type() != Type::Object) { error = where + " is not an object"; return false; }
        GlyphTableEntry e;
        const Value* file = s.find("file");
        if (file == nullptr || file->type() != Type::String || !safe_file(file->as_string(), e.file)) { error = where + " has no 'file' below assets/ or fonts/"; return false; }
        const Value* face = s.find("face");
        const Value* glyphs = s.find("glyphs");
        if (face == nullptr || face->type() != Type::Int || face->as_int() < 0 || face->as_int() > 0xFFFF) { error = where + " has no 'face' from 0 to 65535"; return false; }
        if (glyphs == nullptr || glyphs->type() != Type::Int || glyphs->as_int() < 0 || glyphs->as_int() > 0xFFFF) { error = where + " has no 'glyphs' from 0 to 65535"; return false; }
        e.face = static_cast<std::uint32_t>(face->as_int());
        e.glyphs = static_cast<std::uint32_t>(glyphs->as_int());
        const Value* font = s.find("font");
        const Value* key = s.find("key");
        if (font == nullptr || font->type() != Type::String || !parse_hex(font->as_string(), e.font)) { error = where + " has a 'font' that is not 64 hex digits"; return false; }
        if (key == nullptr || key->type() != Type::String || !parse_hex(key->as_string(), e.key)) { error = where + " has a 'key' that is not 64 hex digits"; return false; }
        if (!out.sets.empty()) {
            const GlyphTableEntry& prev = out.sets.back();
            if (prev.file > e.file || (prev.file == e.file && prev.face >= e.face)) { error = where + " (" + e.file + ") is not in ascending order of file and face"; return false; }
        }
        out.sets.push_back(std::move(e));
    }
    return true;
}

std::string glyph_table_json(const GlyphTable& table) {
    using core::json::Value;
    std::vector<const GlyphTableEntry*> order;
    for (const GlyphTableEntry& e : table.sets) order.push_back(&e);
    std::sort(order.begin(), order.end(), [](const GlyphTableEntry* a, const GlyphTableEntry* b) { return a->file != b->file ? a->file < b->file : a->face < b->face; });
    core::json::Array sets;
    for (const GlyphTableEntry* e : order) {
        core::json::Object o;
        o.emplace_back("face", Value(static_cast<std::int64_t>(e->face)));
        o.emplace_back("file", Value(e->file));
        o.emplace_back("font", Value(e->font.hex()));
        o.emplace_back("glyphs", Value(static_cast<std::int64_t>(e->glyphs)));
        o.emplace_back("key", Value(e->key.hex()));
        sets.emplace_back(std::move(o));
    }
    core::json::Object o;
    o.emplace_back("format", Value(kGlyphTableFormat));
    o.emplace_back("sets", Value(std::move(sets)));
    return core::json::write(Value(std::move(o))) + "\n";
}

}  // namespace jage::assets
