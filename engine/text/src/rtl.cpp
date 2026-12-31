#include "jage/text/rtl.hpp"

#include <algorithm>
#include <cmath>
#include <memory>

namespace jage::text {
namespace {
bool is_ascii_letter(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
bool is_ascii_alnum(char c) { return is_ascii_letter(c) || (c >= '0' && c <= '9'); }
std::string lower(std::string s) { for (char& c : s) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a'); return s; }
int utf8_length(unsigned char c) { return c < 0x80 ? 1 : (c & 0xE0) == 0xC0 ? 2 : (c & 0xF0) == 0xE0 ? 3 : (c & 0xF8) == 0xF0 ? 4 : 1; }
}  // namespace

void RtlTextProcessor::prepare(std::string_view text) {
    source_.assign(text);
    tags_.clear();
    styles_.clear();
    changed_ = false;
    has_odd_levels_ = false;
    parse_units();
    apply_digits();
    if (options.shape) shape_units();
    move_tags_off_deleted_units();
    build_shaped_text();
    resolve_levels();
    compute_break_opportunities();
}

std::string RtlTextProcessor::build(RtlLayout layout, std::span<const int> line_starts) {
    if (layout == RtlLayout::Logical) return shaped_;
    if (!has_odd_levels_ && !changed_) return source_;
    collect_line_breaks(line_starts);
    builder_.clear();
    int line_start = 0;
    std::size_t break_index = 0;
    for (int u = 0; u <= unit_count_; ++u) {
        const bool at_end = u == unit_count_;
        const bool is_break = !at_end && is_paragraph_break(u);
        const bool wraps = !at_end && !is_break && break_index < line_breaks_.size() && line_breaks_[break_index] == u && u > line_start;
        if (wraps) {
            emit_line(line_start, u, layout, false, true);
            builder_.push_back('\n');
            line_start = u;
            ++break_index;
        }
        while (break_index < line_breaks_.size() && line_breaks_[break_index] <= u) ++break_index;
        if (is_break || at_end) {
            emit_line(line_start, u, layout, at_end, false);
            if (is_break) builder_.push_back('\n');
            line_start = u + 1;
        }
    }
    return builder_;
}

void RtlTextProcessor::break_lines(float max_width, const std::function<float(std::string_view)>& measure, std::vector<int>& line_starts) {
    if (!measure || max_width <= 0.0f || std::isinf(max_width) || std::isnan(max_width)) return;
    int paragraph_start = 0;
    for (int u = 0; u <= unit_count_; ++u) {
        if (u < unit_count_ && !is_paragraph_break(u)) continue;
        break_paragraph(paragraph_start, u, max_width, measure, line_starts);
        paragraph_start = u + 1;
    }
}

void RtlTextProcessor::break_paragraph(int start, int end, float max_width, const std::function<float(std::string_view)>& measure, std::vector<int>& line_starts) {
    int line_start = start;
    while (line_start < end) {
        if (measure_units(line_start, end, measure) <= max_width) return;
        int fit = -1;
        for (int u = line_start + 1; u < end; ++u) {
            if (deleted_[static_cast<std::size_t>(u)] || !is_break_opportunity_before(u)) continue;
            if (measure_units(line_start, u, measure) <= max_width) fit = u; else break;
        }
        if (fit < 0) {
            fit = line_start + 1;
            for (int u = line_start + 2; u < end; ++u) {
                if (deleted_[static_cast<std::size_t>(u)]) continue;
                if (measure_units(line_start, u, measure) <= max_width) fit = u; else break;
            }
        }
        while (fit < end && deleted_[static_cast<std::size_t>(fit)]) ++fit;
        if (fit >= end) return;
        line_starts.push_back(shaped_start_[static_cast<std::size_t>(fit)]);
        line_start = fit;
    }
}

float RtlTextProcessor::measure_units(int from, int to, const std::function<float(std::string_view)>& measure) const {
    const int start_offset = shaped_start_[static_cast<std::size_t>(from)];
    int end_offset = to < unit_count_ ? shaped_start_[static_cast<std::size_t>(to)] : static_cast<int>(shaped_.size());
    int last = to - 1;
    while (last >= from && (deleted_[static_cast<std::size_t>(last)] || is_whitespace_unit(last))) --last;
    if (last < from) return 0.0f;
    end_offset = std::min(end_offset, shaped_start_[static_cast<std::size_t>(last)] + shaped_length_[static_cast<std::size_t>(last)]);
    std::string text = shaped_.substr(static_cast<std::size_t>(start_offset), static_cast<std::size_t>(end_offset - start_offset));
    const int style = style_of_[static_cast<std::size_t>(from)];
    if (style >= 0) {
        std::string prefix;
        for (int n = style; n >= 0; n = styles_[static_cast<std::size_t>(n)].parent) {
            const Tag& open = tags_[static_cast<std::size_t>(styles_[static_cast<std::size_t>(n)].tag)];
            if (open.position <= from) prefix.insert(0, source_.substr(static_cast<std::size_t>(open.start), static_cast<std::size_t>(open.length)));
        }
        text = prefix + text;
    }
    return measure(text);
}

void RtlTextProcessor::compute_break_opportunities() {
    break_before_.assign(static_cast<std::size_t>(unit_count_) + 1, 0);
    break_text_.clear();
    break_units_.clear();
    break_text_.reserve(static_cast<std::size_t>(unit_count_));
    break_units_.reserve(static_cast<std::size_t>(unit_count_));
    for (int u = 0; u < unit_count_; ++u) {
        const std::size_t i = static_cast<std::size_t>(u);
        if (deleted_[i]) continue;
        char32_t cp = code_points_[i];
        if (unit_kinds_[i] == UnitKind::Break) cp = '\n';
        else if (unit_kinds_[i] == UnitKind::Object && cp == 0xFFFC) cp = 'A';
        else if (!options.cjk_breaks) {
            const LineBreakClass c = line_break_properties(cp).line_break;
            if (c == LineBreakClass::ID || c == LineBreakClass::CJ || c == LineBreakClass::SA || c == LineBreakClass::H2 || c == LineBreakClass::H3 || c == LineBreakClass::JL || c == LineBreakClass::JV || c == LineBreakClass::JT) cp = 'A';
        }
        break_text_.push_back(cp);
        break_units_.push_back(u);
    }
    line_breaks(break_text_, options.line_break, break_kinds_, break_scratch_);
    for (std::size_t k = 1; k < break_units_.size(); ++k) if (break_kinds_[k] != BreakKind::None) break_before_[static_cast<std::size_t>(break_units_[k])] = 1;
}

bool RtlTextProcessor::is_whitespace_unit(int unit) const {
    const std::size_t u = static_cast<std::size_t>(unit);
    const char32_t cp = code_points_[u];
    return (unit_kinds_[u] == UnitKind::Space && cp != 0x00A0)
        || (unit_kinds_[u] == UnitKind::Char && (cp == ' ' || cp == '\t' || cp == 0x3000 || (cp >= 0x2000 && cp <= 0x200A) || cp == 0x205F));
}

bool RtlTextProcessor::is_paragraph_break(int unit) const { return unit_kinds_[static_cast<std::size_t>(unit)] == UnitKind::Break || classes_[static_cast<std::size_t>(unit)] == BidiClass::B; }

// ---- prepare --------------------------------------------------------

void RtlTextProcessor::parse_units() {
    const int length = static_cast<int>(source_.size());
    const std::size_t cap = static_cast<std::size_t>(length) + 1;
    code_points_.assign(cap, 0); unit_start_.assign(cap, 0); unit_length_.assign(cap, 0); unit_kinds_.assign(cap, UnitKind::Char);
    deleted_.assign(cap, false); shaped_start_.assign(cap, 0); shaped_length_.assign(cap, 0); style_of_.assign(cap, -1);
    classes_.assign(cap, BidiClass::L); levels_.assign(cap, 0); paragraph_levels_.assign(cap, 0);
    unit_count_ = 0;
    bool no_parse = false;
    for (int i = 0; i < length;) {
        const char c = source_[static_cast<std::size_t>(i)];
        int tag_length = 0;
        std::string name;
        bool closing = false;
        if (options.rich_text && c == '<' && try_read_tag(i, tag_length, name, closing)) {
            if (no_parse) {
                if (closing && name == "noparse") { add_tag(i, tag_length, TagKind::Attached); no_parse = false; i += tag_length; continue; }
            } else {
                if (!closing && name == "noparse") { add_tag(i, tag_length, TagKind::Attached); no_parse = true; }
                else if (!closing && (name == "sprite" || name == "quad")) add_unit(0xFFFC, i, tag_length, UnitKind::Object);
                else if (!closing && (name == "space" || name == "nbsp")) add_unit(name == "nbsp" ? 0x00A0 : ' ', i, tag_length, UnitKind::Space);
                else if (!closing && (name == "br" || name == "cr")) add_unit('\n', i, tag_length, UnitKind::Break);
                else if (!closing && (name == "zwj" || name == "zwsp" || name == "shy")) add_unit(name == "zwj" ? 0x200D : name == "zwsp" ? 0x200B : 0x00AD, i, tag_length, UnitKind::Object);
                else add_tag(i, tag_length, closing ? TagKind::Close : TagKind::Open);
                i += tag_length;
                continue;
            }
        }
        if (c == '\r' && i + 1 < length && source_[static_cast<std::size_t>(i) + 1] == '\n') { add_unit('\n', i, 2, UnitKind::Char); i += 2; continue; }
        const int len = std::min(utf8_length(static_cast<unsigned char>(c)), length - i);
        add_unit(utf8_first(std::string_view(source_).substr(static_cast<std::size_t>(i), static_cast<std::size_t>(len))), i, len, UnitKind::Char);
        i += len;
    }
    match_tags();
}

void RtlTextProcessor::add_unit(char32_t cp, int start, int length, UnitKind kind) {
    const std::size_t u = static_cast<std::size_t>(unit_count_);
    code_points_[u] = cp; unit_start_[u] = start; unit_length_[u] = length; unit_kinds_[u] = kind; deleted_[u] = false;
    classes_[u] = kind == UnitKind::Object ? (cp == 0xFFFC ? BidiClass::ON : bidi_class(cp))
        : kind == UnitKind::Space ? (cp == 0x00A0 ? BidiClass::CS : BidiClass::WS)
        : kind == UnitKind::Break ? BidiClass::B : bidi_class(cp);
    ++unit_count_;
}

void RtlTextProcessor::add_tag(int start, int length, TagKind kind) { tags_.push_back(Tag{unit_count_, start, length, kind, -1}); }

// "<name...>" / "</name>" / "<#rrggbb>": a tag of the rich text syntax.
bool RtlTextProcessor::try_read_tag(int start, int& length, std::string& name, bool& closing) const {
    length = 0; name.clear(); closing = false;
    const std::size_t end_pos = source_.find('>', static_cast<std::size_t>(start) + 1);
    if (end_pos == std::string::npos || static_cast<int>(end_pos) - start > 128) return false;
    const int end = static_cast<int>(end_pos);
    const std::size_t next = source_.find('<', static_cast<std::size_t>(start) + 1);
    if (next != std::string::npos && static_cast<int>(next) < end) return false;
    int p = start + 1;
    if (p < end && source_[static_cast<std::size_t>(p)] == '/') { closing = true; ++p; }
    if (p >= end) return false;
    if (source_[static_cast<std::size_t>(p)] == '#') name = "color";
    else {
        if (!is_ascii_letter(source_[static_cast<std::size_t>(p)])) return false;
        int name_end = p;
        while (name_end < end && (is_ascii_alnum(source_[static_cast<std::size_t>(name_end)]) || source_[static_cast<std::size_t>(name_end)] == '-' || source_[static_cast<std::size_t>(name_end)] == '_')) ++name_end;
        name = lower(source_.substr(static_cast<std::size_t>(p), static_cast<std::size_t>(name_end - p)));
    }
    length = end - start + 1;
    return true;
}

std::string RtlTextProcessor::tag_name(int tag) const {
    const Tag& t = tags_[static_cast<std::size_t>(tag)];
    int p = t.start + 1;
    if (source_[static_cast<std::size_t>(p)] == '/') ++p;
    if (source_[static_cast<std::size_t>(p)] == '#') return "color";
    int end = p;
    const int limit = t.start + t.length - 1;
    while (end < limit && (is_ascii_alnum(source_[static_cast<std::size_t>(end)]) || source_[static_cast<std::size_t>(end)] == '-' || source_[static_cast<std::size_t>(end)] == '_')) ++end;
    return lower(source_.substr(static_cast<std::size_t>(p), static_cast<std::size_t>(end - p)));
}

// Opening tags followed by a closing tag of the same name become pairs; the others attach to the next character.
void RtlTextProcessor::match_tags() {
    std::vector<int>& open = open_tags_;
    open.clear();
    for (int i = 0; i < static_cast<int>(tags_.size()); ++i) {
        Tag& tag = tags_[static_cast<std::size_t>(i)];
        if (tag.kind == TagKind::Open) open.push_back(i);
        else if (tag.kind == TagKind::Close) {
            const std::string name = tag_name(i);
            bool matched = false;
            for (int j = static_cast<int>(open.size()) - 1; j >= 0; --j) {
                if (tag_name(open[static_cast<std::size_t>(j)]) != name) continue;
                tags_[static_cast<std::size_t>(open[static_cast<std::size_t>(j)])].match = i;
                tag.match = open[static_cast<std::size_t>(j)];
                open.erase(open.begin() + j);
                matched = true;
                break;
            }
            if (!matched) tag.kind = TagKind::Attached;
        }
    }
    for (const int index : open) tags_[static_cast<std::size_t>(index)].kind = TagKind::Attached;
    // Style of every unit: the chain of open pairs around it.
    styles_.clear();
    int current = -1;
    std::size_t tag_index = 0;
    for (int u = 0; u <= unit_count_; ++u) {
        while (tag_index < tags_.size() && tags_[tag_index].position == u) {
            const Tag& tag = tags_[tag_index];
            if (tag.kind == TagKind::Open) { styles_.push_back(StyleNode{static_cast<int>(tag_index), current, current < 0 ? 1 : styles_[static_cast<std::size_t>(current)].depth + 1}); current = static_cast<int>(styles_.size()) - 1; }
            else if (tag.kind == TagKind::Close) current = remove_from_chain(current, tag.match);
            ++tag_index;
        }
        if (u < unit_count_) style_of_[static_cast<std::size_t>(u)] = current;
    }
}

// Removes the pair opened by tag from the chain ending at node (tags may close out of order); returns the new end.
int RtlTextProcessor::remove_from_chain(int node, int open_tag) {
    std::vector<int>& chain = chain_;
    chain.clear();
    for (int n = node; n >= 0; n = styles_[static_cast<std::size_t>(n)].parent) chain.push_back(styles_[static_cast<std::size_t>(n)].tag);
    if (std::find(chain.begin(), chain.end(), open_tag) == chain.end()) return node;
    int rebuilt = -1;
    for (int i = static_cast<int>(chain.size()) - 1; i >= 0; --i) {
        if (chain[static_cast<std::size_t>(i)] == open_tag) continue;
        styles_.push_back(StyleNode{chain[static_cast<std::size_t>(i)], rebuilt, rebuilt < 0 ? 1 : styles_[static_cast<std::size_t>(rebuilt)].depth + 1});
        rebuilt = static_cast<int>(styles_.size()) - 1;
    }
    return rebuilt;
}

void RtlTextProcessor::apply_digits() {
    if (options.digits == RtlDigits::Keep) return;
    const char32_t zero = options.digits == RtlDigits::ArabicIndic ? 0x0660 : 0x06F0;
    for (int u = 0; u < unit_count_; ++u) {
        const std::size_t i = static_cast<std::size_t>(u);
        const char32_t cp = code_points_[i];
        if (unit_kinds_[i] == UnitKind::Char && cp >= '0' && cp <= '9') { code_points_[i] = zero + (cp - '0'); classes_[i] = bidi_class(code_points_[i]); changed_ = true; }
    }
}

void RtlTextProcessor::shape_units() {
    shape_joining_.clear();
    bool any = false;
    for (int u = 0; u < unit_count_; ++u) {
        const std::size_t i = static_cast<std::size_t>(u);
        if (classes_[i] == BidiClass::AL || (options.strip_diacritics && is_arabic_diacritic(code_points_[i]))) { any = true; break; }
    }
    if (!any) return;
    const std::size_t n = static_cast<std::size_t>(unit_count_);
    std::vector<char32_t>& before = shape_before_;
    before.assign(code_points_.begin(), code_points_.begin() + static_cast<std::ptrdiff_t>(n));
    if (shape_deleted_size_ < n || shape_deleted_ == nullptr) { shape_deleted_.reset(new bool[n == 0 ? 1 : n]()); shape_deleted_size_ = n == 0 ? 1 : n; }
    bool* del = shape_deleted_.get();
    for (std::size_t i = 0; i < n; ++i) del[i] = deleted_[i];
    shape_arabic(std::span<char32_t>(code_points_.data(), n), std::span<bool>(del, n), options.strip_diacritics, shape_types_, shape_forms_, options.font_forms ? &shape_joining_ : nullptr);
    for (std::size_t i = 0; i < n; ++i) { deleted_[i] = del[i]; if (deleted_[i] || code_points_[i] != before[i]) changed_ = true; }
}

void RtlTextProcessor::move_tags_off_deleted_units() {
    for (Tag& tag : tags_) {
        int position = tag.position;
        while (position < unit_count_ && deleted_[static_cast<std::size_t>(position)]) ++position;
        tag.position = position;
    }
}

void RtlTextProcessor::build_shaped_text() {
    builder_.clear();
    std::size_t tag_index = 0;
    for (int u = 0; u <= unit_count_; ++u) {
        while (tag_index < tags_.size() && tags_[tag_index].position == u) { const Tag& tag = tags_[tag_index++]; builder_.append(source_, static_cast<std::size_t>(tag.start), static_cast<std::size_t>(tag.length)); }
        if (u == unit_count_) break;
        const std::size_t i = static_cast<std::size_t>(u);
        shaped_start_[i] = static_cast<int>(builder_.size());
        if (deleted_[i]) { shaped_length_[i] = 0; continue; }
        if (unit_kinds_[i] == UnitKind::Char) {
            if (code_points_[i] == '\n' && unit_length_[i] == 2) builder_ += "\r\n";
            else utf8_append(builder_, code_points_[i]);
        } else {
            builder_.append(source_, static_cast<std::size_t>(unit_start_[i]), static_cast<std::size_t>(unit_length_[i]));
        }
        shaped_length_[i] = static_cast<int>(builder_.size()) - shaped_start_[i];
    }
    shaped_ = changed_ ? builder_ : source_;
}

void RtlTextProcessor::resolve_levels() {
    const std::size_t cap = static_cast<std::size_t>(unit_count_) + 1;
    paragraph_units_.assign(cap, 0); paragraph_code_points_.assign(cap, 0); paragraph_classes_.assign(cap, BidiClass::L);
    const int forced = options.direction == TextDirection::LeftToRight ? 0 : options.direction == TextDirection::RightToLeft ? 1 : -1;
    int start = 0;
    for (int u = 0; u <= unit_count_; ++u) {
        if (u < unit_count_ && !is_paragraph_break(u)) continue;
        const int end = u < unit_count_ ? u + 1 : u;
        int n = 0;
        for (int k = start; k < end; ++k) {
            const std::size_t ki = static_cast<std::size_t>(k);
            if (deleted_[ki]) continue;
            paragraph_units_[static_cast<std::size_t>(n)] = k;
            paragraph_code_points_[static_cast<std::size_t>(n)] = code_points_[ki];
            paragraph_classes_[static_cast<std::size_t>(n)] = classes_[ki];
            ++n;
        }
        if (n > 0) {
            resolver_.resolve(std::span<const char32_t>(paragraph_code_points_.data(), static_cast<std::size_t>(n)), std::span<const BidiClass>(paragraph_classes_.data(), static_cast<std::size_t>(n)), forced);
            const std::span<const std::uint8_t> resolved = resolver_.levels();
            for (int k = 0; k < n; ++k) {
                const std::size_t unit = static_cast<std::size_t>(paragraph_units_[static_cast<std::size_t>(k)]);
                levels_[unit] = resolved[static_cast<std::size_t>(k)];
                paragraph_levels_[unit] = resolver_.paragraph_level();
                if ((resolved[static_cast<std::size_t>(k)] & 1) != 0) has_odd_levels_ = true;
            }
            if ((resolver_.paragraph_level() & 1) != 0) has_odd_levels_ = true;
        }
        for (int k = start; k < end; ++k) if (deleted_[static_cast<std::size_t>(k)]) paragraph_levels_[static_cast<std::size_t>(k)] = static_cast<std::uint8_t>(std::max(0, forced));
        start = end;
    }
}

// ---- build ----------------------------------------------------------

void RtlTextProcessor::collect_line_breaks(std::span<const int> line_starts) {
    line_breaks_.clear();
    if (!line_starts.empty()) {
        for (const int offset : line_starts) { const int unit = unit_at_shaped_offset(offset); if (unit > 0 && unit < unit_count_) line_breaks_.push_back(unit); }
        std::sort(line_breaks_.begin(), line_breaks_.end());
        return;
    }
    if (options.max_line_length <= 0) return;
    int paragraph_start = 0;
    for (int u = 0; u <= unit_count_; ++u) {
        if (u < unit_count_ && !is_paragraph_break(u)) continue;
        wrap_by_length(paragraph_start, u, options.max_line_length);
        paragraph_start = u + 1;
    }
}

void RtlTextProcessor::wrap_by_length(int start, int end, int max_length) {
    int line_start = start;
    while (true) {
        int visible = 0, last_break = -1, u = line_start;
        for (; u < end; ++u) {
            if (deleted_[static_cast<std::size_t>(u)]) continue;
            if (u > line_start && is_break_opportunity_before(u)) last_break = u;
            if (!is_whitespace_unit(u)) ++visible;
            if (visible > max_length) break;
        }
        if (u >= end) return;
        const int at = last_break > line_start ? last_break : u;
        line_breaks_.push_back(at);
        line_start = at;
    }
}

int RtlTextProcessor::unit_at_shaped_offset(int offset) const {
    int lo = 0, hi = unit_count_;
    while (lo < hi) { const int mid = (lo + hi) / 2; if (shaped_start_[static_cast<std::size_t>(mid)] < offset) lo = mid + 1; else hi = mid; }
    return lo;
}

void RtlTextProcessor::visual_order(int start, int end, bool wrapped, std::vector<int>& line_units, std::vector<std::uint8_t>& line_levels, std::vector<int>& order) {
    line_units.clear();
    line_levels.clear();
    line_classes_.clear();
    const std::size_t span = static_cast<std::size_t>(std::max(0, end - start));
    line_units.reserve(span);
    line_levels.reserve(span);
    line_classes_.reserve(span);
    std::uint8_t paragraph_level = 0;
    for (int u = start; u < end; ++u) {
        const std::size_t i = static_cast<std::size_t>(u);
        if (deleted_[i]) continue;
        line_units.push_back(u);
        line_levels.push_back(levels_[i]);
        line_classes_.push_back(classes_[i]);
        paragraph_level = paragraph_levels_[i];
    }
    if (line_units.empty() && start < unit_count_) paragraph_level = paragraph_levels_[static_cast<std::size_t>(std::min(start, unit_count_ - 1))];
    int n = static_cast<int>(line_units.size());
    if (wrapped) while (n > 0 && is_whitespace_unit(line_units[static_cast<std::size_t>(n - 1)])) --n;
    line_units.resize(static_cast<std::size_t>(n));
    line_levels.resize(static_cast<std::size_t>(n));
    // L1.
    bool trailing = true;
    for (int k = n - 1; k >= 0; --k) {
        const BidiClass type = line_classes_[static_cast<std::size_t>(k)];
        if (type == BidiClass::B || type == BidiClass::S) { line_levels[static_cast<std::size_t>(k)] = paragraph_level; trailing = true; }
        else if (trailing && (type == BidiClass::WS || type == BidiClass::LRI || type == BidiClass::RLI || type == BidiClass::FSI || type == BidiClass::PDI || BidiResolver::is_removed(type))) line_levels[static_cast<std::size_t>(k)] = paragraph_level;
        else trailing = false;
    }
    // L2, L3.
    order.assign(static_cast<std::size_t>(n), 0);
    BidiResolver::reorder(line_levels.data(), n, order.data());
    for (int k = 0; k < n; ++k) {
        const int unit = line_units[static_cast<std::size_t>(order[static_cast<std::size_t>(k)])];
        if (classes_[static_cast<std::size_t>(unit)] != BidiClass::NSM || (line_levels[static_cast<std::size_t>(order[static_cast<std::size_t>(k)])] & 1) == 0) continue;
        int end2 = k;
        while (end2 < n && classes_[static_cast<std::size_t>(line_units[static_cast<std::size_t>(order[static_cast<std::size_t>(end2)])])] == BidiClass::NSM && (line_levels[static_cast<std::size_t>(order[static_cast<std::size_t>(end2)])] & 1) != 0) ++end2;
        if (end2 < n && (line_levels[static_cast<std::size_t>(order[static_cast<std::size_t>(end2)])] & 1) != 0) {
            const int base_index = order[static_cast<std::size_t>(end2)];
            for (int m = end2; m > k; --m) order[static_cast<std::size_t>(m)] = order[static_cast<std::size_t>(m - 1)];
            order[static_cast<std::size_t>(k)] = base_index;
            k = end2;
        } else {
            k = end2 - 1;
        }
    }
}

// wrapped: the line ends at a wrap point; its trailing spaces are dropped.
void RtlTextProcessor::emit_line(int start, int end, RtlLayout layout, bool last_line, bool wrapped) {
    visual_order(start, end, wrapped, line_units_, line_levels_, order_);
    const int n = static_cast<int>(line_units_.size());
    open_path_.clear();
    const bool reverse = layout == RtlLayout::RightToLeft;
    for (int i = 0; i < n; ++i) {
        const int k = order_[static_cast<std::size_t>(reverse ? n - 1 - i : i)];
        const int unit = line_units_[static_cast<std::size_t>(k)];
        switch_style(style_of_[static_cast<std::size_t>(unit)]);
        emit_attached_tags(unit);
        emit_unit(unit, line_levels_[static_cast<std::size_t>(k)]);
    }
    if (end >= unit_count_ || last_line) emit_attached_tags(unit_count_);
    else if (end < unit_count_ && is_paragraph_break(end)) emit_attached_tags(end);
    switch_style(-1);
}

void RtlTextProcessor::emit_attached_tags(int unit) {
    for (const Tag& tag : tags_) if (tag.position == unit && tag.kind == TagKind::Attached) builder_.append(source_, static_cast<std::size_t>(tag.start), static_cast<std::size_t>(tag.length));
}

void RtlTextProcessor::emit_unit(int unit, std::uint8_t level) {
    const std::size_t i = static_cast<std::size_t>(unit);
    char32_t cp = code_points_[i];
    switch (unit_kinds_[i]) {
        case UnitKind::Char:
            if (is_directional_formatting(cp) || cp == '\n' || classes_[i] == BidiClass::B) return;
            if ((level & 1) != 0) cp = mirror(cp);
            utf8_append(builder_, cp);
            return;
        case UnitKind::Break: return;
        default: builder_.append(source_, static_cast<std::size_t>(unit_start_[i]), static_cast<std::size_t>(unit_length_[i])); return;
    }
}

// Closes open styles the next character does not share and opens the missing ones, so spans stay balanced.
void RtlTextProcessor::switch_style(int node) {
    wanted_path_.clear();
    for (int n = node; n >= 0; n = styles_[static_cast<std::size_t>(n)].parent) wanted_path_.push_back(styles_[static_cast<std::size_t>(n)].tag);
    std::reverse(wanted_path_.begin(), wanted_path_.end());
    std::size_t common = 0;
    while (common < open_path_.size() && common < wanted_path_.size() && open_path_[common] == wanted_path_[common]) ++common;
    for (std::size_t i = open_path_.size(); i-- > common;) { const Tag& close = tags_[static_cast<std::size_t>(tags_[static_cast<std::size_t>(open_path_[i])].match)]; builder_.append(source_, static_cast<std::size_t>(close.start), static_cast<std::size_t>(close.length)); }
    open_path_.resize(common);
    for (std::size_t i = common; i < wanted_path_.size(); ++i) { const Tag& open = tags_[static_cast<std::size_t>(wanted_path_[i])]; builder_.append(source_, static_cast<std::size_t>(open.start), static_cast<std::size_t>(open.length)); open_path_.push_back(wanted_path_[i]); }
}

namespace {
template <class T> std::size_t held(const std::vector<T>& v) noexcept { return v.capacity() * sizeof(T); }
std::size_t held(const std::vector<bool>& v) noexcept { return v.capacity() / 8; }
template <class T> void cap(std::vector<T>& v, std::size_t limit) {
    if (v.capacity() <= limit) return;
    std::vector<T> kept;
    kept.reserve(limit);
    v.swap(kept);
}
void cap(std::string& s, std::size_t limit) {
    if (s.capacity() <= limit) return;
    std::string kept;
    kept.reserve(limit);
    s.swap(kept);
}
}  // namespace

std::size_t RtlTextProcessor::bytes() const noexcept {
    return source_.capacity() + shaped_.capacity() + builder_.capacity() + held(code_points_) + held(unit_start_) + held(unit_length_) + held(shaped_start_) + held(shaped_length_) +
           held(style_of_) + held(unit_kinds_) + held(deleted_) + held(classes_) + held(levels_) + held(paragraph_levels_) + held(tags_) + held(styles_) + resolver_.bytes() +
           held(paragraph_units_) + held(paragraph_code_points_) + held(paragraph_classes_) + held(line_units_) + held(order_) + held(line_breaks_) + held(open_path_) +
           held(wanted_path_) + held(line_levels_) + held(line_classes_) + held(break_before_) + held(break_text_) + held(break_units_) + held(break_kinds_) +
           break_scratch_.bytes() + held(open_tags_) + held(chain_) + held(shape_before_) + held(shape_types_) + held(shape_forms_) + held(shape_joining_) + shape_deleted_size_;
}

void RtlTextProcessor::shrink_to(std::size_t code_points) noexcept {
    // the source's arrays are sized by its UTF-8 bytes, up to four a code point
    const std::size_t bytes_limit = code_points * 4 + 1, limit = code_points + 1;
    cap(source_, bytes_limit); cap(shaped_, bytes_limit); cap(builder_, bytes_limit);
    cap(code_points_, bytes_limit); cap(unit_start_, bytes_limit); cap(unit_length_, bytes_limit); cap(shaped_start_, bytes_limit); cap(shaped_length_, bytes_limit);
    cap(style_of_, bytes_limit); cap(unit_kinds_, bytes_limit); cap(deleted_, bytes_limit); cap(classes_, bytes_limit); cap(levels_, bytes_limit); cap(paragraph_levels_, bytes_limit);
    cap(tags_, limit); cap(styles_, limit); cap(paragraph_units_, limit); cap(paragraph_code_points_, limit); cap(paragraph_classes_, limit); cap(line_units_, limit);
    cap(order_, limit); cap(line_breaks_, limit); cap(open_path_, limit); cap(wanted_path_, limit); cap(line_levels_, limit); cap(line_classes_, limit);
    cap(break_before_, limit); cap(break_text_, limit); cap(break_units_, limit); cap(break_kinds_, limit); cap(open_tags_, limit); cap(chain_, limit); cap(shape_before_, limit); cap(shape_types_, limit); cap(shape_forms_, limit); cap(shape_joining_, limit);
    if (shape_deleted_size_ > limit) { shape_deleted_.reset(); shape_deleted_size_ = 0; }
    resolver_.shrink_to(code_points);
    break_scratch_.shrink_to(code_points);
}

namespace {
constinit thread_local RtlTextProcessor* t_shared = nullptr;
RtlTextProcessor& shared() { if (t_shared == nullptr) { static thread_local RtlTextProcessor instance; t_shared = &instance; } return *t_shared; }
}  // namespace

std::string rtl_to_visual(std::string_view text, const RtlOptions& options) { RtlTextProcessor& p = shared(); p.options = options; p.prepare(text); return p.build(RtlLayout::LeftToRight); }
std::string rtl_to_right_to_left(std::string_view text, const RtlOptions& options) { RtlTextProcessor& p = shared(); p.options = options; p.prepare(text); return p.build(RtlLayout::RightToLeft); }
std::string rtl_shape(std::string_view text, const RtlOptions& options) { RtlTextProcessor& p = shared(); p.options = options; p.prepare(text); return p.shaped_text(); }

bool contains_right_to_left(std::string_view text) {
    std::vector<char32_t> cps;
    utf8_decode(text, cps);
    for (const char32_t cp : cps) {
        const BidiClass c = bidi_class(cp);
        if (c == BidiClass::R || c == BidiClass::AL || c == BidiClass::AN || c == BidiClass::RLE || c == BidiClass::RLO || c == BidiClass::RLI) return true;
    }
    return false;
}

}  // namespace jage::text
