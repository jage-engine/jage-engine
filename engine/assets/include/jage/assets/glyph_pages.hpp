#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/assets/font.hpp"
#include "jage/core/lifetime.hpp"
#include "jage/core/sha256.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// Glyph page sets: the derived glyph pages of one font file for a glyph list (manual 10, "Glyph page sets").
namespace jage::assets {

// The set's byte format; it is part of the key, so a set of another format is never read back from a cache.
inline constexpr std::uint32_t kGlyphPageEncoderVersion = 6;
inline constexpr std::uint32_t kGlyphPageFormat = 1;
inline constexpr float kGlyphSdfSize = 32, kGlyphSdfRadius = 4, kGlyphColorSize = 64;
inline constexpr std::uint32_t kGlyphPageSize = 1024;
inline constexpr std::uint32_t kGlyphPageMaxSize = 4096;
inline constexpr std::uint16_t kGlyphNoPage = 0xFFFF;
inline constexpr std::uint32_t kGlyphFontMaxGlyphs = 65536;  // glyph ids are 16 bits
// A project font of at most this many glyphs derives every glyph; a larger one, a colour face and a default face derive their list.
inline constexpr std::uint32_t kGlyphWholeFontLimit = 2048;
// The most pages of a kind in a set: a margin times the pages of kGlyphWholeFontLimit em-square glyphs of `cell` pixels.
inline constexpr std::uint32_t kGlyphSdfPageMargin = 4, kGlyphColorPageMargin = 2;
inline constexpr std::uint32_t glyph_set_max_pages(std::uint32_t cell, std::uint32_t margin) noexcept {
    const std::uint32_t per_page = (kGlyphPageSize / (cell + 1)) * (kGlyphPageSize / (cell + 1));
    return margin * ((kGlyphWholeFontLimit + per_page - 1) / per_page);
}
inline constexpr std::uint32_t kGlyphSetMaxSdfPages = glyph_set_max_pages(static_cast<std::uint32_t>(kGlyphSdfSize + 2 * kGlyphSdfRadius), kGlyphSdfPageMargin);
inline constexpr std::uint32_t kGlyphSetMaxColorPages = glyph_set_max_pages(static_cast<std::uint32_t>(kGlyphColorSize), kGlyphColorPageMargin);
// What a face holds of the largest set at the default page size: the run time's budget a face, so every set the writer makes is taken.
inline constexpr std::uint64_t kGlyphSetMaxBytes = std::uint64_t{kGlyphPageSize} * kGlyphPageSize * (kGlyphSetMaxSdfPages + 4u * kGlyphSetMaxColorPages);
static_assert(kGlyphSetMaxSdfPages == 16 && kGlyphSetMaxColorPages == 20 && kGlyphSetMaxBytes == std::uint64_t{96} << 20);

enum class GlyphPageKind : std::uint8_t { Sdf = 0, Color = 1 };  // R8 signed distance fields, RGBA8 colour bitmaps

// One glyph of the set: its rectangle on its page (kGlyphNoPage and 0 x 0 for a glyph without pixels), in the pixels of its page's kind.
struct GlyphPageRecord {
    std::uint16_t glyph = 0, page = kGlyphNoPage;
    std::uint16_t x = 0, y = 0, width = 0, height = 0;
    float bearing_x = 0, bearing_y = 0, advance = 0;
};
// A page as shelf packing left it: the rows above shelf_y + shelf_height hold the glyphs, the rows below are 0 and not stored.
struct GlyphPageData {
    GlyphPageKind kind = GlyphPageKind::Sdf;
    std::uint32_t cursor_x = 0, shelf_y = 0, shelf_height = 0;
    std::vector<std::uint8_t> pixels;  // used_rows() rows of size x bytes_per_pixel
    [[nodiscard]] std::uint32_t used_rows() const noexcept { return shelf_y + shelf_height; }
    [[nodiscard]] std::uint32_t bytes_per_pixel() const noexcept { return kind == GlyphPageKind::Color ? 4u : 1u; }
};
struct GlyphPageSet {
    core::Sha256 font_hash;            // the SHA-256 of the font file
    std::uint32_t face = 0;            // the face in a collection
    std::uint32_t font_glyphs = 0;     // the font's glyph count
    float sdf_size = kGlyphSdfSize, radius = kGlyphSdfRadius, color_size = kGlyphColorSize;
    std::uint32_t page_size = kGlyphPageSize;
    std::vector<GlyphPageRecord> records;  // ascending glyph id
    std::vector<GlyphPageData> pages;
    [[nodiscard]] const GlyphPageRecord* find(std::uint16_t glyph) const noexcept JAGE_LIFETIMEBOUND;
};

struct GlyphPageParams {
    float sdf_size = kGlyphSdfSize, radius = kGlyphSdfRadius, color_size = kGlyphColorSize;
    std::uint32_t page_size = kGlyphPageSize;
    std::vector<VariationCoord> variation;  // empty: default instance (key unchanged for static fonts)
};

// The shelf-packed pages of an ascending glyph list, up to the page caps: the records are the list's first glyphs that fit them.
[[nodiscard]] bool build_glyph_pages(const Font& font, const core::Sha256& font_hash, std::uint32_t face, std::span<const std::uint16_t> glyphs, const GlyphPageParams& params,
                                     GlyphPageSet& out, std::string& error);
// A shorter set is its list's cut only if its records lead the list and the next glyph's kind stands at its cap; `full` names that kind.
[[nodiscard]] bool glyph_set_cut(const Font& font, const GlyphPageSet& set, std::span<const std::uint16_t> glyphs, const GlyphPageParams& params, GlyphPageKind& full);
// The one Warning for a list a page cap cut: the font, the glyphs taken and left out, the full kind's cap, what a project does about it.
[[nodiscard]] std::string glyph_cap_warning(std::string_view font, std::size_t taken, std::size_t listed, GlyphPageKind full);
// Little-endian bytes without a time, a path or a name (manual 10 lists the layout).
[[nodiscard]] std::vector<std::uint8_t> write_glyph_pages(const GlyphPageSet& set);
// Untrusted bytes; every page of a kind but its last is full by the packer's rule (manual 10, "Glyph page sets").
[[nodiscard]] bool read_glyph_pages(std::span<const std::uint8_t> bytes, GlyphPageSet& out, std::string& error);

// The SHA-256 of a glyph list: its ids as 16-bit little-endian values in the given order.
[[nodiscard]] core::Sha256 glyph_list_hash(std::span<const std::uint16_t> glyphs);
// The derivation key of a set (manual 10, "Glyph page sets" lists its inputs).
[[nodiscard]] core::Sha256 glyph_pages_key(const core::Sha256& font_hash, std::uint32_t face, bool color, std::span<const std::uint16_t> glyphs, const GlyphPageParams& params = {});
// The set from the cache under its key, derived and stored on a miss; a cached set that does not read or names another font is derived again.
[[nodiscard]] bool derive_glyph_pages(DerivationCache& cache, const Font& font, const core::Sha256& font_hash, std::uint32_t face, std::span<const std::uint16_t> glyphs,
                                      const GlyphPageParams& params, GlyphPageSet& out, std::string& error);

// The engine's default faces in fallback order, file names of the font library (a player's fonts/ folder).
[[nodiscard]] std::span<const std::string_view> default_face_files() noexcept;

// The glyph table of a built client (manual 28, "Glyph pages"): per font file and face the key of its set.
inline constexpr std::string_view kGlyphTablePath = "cache/glyphs/sets.json";
inline constexpr std::string_view kGlyphListPath = "cache/glyphs.list";
inline constexpr std::int64_t kGlyphTableFormat = 1;
struct GlyphTableEntry {
    std::string file;          // "assets/<path>" of a project font, "fonts/<name>" of a default face
    std::uint32_t face = 0;
    core::Sha256 font;         // the font file's SHA-256
    core::Sha256 key;          // the set's derivation key
    std::uint32_t glyphs = 0;  // the set's glyph count
};
struct GlyphTable { std::vector<GlyphTableEntry> sets; };  // sorted by file, then face
[[nodiscard]] bool parse_glyph_table(std::string_view text, GlyphTable& out, std::string& error);
[[nodiscard]] std::string glyph_table_json(const GlyphTable& table);

}  // namespace jage::assets

JAGE_FP_STRICT_END
