#pragma once
#include <compare>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/assets/font.hpp"
#include "jage/core/sha256.hpp"

// The recorded glyph lists (manual 10, "Glyph lists"): the build's cache/glyphs.list and the per-user list of a player's starts.
namespace jage::assets {

// A drawn glyph: the font by the first eight bytes of its file's SHA-256 (little-endian), and the glyph id.
struct GlyphUse {
    std::uint64_t font = 0;
    std::uint16_t glyph = 0;
    friend bool operator==(const GlyphUse&, const GlyphUse&) = default;
    friend auto operator<=>(const GlyphUse&, const GlyphUse&) = default;
};
[[nodiscard]] std::uint64_t glyph_font_id(const core::Sha256& font_hash) noexcept;

// "JAGEGLL1", u32 count, count x {u64 font, u16 glyph, u16 0}: strictly ascending, no glyph 0.
[[nodiscard]] std::vector<std::uint8_t> write_glyph_list(std::span<const GlyphUse> sorted);
[[nodiscard]] bool read_glyph_list(std::span<const std::uint8_t> bytes, std::vector<GlyphUse>& out, std::string& error);
// The union of two sorted lists, sorted.
[[nodiscard]] std::vector<GlyphUse> merge_glyph_lists(std::span<const GlyphUse> a, std::span<const GlyphUse> b);
// The records whose font is one of `fonts` (ids of glyph_font_id): a font no longer in the project drops out.
[[nodiscard]] std::vector<GlyphUse> keep_glyph_fonts(std::span<const GlyphUse> list, std::span<const std::uint64_t> fonts);

// The per-user list: at most kGlyphUserListBound records, each with the number of the start that drew it last.
inline constexpr std::size_t kGlyphUserListBound = 2048;
struct GlyphUserRecord {
    GlyphUse use;
    std::uint32_t last_start = 0;
    friend bool operator==(const GlyphUserRecord&, const GlyphUserRecord&) = default;
};
struct GlyphUserList {
    std::uint32_t start = 0;                 // the number of the last start written
    std::vector<GlyphUserRecord> records;    // ascending by use
};
// "JAGEGLU1", u32 start, u32 count, count x {u64 font, u16 glyph, u16 0, u32 last start}: ascending by use, last start <= start.
[[nodiscard]] std::vector<std::uint8_t> write_glyph_user_list(const GlyphUserList& list);
[[nodiscard]] bool read_glyph_user_list(std::span<const std::uint8_t> bytes, GlyphUserList& out, std::string& error);
// A start that drew `drawn` takes the next number; over the bound the oldest records go (manual 10, "Glyph lists").
void record_glyph_start(GlyphUserList& list, std::span<const GlyphUse> drawn);

// Text a glyph list shapes through a face: one run of one script, in logical order after bidi shaping.
struct GlyphRun {
    std::u32string text;
    std::string script = "DFLT";   // ISO 15924 code or OpenType tag
    std::string language;          // OpenType language system tag, empty for the script's default
    bool substitution = true;      // false for text already in presentation forms
};
// The ascending glyph list of a font's set (manual 10, "Glyph page sets"); a pixel face has none.
[[nodiscard]] std::vector<std::uint16_t> glyph_set_list(const Font& font, std::uint64_t font_id, bool whole, std::span<const GlyphUse> recorded, std::span<const GlyphRun> runs);
// Whether the glyph list derives every glyph of a font that is not a default face.
[[nodiscard]] bool glyph_set_whole(const Font& font) noexcept;

}  // namespace jage::assets
