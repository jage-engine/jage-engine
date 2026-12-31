#pragma once
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/assets/image.hpp"
#include "jage/core/lifetime.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::assets {

// Own TrueType and OpenType parsing and signed-distance-field atlases per declared script coverage.

struct GlyphPoint { float x = 0, y = 0; bool on_curve = true; };
struct GlyphOutline { std::vector<std::vector<GlyphPoint>> contours; bool cubic = false; };  // quadratic (TrueType) or cubic (CFF) control points
struct GlyphMetrics { float advance = 0, lsb = 0; float xmin = 0, ymin = 0, xmax = 0, ymax = 0; };

// Four-byte big-endian OpenType tag (e.g. font_tag("wght") == 0x77676874).
[[nodiscard]] constexpr std::uint32_t font_tag(std::string_view s) noexcept {
    return s.size() == 4
        ? (static_cast<std::uint32_t>(static_cast<std::uint8_t>(s[0])) << 24 |
           static_cast<std::uint32_t>(static_cast<std::uint8_t>(s[1])) << 16 |
           static_cast<std::uint32_t>(static_cast<std::uint8_t>(s[2])) << 8 |
           static_cast<std::uint32_t>(static_cast<std::uint8_t>(s[3])))
        : 0u;
}
inline constexpr std::uint32_t kAxisWeight = font_tag("wght");
inline constexpr std::uint32_t kAxisOpticalSize = font_tag("opsz");
inline constexpr std::uint32_t kAxisWidth = font_tag("wdth");

struct VariationAxis {
    std::uint32_t tag = 0;
    float minimum = 0, default_value = 0, maximum = 0;
};
struct VariationCoord {
    std::uint32_t tag = 0;
    float value = 0;
    [[nodiscard]] bool operator==(const VariationCoord&) const noexcept = default;
};

class Font;
class ShapeScratch;
struct ShapeOptions;
struct ShapedGlyph;
namespace detail { struct OtLayout; struct ColorTables; bool font_outline_work(const Font&, std::uint16_t, GlyphOutline&, std::size_t&); bool font_shape_work(const Font&, std::span<const char32_t>, const ShapeOptions&, std::vector<ShapedGlyph>&, ShapeScratch&, std::size_t&); struct VariationTables; struct FontBuffers; struct TableEntry { std::uint32_t offset = 0, length = 0; }; }

// Shaping: code points to positioned glyphs through GSUB (ligatures, contextual alternates, mark composition) and
// GPOS (kerning, mark attachment). Units are font units; Indic reordering is not part of it.
struct ShapeOptions {
    std::string script = "DFLT";   // ISO 15924 code ("Latn", "Thai") or OpenType script tag
    std::string language;          // OpenType language system tag ("THA ", "JAN "); empty: the script's default
    bool right_to_left = false;    // the run is right to left (the glyphs stay in logical order)
    bool kerning = true;           // GPOS kern, or the legacy kern table when the font has no kern lookups
    bool ligatures = true;         // liga, clig, calt and rclt on top of ccmp, locl and rlig
    bool substitution = true;      // false: no GSUB at all (text already shaped into presentation forms), positioning only
    // Per code point (empty: none): 1 isolated, 2 final, 3 medial, 4 initial; the font's isol, fina, medi or init lookups draw that form.
    std::span<const std::uint8_t> joining;
};
struct ShapedGlyph {
    std::uint16_t glyph = 0;       // 0: the font has no glyph for the code point
    std::uint32_t cluster = 0;     // index of the first code point of the glyph's cluster
    float x_advance = 0, x_offset = 0, y_offset = 0;
};

// Working memory of Font::shape: glyph and placement arrays, match buffers and the lookup plans of the fonts it shaped with.
class ShapeScratch {
public:
    ShapeScratch() noexcept;
    ~ShapeScratch();
    ShapeScratch(ShapeScratch&&) noexcept;
    ShapeScratch& operator=(ShapeScratch&&) noexcept;
    ShapeScratch(const ShapeScratch&) = delete;
    ShapeScratch& operator=(const ShapeScratch&) = delete;
    void trim() noexcept;                                  // frees everything, plans included
    [[nodiscard]] std::size_t bytes() const noexcept;      // capacity held
    [[nodiscard]] std::uint64_t plans_built() const noexcept;  // lookup plans built since construction
    // Releases the capacity above what a run of `code_points` code points needs; the plans stay.
    void shrink_to(std::size_t code_points) noexcept;

private:
    friend class Font;
    friend bool detail::font_shape_work(const Font&, std::span<const char32_t>, const ShapeOptions&, std::vector<ShapedGlyph>&, ShapeScratch&, std::size_t&);
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Colour glyph sources a font may carry.
enum class ColorFormat : std::uint8_t { None, ColrV0, ColrV1, Cbdt, Sbix };
struct ColorGlyph {
    std::uint32_t width = 0, height = 0;
    float bearing_x = 0, bearing_y = 0;  // pixels from the origin to the top-left corner of the bitmap, y up
    std::vector<std::uint8_t> rgba;      // straight alpha, rows top-down
};

class Font {
public:
    [[nodiscard]] bool load(std::span<const std::uint8_t> bytes, std::string& error);  // keeps a copy of the bytes
    [[nodiscard]] std::string_view family() const noexcept JAGE_LIFETIMEBOUND { return family_; }
    [[nodiscard]] std::string_view style() const noexcept JAGE_LIFETIMEBOUND { return style_; }
    [[nodiscard]] std::uint16_t units_per_em() const noexcept { return upem_; }
    [[nodiscard]] float ascender() const noexcept { return ascender_; }
    [[nodiscard]] float descender() const noexcept { return descender_; }
    [[nodiscard]] float line_gap() const noexcept { return line_gap_; }
    [[nodiscard]] std::uint16_t glyph_count() const noexcept { return glyph_count_; }
    [[nodiscard]] bool cff() const noexcept { return cff_; }
    // The grid cell of a pixel font in font units; 0 for any other font.
    [[nodiscard]] float pixel_cell() const noexcept { return pixel_cell_; }
    [[nodiscard]] std::uint16_t glyph_index(std::uint32_t codepoint) const noexcept;  // 0 = .notdef
    [[nodiscard]] GlyphMetrics metrics(std::uint16_t glyph) const noexcept;             // font units
    [[nodiscard]] float advance(std::uint16_t glyph) const noexcept;                    // font units, from hmtx only
    [[nodiscard]] bool outline(std::uint16_t glyph, GlyphOutline& out) const;           // font units, composites resolved
    [[nodiscard]] float kerning(std::uint16_t left, std::uint16_t right) const noexcept;  // font units
    [[nodiscard]] std::vector<std::pair<std::uint32_t, std::uint32_t>> coverage() const;  // codepoint ranges in the cmap
    [[nodiscard]] const std::unordered_map<std::uint32_t, float>& kerning_table() const noexcept JAGE_LIFETIMEBOUND;  // (left glyph << 16 | right glyph) -> font units
    // Shapes `text` (one run of one script and direction) in logical order; every code point maps to a glyph or glyph 0.
    [[nodiscard]] bool shape(std::span<const char32_t> text, const ShapeOptions& options, std::vector<ShapedGlyph>& out) const;  // over detail::shape_variation_limit: the default instance's values
    // The same with the caller's working memory: no allocation once the scratch has held a run as long and a plan for the options.
    [[nodiscard]] bool shape(std::span<const char32_t> text, const ShapeOptions& options, std::vector<ShapedGlyph>& out, ShapeScratch& scratch) const;
    // Unique per load in the process, never reused: shape plans are keyed by it (0: never loaded).
    [[nodiscard]] std::uint64_t serial() const noexcept { return serial_; }
    [[nodiscard]] bool has_layout() const noexcept { return layout_ != nullptr; }
    // Colour glyphs: COLR version 0 and 1 with CPAL, CBDT/CBLC and sbix bitmaps, rendered to `pixel_size` pixels per em.
    [[nodiscard]] bool has_color() const noexcept { return color_ != nullptr; }
    [[nodiscard]] bool has_color_glyph(std::uint16_t glyph) const;
    [[nodiscard]] bool color_glyph(std::uint16_t glyph, float pixel_size, ColorGlyph& out) const;
    // TrueType variable instances (fvar, avar, gvar, HVAR) and Apple AAT tracking (trak).
    [[nodiscard]] bool is_variable() const noexcept;
    [[nodiscard]] std::span<const VariationAxis> variation_axes() const noexcept JAGE_LIFETIMEBOUND;
    [[nodiscard]] const VariationAxis* find_axis(std::uint32_t tag) const noexcept JAGE_LIFETIMEBOUND;
    [[nodiscard]] bool has_variation() const noexcept { return !variation_.empty(); }
    [[nodiscard]] std::span<const VariationCoord> variation() const noexcept JAGE_LIFETIMEBOUND { return variation_; }
    [[nodiscard]] std::span<const float> normalized_variation() const noexcept JAGE_LIFETIMEBOUND { return normalized_; }
    [[nodiscard]] std::uint64_t variation_key() const noexcept { return variation_key_; }
    // Lightweight instance sharing the loaded file bytes and tables; non-variable fonts return a shared copy at default coordinates.
    [[nodiscard]] std::shared_ptr<const Font> instantiate(std::span<const VariationCoord> coords) const;
    [[nodiscard]] bool has_tracking() const noexcept;
    // Horizontal track 0.0 value in font units at `point_size`, linearly interpolated across the trak size table (0 when absent).
    [[nodiscard]] float tracking(float point_size) const noexcept;

private:
    using Table = detail::TableEntry;
    [[nodiscard]] const Table* table(const char* tag) const noexcept JAGE_LIFETIMEBOUND;
    bool parse_cmap(detail::FontBuffers& buf, std::string& error);
    void detect_pixel_cell();
    bool parse_kern(detail::FontBuffers& buf);
    bool parse_gpos(detail::FontBuffers& buf);
    bool parse_cff(std::string& error);
    friend bool detail::font_outline_work(const Font&, std::uint16_t, GlyphOutline&, std::size_t&);
    friend bool detail::font_shape_work(const Font&, std::span<const char32_t>, const ShapeOptions&, std::vector<ShapedGlyph>&, ShapeScratch&, std::size_t&);
    // Advance at `normalized` coordinates (empty: the default instance); what the variation tables cost comes out of `room`.
    [[nodiscard]] float advance_at(std::uint16_t glyph, std::span<const float> normalized, std::size_t& room) const noexcept;
    [[nodiscard]] bool gvar_metrics(std::uint16_t glyph, std::span<const float> normalized, float& advance, float& bearing, std::size_t& room) const noexcept;
    void shape_at(std::span<const char32_t> text, const ShapeOptions& options, std::vector<ShapedGlyph>& out, ShapeScratch& scratch, std::span<const float> normalized, std::size_t& room) const;
    // `origin` is the glyph's varied left phantom point, which the caller takes from the whole outline.
    bool glyf_outline(std::uint16_t glyph, GlyphOutline& out, int depth, std::size_t& budget, std::size_t& points, std::size_t& gvar_room, float a, float b, float c, float d, float dx, float dy, float& origin, std::size_t* work = nullptr) const;
    bool cff_outline(std::uint16_t glyph, GlyphOutline& out, std::size_t* work = nullptr) const;
    std::shared_ptr<const detail::FontBuffers> buffers_;
    std::string family_, style_;
    std::uint16_t upem_ = 1000, glyph_count_ = 0, hmetrics_ = 0;
    std::int16_t index_to_loc_ = 0;
    float ascender_ = 0, descender_ = 0, line_gap_ = 0;
    bool cff_ = false;
    float pixel_cell_ = 0;
    // CFF state
    std::uint32_t cff_charstrings_ = 0, cff_gsubrs_ = 0, cff_subrs_ = 0, cff_fdselect_ = 0, cff_fdarray_ = 0;
    std::vector<std::uint32_t> cff_fd_subrs_;
    float cff_nominal_width_ = 0, cff_default_width_ = 0;
    std::vector<float> cff_matrix_{0.001f, 0, 0, 0.001f, 0, 0};
    std::shared_ptr<const detail::OtLayout> layout_;
    std::shared_ptr<const detail::ColorTables> color_;
    std::shared_ptr<const detail::VariationTables> var_;
    std::vector<VariationCoord> variation_;
    std::vector<float> normalized_;
    std::uint64_t variation_key_ = 0;
    std::uint64_t serial_ = 0;
};

// SDF of one glyph, R8 (128 is the edge, larger is inside); `radius` and `padding` in pixels.
struct GlyphBitmap { std::uint32_t width = 0, height = 0; float bearing_x = 0, bearing_y = 0;  // pixels, from the origin to the bitmap's top-left
    std::vector<std::uint8_t> pixels; };
[[nodiscard]] bool render_sdf(const Font& font, std::uint16_t glyph, float pixel_size, float radius, GlyphBitmap& out);
// The same field of an outline in font units times `scale`: distance to the filled shape's boundary, overlapping contours merged.
void render_outline_sdf(const GlyphOutline& outline, float scale, float radius, GlyphBitmap& out);

// The atlas: shelf-packed glyph bitmaps for a coverage, plus metrics and kerning in pixels.
struct AtlasGlyph { std::uint32_t codepoint = 0; std::uint16_t glyph = 0; std::uint32_t x = 0, y = 0, width = 0, height = 0; float bearing_x = 0, bearing_y = 0, advance = 0; };
struct FontAtlas {
    std::uint32_t width = 0, height = 0;
    float pixel_size = 0, radius = 0, ascender = 0, descender = 0, line_gap = 0;
    std::vector<std::uint8_t> pixels;  // R8
    std::vector<AtlasGlyph> glyphs;
    std::vector<std::pair<std::uint64_t, float>> kerning;  // key = left codepoint << 32 | right codepoint (64 bits: every code point up to U+10FFFF is exact)
    std::size_t kerning_pairs_scanned = 0;  // build_atlas work count: the font's kerning pairs it visited (not serialized); never glyphs squared
};
struct AtlasTarget {
    float pixel_size = 48;
    float radius = 6;
    std::uint32_t max_width = 2048;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> ranges;  // inclusive codepoint ranges; empty: the font's coverage up to 2048 glyphs
};
[[nodiscard]] std::vector<std::pair<std::uint32_t, std::uint32_t>> script_ranges(std::string_view script);  // latin, latin-ext, cyrillic, greek, cjk, arabic, hebrew, emoji, all
[[nodiscard]] bool build_atlas(const Font& font, const AtlasTarget& target, FontAtlas& out, std::string& error);
[[nodiscard]] std::vector<std::uint8_t> serialize_atlas(const FontAtlas& atlas);
[[nodiscard]] bool deserialize_atlas(std::span<const std::uint8_t> bytes, FontAtlas& out);
constexpr std::uint32_t kFontEncoderVersion = 7;  // bump when the encoded bytes change
constexpr std::uint32_t kFontVariationVersion = 2;  // bump when only the bytes of a varied instance change
[[nodiscard]] constexpr std::uint64_t kerning_key(std::uint32_t left, std::uint32_t right) noexcept { return static_cast<std::uint64_t>(left) << 32 | right; }
[[nodiscard]] core::Sha256 font_derivation_key(const core::Sha256& font_hash, const AtlasTarget& target);
[[nodiscard]] bool derive_atlas(DerivationCache& cache, const Font& font, const core::Sha256& font_hash, const AtlasTarget& target, FontAtlas& out, std::string& error);

}  // namespace jage::assets

JAGE_FP_STRICT_END
