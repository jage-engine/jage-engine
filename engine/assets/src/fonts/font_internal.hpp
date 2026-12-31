#pragma once
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "jage/assets/font.hpp"

// Internals of the font parsers: a bounds-checked big-endian reader and the parsed indexes of layout, colour and variation tables.
namespace jage::assets::detail {

struct Reader {
    const std::uint8_t* p = nullptr;
    std::size_t n = 0;
    Reader() = default;
    Reader(const std::uint8_t* data, std::size_t size) noexcept : p(data), n(size) {}
    [[nodiscard]] std::uint8_t u8(std::size_t o) const noexcept { return o < n ? p[o] : 0; }
    [[nodiscard]] std::int8_t s8(std::size_t o) const noexcept { return static_cast<std::int8_t>(u8(o)); }
    [[nodiscard]] std::uint16_t u16(std::size_t o) const noexcept { return has(o, 2) ? static_cast<std::uint16_t>(p[o] << 8 | p[o + 1]) : 0; }
    [[nodiscard]] std::int16_t s16(std::size_t o) const noexcept { return static_cast<std::int16_t>(u16(o)); }
    [[nodiscard]] std::uint32_t u32(std::size_t o) const noexcept { return has(o, 4) ? static_cast<std::uint32_t>(p[o]) << 24 | static_cast<std::uint32_t>(p[o + 1]) << 16 | static_cast<std::uint32_t>(p[o + 2]) << 8 | p[o + 3] : 0; }
    [[nodiscard]] std::int32_t s32(std::size_t o) const noexcept { return static_cast<std::int32_t>(u32(o)); }
    [[nodiscard]] bool has(std::size_t o, std::size_t len) const noexcept { return o <= n && len <= n - o; }
    [[nodiscard]] Reader sub(std::size_t o) const noexcept { return o < n ? Reader(p + o, n - o) : Reader(); }
    [[nodiscard]] Reader slice(std::size_t o, std::size_t len) const noexcept { return has(o, len) ? Reader(p + o, len) : Reader(); }
    [[nodiscard]] bool empty() const noexcept { return n == 0; }
};

struct FontBuffers {
    std::vector<std::uint8_t> data;
    std::unordered_map<std::string, TableEntry> tables;
    std::unordered_map<std::uint32_t, std::uint16_t> cmap;
    std::unordered_map<std::uint32_t, float> kern;  // (left << 16 | right) -> value
    mutable std::atomic<bool> variation_refused{false};  // the warning about a shaping call over its variation limit went out
};

// A glyph outline flattened to line segments; curves are subdivided, the coordinates multiplied by `scale`.
struct Segment { float x0, y0, x1, y1; };
void flatten_outline(const GlyphOutline& outline, float scale, std::vector<Segment>& segments);
[[nodiscard]] bool font_outline_work(const Font& font, std::uint16_t glyph, GlyphOutline& out, std::size_t& work);

// The first stop at or past `at`, the first of all left out, or the end; the stops are sorted by position.
template <typename Stop>
[[nodiscard]] const Stop* next_stop(std::span<const Stop> stops, float at) {
    return std::lower_bound(stops.data() + 1, stops.data() + stops.size(), at, [](const Stop& stop, float v) { return stop.t < v; });
}

// Coverage table: the index of a glyph, or -1.
[[nodiscard]] int coverage_index(const Reader& coverage, std::uint16_t glyph) noexcept;
// ClassDef table: the class of a glyph (0 when absent).
[[nodiscard]] std::uint16_t class_of(const Reader& class_def, std::uint16_t glyph) noexcept;

struct LookupInfo {
    std::uint16_t type = 0, flag = 0, mark_set = 0;
    std::vector<std::uint32_t> subtables;       // offsets from the start of the table, extension subtables resolved
    std::vector<std::uint16_t> subtable_types;
};
struct LayoutTable {
    std::uint32_t offset = 0, length = 0;      // in the font file
    std::uint32_t script_list = 0, feature_list = 0;  // from the start of the table
    std::vector<LookupInfo> lookups;
    [[nodiscard]] bool present() const noexcept { return length > 0; }
};
struct OtLayout {
    std::uint32_t gdef_offset = 0, gdef_length = 0;
    std::uint32_t glyph_class_def = 0, mark_attach_class_def = 0, mark_glyph_sets = 0;  // from the start of GDEF
    std::uint32_t item_var_store = 0;  // GDEF v1.3 ItemVariationStore offset from start of GDEF (0 when absent)
    LayoutTable gsub, gpos;
};

struct VariationTables {
    std::vector<VariationAxis> axes;
    std::vector<std::vector<std::pair<float, float>>> avar_maps;
    std::uint32_t hvar_offset = 0, hvar_length = 0;
    std::uint32_t hvar_ivs = 0, hvar_adv_map = 0, hvar_lsb_map = 0;
    std::uint32_t gvar_offset = 0, gvar_length = 0;
    std::uint16_t gvar_axis_count = 0, gvar_shared_count = 0, gvar_glyph_count = 0, gvar_flags = 0;
    std::uint32_t gvar_shared_offset = 0, gvar_data_offset = 0;
    std::vector<float> trak_sizes;
    std::vector<float> trak_values;  // track 0.0 FUnits at each size
    [[nodiscard]] bool has_hvar() const noexcept { return hvar_length > 0 && hvar_ivs > 0; }
    [[nodiscard]] bool has_gvar() const noexcept { return gvar_length > 0 && gvar_axis_count > 0 && gvar_glyph_count > 0; }
    [[nodiscard]] bool has_trak() const noexcept { return !trak_sizes.empty() && trak_sizes.size() == trak_values.size(); }
};

[[nodiscard]] std::shared_ptr<const OtLayout> parse_layout(const Reader& file, std::uint32_t gdef_offset, std::uint32_t gdef_length, std::uint32_t gsub_offset, std::uint32_t gsub_length, std::uint32_t gpos_offset, std::uint32_t gpos_length);

[[nodiscard]] std::shared_ptr<const ColorTables> parse_color(const Reader& file, const std::uint32_t (&offsets)[5], const std::uint32_t (&lengths)[5], std::uint16_t glyph_count);

// Parses fvar, avar, HVAR, gvar and trak; returns null when none are usable.
[[nodiscard]] std::shared_ptr<const VariationTables> parse_variation(const Reader& file, const std::uint32_t (&offsets)[5], const std::uint32_t (&lengths)[5], std::uint16_t glyph_count);

// Normalises user coordinates through fvar and avar, writing canonical non-default coords, normalized [-1, 1] values and their 64-bit key.
void normalize_variation(const VariationTables& var, std::span<const VariationCoord> coords, std::vector<VariationCoord>& canonical_out, std::vector<float>& normalized_out, std::uint64_t& key_out);

// What the variation of one shaping call may read, in region axes, deltas and point numbers: HVAR and gvar advances, GPOS values and anchors.
[[nodiscard]] constexpr std::size_t shape_variation_limit(std::size_t code_points) noexcept { return (std::size_t{1} << 22) + (std::min(code_points, std::size_t{1} << 17) << 13); }
// Shapes as Font::shape does and says what the variation read of that limit.
[[nodiscard]] bool font_shape_work(const Font& font, std::span<const char32_t> text, const ShapeOptions& options, std::vector<ShapedGlyph>& out, ShapeScratch& scratch, std::size_t& work);

// Evaluates an OpenType ItemVariationStore delta for (outer, inner) at `normalized` coordinates; its region axes come out of `room`, 0 when it holds fewer.
[[nodiscard]] float eval_item_variation_store(const Reader& ivs, std::uint16_t outer, std::uint16_t inner, std::span<const float> normalized, std::size_t& room) noexcept;

// HVAR advance delta in font units (returns false when HVAR is absent), and the LSB delta (false without a map for it).
[[nodiscard]] bool hvar_advance_delta(const Reader& file, const VariationTables& var, std::uint16_t glyph, std::span<const float> normalized, float& delta, std::size_t& room) noexcept;
[[nodiscard]] bool hvar_lsb_delta(const Reader& file, const VariationTables& var, std::uint16_t glyph, std::span<const float> normalized, float& delta, std::size_t& room) noexcept;

// Applies gvar deltas (including IUP) to a simple glyph's coordinates in place; `pp0_dx` is the shift of its left phantom point. `room` is what is
// left of the outline's kMaxGvarWork, here and in gvar_apply_composite; false when the glyph needs more.
inline constexpr std::size_t kMaxGvarWork = std::size_t{1} << 22;  // deltas, point numbers and tuple axes one outline may read, composites included
[[nodiscard]] bool gvar_apply_simple(const Reader& file, const VariationTables& var, std::uint16_t glyph, std::span<const float> normalized, std::span<const std::uint16_t> contour_ends, std::vector<float>& xs, std::vector<float>& ys, float& pp0_dx, std::size_t& room);

// Evaluates gvar component (dx, dy) deltas for a composite glyph (no IUP) and the shift of its left phantom point.
[[nodiscard]] bool gvar_apply_composite(const Reader& file, const VariationTables& var, std::uint16_t glyph, std::span<const float> normalized, std::size_t component_count, std::vector<float>& comp_dx, std::vector<float>& comp_dy, float& pp0_dx, std::size_t& room);

// Evaluates gvar phantom-point advance and LSB deltas when HVAR is absent; one glyph reads at most a sixteenth of kMaxGvarWork, out of `room`.
[[nodiscard]] bool gvar_phantom_deltas(const Reader& file, const VariationTables& var, std::uint16_t glyph, std::uint32_t glyph_points, std::span<const float> normalized, float& advance_delta, float& lsb_delta, std::size_t& room) noexcept;

// Horizontal track 0.0 value in font units at `point_size`, linearly interpolated and clamped to the table's size range.
[[nodiscard]] float trak_value(const VariationTables& var, float point_size) noexcept;

}  // namespace jage::assets::detail
