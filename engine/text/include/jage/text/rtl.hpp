#pragma once
#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/lifetime.hpp"
#include "jage/text/bidi.hpp"
#include "jage/text/segmentation.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// RTL text pipeline (ported 1:1 from SilentFuture's localisation library): strings are UTF-8, styled spans stay balanced.
namespace jage::text {

// Digits in right-to-left text.
enum class RtlDigits : std::uint8_t { Keep = 0, ArabicIndic = 1, ExtendedArabicIndic = 2 };

// The string order a renderer expects.
enum class RtlLayout : std::uint8_t {
    Logical = 0,      // logical order, Arabic shaped: renderers with their own bidi reordering
    LeftToRight = 1,  // visual order, left to right, line by line; combining marks follow their base (L3)
    RightToLeft = 2   // each line reversed: renderers that lay a line out from right to left in string order
};

struct RtlOptions {
    TextDirection direction = TextDirection::RightToLeft;  // an RTL language shows RTL paragraphs even when a text starts with a Latin word
    bool shape = true;             // contextual Arabic shaping into presentation forms
    bool font_forms = false;       // a letter without presentation forms joins as well, its form left to the font's GSUB (unit_joining)
    bool strip_diacritics = false;
    RtlDigits digits = RtlDigits::Keep;
    bool rich_text = true;         // parse rich text tags and keep them balanced around the reordered text
    int max_line_length = 0;       // wrap paragraphs at this many characters (at spaces) when no layout engine supplies line breaks
    bool cjk_breaks = true;        // UAX #14 opportunities between ideographs, kana, Hangul and Thai words; false: only spaces and hyphens
    LineBreakOptions line_break;   // kinsoku strictness, East Asian ambiguity and the Thai dictionary
};

class RtlTextProcessor {
public:
    RtlOptions options;

    // Two steps so a layout engine can wrap first: prepare(text), measure shaped_text(), then build(layout, line_starts).
    void prepare(std::string_view text);
    // line_starts: byte offsets into shaped_text() where lines begin (0 may be omitted); empty wraps at max_line_length.
    [[nodiscard]] std::string build(RtlLayout layout, std::span<const int> line_starts = {});
    // Greedy line breaking of shaped_text() by `measure`: breaks after spaces, over-long words split between characters.
    void break_lines(float max_width, const std::function<float(std::string_view)>& measure, std::vector<int>& line_starts);

    // The prepared text in logical order with shaping and digits applied and every tag in place.
    [[nodiscard]] const std::string& shaped_text() const noexcept JAGE_LIFETIMEBOUND { return shaped_; }
    // True when some character resolves to a right-to-left level (or the paragraph direction is RTL).
    [[nodiscard]] bool has_right_to_left() const noexcept { return has_odd_levels_; }
    // Per-unit access for layout engines: the units of the prepared text in logical order.
    [[nodiscard]] int unit_count() const noexcept { return unit_count_; }
    [[nodiscard]] char32_t unit_code_point(int unit) const noexcept { return code_points_[static_cast<std::size_t>(unit)]; }
    [[nodiscard]] std::uint8_t unit_level(int unit) const noexcept { return levels_[static_cast<std::size_t>(unit)]; }
    [[nodiscard]] std::uint8_t unit_paragraph_level(int unit) const noexcept { return paragraph_levels_[static_cast<std::size_t>(unit)]; }
    [[nodiscard]] bool unit_deleted(int unit) const noexcept { return deleted_[static_cast<std::size_t>(unit)]; }
    [[nodiscard]] int unit_shaped_start(int unit) const noexcept { return shaped_start_[static_cast<std::size_t>(unit)]; }
    // The form of an Arabic-script letter that shaping left without a presentation form: the font's GSUB draws it.
    [[nodiscard]] JoiningForm unit_joining(int unit) const noexcept { return static_cast<std::size_t>(unit) < shape_joining_.size() ? shape_joining_[static_cast<std::size_t>(unit)] : JoiningForm::None; }
    // JAGE addition to the port: whether break_lines may start a line before this unit (read access only).
    [[nodiscard]] bool unit_break_opportunity(int unit) const { return is_break_opportunity_before(unit); }
    [[nodiscard]] bool unit_is_whitespace(int unit) const { return is_whitespace_unit(unit); }
    // Visual order of the units [start, end) of one line (indexes into the line's kept units), with L1-L3 applied.
    void visual_order(int start, int end, bool wrapped, std::vector<int>& line_units, std::vector<std::uint8_t>& line_levels, std::vector<int>& order);

    // Every array is kept between prepare calls: the capacity held, and the release of what is above a text of `code_points` code points.
    [[nodiscard]] std::size_t bytes() const noexcept;
    void shrink_to(std::size_t code_points) noexcept;

private:
    enum class UnitKind : std::uint8_t { Char, Object, Space, Break };
    enum class TagKind : std::uint8_t { Open, Close, Attached };
    struct Tag { int position; int start; int length; TagKind kind; int match; };
    struct StyleNode { int tag; int parent; int depth; };

    void parse_units();
    void add_unit(char32_t code_point, int start, int length, UnitKind kind);
    void add_tag(int start, int length, TagKind kind);
    bool try_read_tag(int start, int& length, std::string& name, bool& closing) const;
    std::string tag_name(int tag) const;
    void match_tags();
    int remove_from_chain(int node, int open_tag);
    void apply_digits();
    void shape_units();
    void move_tags_off_deleted_units();
    void build_shaped_text();
    void resolve_levels();
    void collect_line_breaks(std::span<const int> line_starts);
    void wrap_by_length(int start, int end, int max_length);
    int unit_at_shaped_offset(int offset) const;
    void emit_line(int start, int end, RtlLayout layout, bool last_line, bool wrapped);
    void emit_attached_tags(int unit);
    void emit_unit(int unit, std::uint8_t level);
    void switch_style(int node);
    void break_paragraph(int start, int end, float max_width, const std::function<float(std::string_view)>& measure, std::vector<int>& line_starts);
    float measure_units(int from, int to, const std::function<float(std::string_view)>& measure) const;
    bool is_break_opportunity_before(int unit) const { return break_before_[static_cast<std::size_t>(unit)] != 0; }
    void compute_break_opportunities();
    bool is_whitespace_unit(int unit) const;
    bool is_paragraph_break(int unit) const;

    std::string source_, shaped_, builder_;
    int unit_count_ = 0;
    std::vector<char32_t> code_points_;
    std::vector<int> unit_start_, unit_length_, shaped_start_, shaped_length_, style_of_;
    std::vector<UnitKind> unit_kinds_;
    std::vector<bool> deleted_;
    std::vector<BidiClass> classes_;
    std::vector<std::uint8_t> levels_, paragraph_levels_;
    std::vector<Tag> tags_;
    std::vector<StyleNode> styles_;
    BidiResolver resolver_;
    bool changed_ = false, has_odd_levels_ = false;
    std::vector<int> paragraph_units_;
    std::vector<char32_t> paragraph_code_points_;
    std::vector<BidiClass> paragraph_classes_;
    std::vector<int> line_units_, order_, line_breaks_, open_path_, wanted_path_;
    std::vector<std::uint8_t> line_levels_;
    std::vector<BidiClass> line_classes_;
    std::vector<std::uint8_t> break_before_;  // per unit: a line may start here (UAX #14)
    std::vector<char32_t> break_text_;
    std::vector<int> break_units_;
    std::vector<BreakKind> break_kinds_;
    LineBreakScratch break_scratch_;
    std::vector<int> open_tags_, chain_;
    std::vector<char32_t> shape_before_, shape_forms_;
    std::vector<JoiningType> shape_types_;
    std::vector<JoiningForm> shape_joining_;
    std::unique_ptr<bool[]> shape_deleted_;
    std::size_t shape_deleted_size_ = 0;
};

// Convenience over a shared processor.
[[nodiscard]] std::string rtl_to_visual(std::string_view text, const RtlOptions& options = {});      // visual left-to-right string
[[nodiscard]] std::string rtl_to_right_to_left(std::string_view text, const RtlOptions& options = {});  // line-reversed string for RTL layout engines
[[nodiscard]] std::string rtl_shape(std::string_view text, const RtlOptions& options = {});          // logical order with shaping (and digits) applied
[[nodiscard]] bool contains_right_to_left(std::string_view text);  // R, AL, AN or RTL controls

}  // namespace jage::text

JAGE_FP_STRICT_END
