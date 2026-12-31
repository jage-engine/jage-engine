// OpenType layout, own code: GDEF, GSUB (ligatures, contextual alternates, composition) and GPOS (kerning, mark attachment).
#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <string>

#include "font_internal.hpp"
#include "jage/assets/font.hpp"
#include "jage/core/diagnostics.hpp"

namespace jage::assets {
namespace detail {

int coverage_index(const Reader& c, std::uint16_t glyph) noexcept {
    const std::uint16_t format = c.u16(0), count = c.u16(2);
    if (format == 1) {
        std::size_t lo = 0, hi = count;
        while (lo < hi) {
            const std::size_t mid = (lo + hi) / 2;
            const std::uint16_t g = c.u16(4 + mid * 2);
            if (g == glyph) return static_cast<int>(mid);
            if (g < glyph) lo = mid + 1; else hi = mid;
        }
    } else if (format == 2) {
        std::size_t lo = 0, hi = count;
        while (lo < hi) {
            const std::size_t mid = (lo + hi) / 2;
            const std::size_t at = 4 + mid * 6;
            if (glyph < c.u16(at)) hi = mid;
            else if (glyph > c.u16(at + 2)) lo = mid + 1;
            else return static_cast<int>(c.u16(at + 4) + (glyph - c.u16(at)));
        }
    }
    return -1;
}

std::uint16_t class_of(const Reader& d, std::uint16_t glyph) noexcept {
    const std::uint16_t format = d.u16(0);
    if (format == 1) {
        const std::uint16_t start = d.u16(2), count = d.u16(4);
        return glyph >= start && glyph < start + count ? d.u16(6 + static_cast<std::size_t>(glyph - start) * 2) : 0;
    }
    if (format == 2) {
        const std::uint16_t count = d.u16(2);
        std::size_t lo = 0, hi = count;
        while (lo < hi) {
            const std::size_t mid = (lo + hi) / 2;
            const std::size_t at = 4 + mid * 6;
            if (glyph < d.u16(at)) hi = mid;
            else if (glyph > d.u16(at + 2)) lo = mid + 1;
            else return d.u16(at + 4);
        }
    }
    return 0;
}

namespace {
// Every subtable offset of a table sits in its own two bytes, so an honest table holds fewer entries than this.
constexpr std::size_t kMaxSubtables = 65536;

void parse_table(const Reader& file, std::uint32_t offset, std::uint32_t length, bool gpos, LayoutTable& out) {
    out = LayoutTable{};
    if (length < 10 || !file.has(offset, length)) return;
    const Reader t(file.p + offset, length);
    const std::uint32_t lookup_list = t.u16(8);
    const std::uint16_t count = t.u16(lookup_list);
    if (lookup_list >= length || std::size_t{count} * 2 + 2 > length - lookup_list) return;
    LayoutTable parsed;
    parsed.offset = offset;
    parsed.length = length;
    parsed.script_list = t.u16(4);
    parsed.feature_list = t.u16(6);
    const std::uint16_t extension_type = gpos ? 9 : 7;
    std::size_t entries = 0;
    for (std::uint16_t i = 0; i < count; ++i) {
        const std::uint32_t at = lookup_list + t.u16(lookup_list + 2u + i * 2u);
        LookupInfo info;
        if (!t.has(at, 6)) { parsed.lookups.push_back(std::move(info)); continue; }  // a lookup keeps its index, empty
        info.type = t.u16(at);
        info.flag = t.u16(at + 2);
        const std::uint16_t subs = t.u16(at + 4);
        if (!t.has(at + 6u, std::size_t{subs} * 2)) { parsed.lookups.push_back(std::move(info)); continue; }
        entries += subs;
        if (entries > kMaxSubtables) return;
        if ((info.flag & 0x10) != 0) info.mark_set = t.u16(at + 6u + subs * 2u);
        for (std::uint16_t s = 0; s < subs; ++s) {
            std::uint32_t sub = at + t.u16(at + 6u + s * 2u);
            std::uint16_t type = info.type;
            if (type == extension_type) { type = t.u16(sub + 2); sub += t.u32(sub + 4); }
            if (sub >= length) continue;
            info.subtables.push_back(sub);
            info.subtable_types.push_back(type);
        }
        if (info.type == extension_type && !info.subtable_types.empty()) info.type = info.subtable_types.front();
        parsed.lookups.push_back(std::move(info));
    }
    out = std::move(parsed);
}
}  // namespace

std::shared_ptr<const OtLayout> parse_layout(const Reader& file, std::uint32_t gdef_offset, std::uint32_t gdef_length, std::uint32_t gsub_offset, std::uint32_t gsub_length, std::uint32_t gpos_offset, std::uint32_t gpos_length) {
    auto layout = std::make_shared<OtLayout>();
    if (gdef_length >= 12 && file.has(gdef_offset, gdef_length)) {
        const Reader g(file.p + gdef_offset, gdef_length);
        layout->gdef_offset = gdef_offset;
        layout->gdef_length = gdef_length;
        layout->glyph_class_def = g.u16(4);
        layout->mark_attach_class_def = g.u16(10);
        if (g.u16(2) >= 2 && gdef_length >= 14) layout->mark_glyph_sets = g.u16(12);
        if (g.u16(0) == 1 && g.u16(2) >= 3 && gdef_length >= 18) layout->item_var_store = g.u32(14);
    }
    parse_table(file, gsub_offset, gsub_length, false, layout->gsub);
    parse_table(file, gpos_offset, gpos_length, true, layout->gpos);
    if (!layout->gsub.present() && !layout->gpos.present()) return nullptr;
    return layout;
}

}  // namespace detail

namespace {
using detail::LayoutTable;
using detail::LookupInfo;
using detail::OtLayout;
using detail::Reader;

constexpr std::uint32_t tag(const char (&s)[5]) { return static_cast<std::uint32_t>(static_cast<unsigned char>(s[0])) << 24 | static_cast<std::uint32_t>(static_cast<unsigned char>(s[1])) << 16 | static_cast<std::uint32_t>(static_cast<unsigned char>(s[2])) << 8 | static_cast<unsigned char>(s[3]); }
std::uint32_t tag_of(std::string_view s) {
    unsigned char b[4] = {' ', ' ', ' ', ' '};
    for (std::size_t i = 0; i < 4 && i < s.size(); ++i) b[i] = static_cast<unsigned char>(s[i]);
    return static_cast<std::uint32_t>(b[0]) << 24 | static_cast<std::uint32_t>(b[1]) << 16 | static_cast<std::uint32_t>(b[2]) << 8 | b[3];
}
// "Latn" and "latn" are both the OpenType tag 'latn'; Common and Inherited use the default script.
std::uint32_t script_tag(std::string_view s) {
    if (s.empty() || s == "Zyyy" || s == "Zinh" || s == "Zzzz" || s == "DFLT") return tag("DFLT");
    unsigned char b[4] = {' ', ' ', ' ', ' '};
    for (std::size_t i = 0; i < 4 && i < s.size(); ++i) { const char c = s[i]; b[i] = static_cast<unsigned char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c); }
    return static_cast<std::uint32_t>(b[0]) << 24 | static_cast<std::uint32_t>(b[1]) << 16 | static_cast<std::uint32_t>(b[2]) << 8 | b[3];
}

// The lookup indices read over all the features of a language system: a lookup index has 16 bits, so more is a feature named again and again.
constexpr std::size_t kMaxFeatureLookups = 65536;

// The lookup indices enabled by the features for a script and language, in lookup-list order; `indices` is working memory.
void select_lookups(const Reader& t, const LayoutTable& lt, const std::uint32_t* scripts, std::size_t script_count, std::uint32_t language, const std::uint32_t* features, std::size_t feature_count, std::vector<std::uint16_t>& indices, std::vector<std::uint16_t>& out) {
    out.clear();
    const Reader script_list = t.sub(lt.script_list);
    const std::uint16_t nscripts = script_list.u16(0);
    std::uint32_t script_offset = 0;
    for (std::size_t s = 0; s < script_count && script_offset == 0; ++s)
        for (std::uint16_t i = 0; i < nscripts; ++i) if (script_list.u16(2u + i * 6u) == (scripts[s] >> 16) && script_list.u16(4u + i * 6u) == (scripts[s] & 0xFFFF)) { script_offset = script_list.u16(6u + i * 6u); break; }
    if (script_offset == 0) return;
    const Reader script = script_list.sub(script_offset);
    std::uint32_t lang_offset = script.u16(0);
    if (language != 0) {
        const std::uint16_t nlangs = script.u16(2);
        for (std::uint16_t i = 0; i < nlangs; ++i) if (script.u16(4u + i * 6u) == (language >> 16) && script.u16(6u + i * 6u) == (language & 0xFFFF)) { lang_offset = script.u16(8u + i * 6u); break; }
    }
    if (lang_offset == 0) return;
    const Reader lang = script.sub(lang_offset);
    const Reader feature_list = t.sub(lt.feature_list);
    const std::uint16_t nfeatures = feature_list.u16(0);
    indices.clear();
    const std::uint16_t required = lang.u16(2);
    if (required != 0xFFFF) indices.push_back(required);
    const std::uint16_t nidx = lang.u16(4);
    for (std::uint16_t i = 0; i < nidx; ++i) indices.push_back(lang.u16(6u + i * 2u));
    std::size_t named = 0;
    for (const std::uint16_t fi : indices) {
        if (fi >= nfeatures || named >= kMaxFeatureLookups) continue;
        const std::uint32_t ftag = (static_cast<std::uint32_t>(feature_list.u16(2u + fi * 6u)) << 16) | feature_list.u16(4u + fi * 6u);
        bool wanted = fi == required;  // the required feature of a language system always applies
        for (std::size_t k = 0; k < feature_count; ++k) if (features[k] == ftag) wanted = true;
        if (!wanted) continue;
        const Reader feature = feature_list.sub(feature_list.u16(6u + fi * 6u));
        const std::uint16_t nl = feature.u16(2);
        for (std::uint16_t k = 0; k < nl && named < kMaxFeatureLookups; ++k, ++named) out.push_back(feature.u16(4u + k * 2u));
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
}

bool default_ignorable(char32_t c) noexcept {
    return c == 0x00AD || c == 0x034F || c == 0x061C || (c >= 0x115F && c <= 0x1160) || (c >= 0x17B4 && c <= 0x17B5) || (c >= 0x180B && c <= 0x180F) || (c >= 0x200B && c <= 0x200F) || (c >= 0x202A && c <= 0x202E) || (c >= 0x2060 && c <= 0x206F) || c == 0x3164 || (c >= 0xFE00 && c <= 0xFE0F) || c == 0xFEFF || c == 0xFFA0 || (c >= 0x1BCA0 && c <= 0x1BCA3) || (c >= 0x1D173 && c <= 0x1D17A) || (c >= 0xE0000 && c <= 0xE0FFF);
}

enum GlyphKlass : std::uint8_t { kNone = 0, kBase = 1, kLigature = 2, kMark = 3, kComponent = 4 };

struct GlyphInfo {
    std::uint16_t glyph = 0;
    std::uint32_t cluster = 0;
    std::uint8_t klass = kNone;
    std::uint16_t lig_id = 0;
    std::uint8_t lig_comp = 0;
    bool ignorable = false;
    std::uint8_t form = 0;  // ShapeOptions::joining
};
struct Placement {
    float advance = 0, x = 0, y = 0;
    int attach = -1;          // index of the glyph this mark is attached to
    float anchor_x = 0, anchor_y = 0;  // base anchor minus mark anchor
};

struct SequenceRecord { std::uint16_t index, lookup; };
struct Matched { std::vector<std::size_t> input; std::vector<SequenceRecord> records; };

// Nested context lookups go at most four deep, so a context match per depth never overwrites one still in use.
constexpr std::size_t kMatchDepths = 5;
struct ShapeWork {
    std::vector<GlyphInfo> glyphs;
    std::vector<Placement> place;
    std::array<Matched, kMatchDepths> matched;
    std::vector<GlyphInfo> repl, kept;
    std::vector<std::size_t> idx;
};

// The lookups a font applies for a script, language and option set (HarfBuzz's shape plan).
struct Plan {
    std::uint64_t serial = 0, used = 0;  // serial 0: an empty slot
    std::uint32_t script = 0, language = 0;
    std::uint8_t options = 0;
    bool kern = false;                   // the font has kern lookups for the script: the legacy kern table stays off
    std::vector<std::uint16_t> gsub, gpos;
    std::array<std::vector<std::uint16_t>, 4> forms;  // the isol, fina, medi and init lookups
    std::vector<std::uint16_t> compose;                // ccmp and locl, which come before the forms
};
constexpr std::size_t kPlans = 16;
struct PlanTable {
    std::array<Plan, kPlans> plans;
    std::vector<std::uint16_t> indices, kern;
    std::uint64_t clock = 0, built = 0;
};

class Shaper {
public:
    Shaper(const Reader& file, const OtLayout& layout, ShapeWork& work, std::span<const float> normalized, std::size_t& room) : glyphs(work.glyphs), place(work.place), layout_(layout), work_(work), normalized_(normalized), room_(room),
        gdef_(layout.gdef_length > 0 ? Reader(file.p + layout.gdef_offset, layout.gdef_length) : Reader()),
        gsub_(layout.gsub.present() ? Reader(file.p + layout.gsub.offset, layout.gsub.length) : Reader()),
        gpos_(layout.gpos.present() ? Reader(file.p + layout.gpos.offset, layout.gpos.length) : Reader()) {}

    std::vector<GlyphInfo>& glyphs;
    std::vector<Placement>& place;

    std::uint8_t klass_of(std::uint16_t g) const noexcept {
        if (layout_.glyph_class_def == 0) return kNone;
        return static_cast<std::uint8_t>(detail::class_of(gdef_.sub(layout_.glyph_class_def), g));
    }

    void run_gsub(std::span<const std::uint16_t> lookups) {
        for (const std::uint16_t li : lookups) {
            if (li >= layout_.gsub.lookups.size()) continue;
            const LookupInfo& lookup = layout_.gsub.lookups[li];
            if (lookup.type == 8) {
                for (std::size_t i = glyphs.size(); i-- > 0;) (void)apply_gsub(lookup, i);
                continue;
            }
            for (std::size_t i = 0; i < glyphs.size();) {
                if (skipped(glyphs[i], lookup)) { ++i; continue; }
                std::size_t next = 0;
                if (apply_gsub(lookup, i, &next)) i = std::max(next, i + 1); else ++i;
            }
        }
    }

    // The joining forms: each form's lookups on the glyphs that take that form, before any other substitution.
    void run_forms(const std::array<std::vector<std::uint16_t>, 4>& forms) {
        for (std::size_t f = 0; f < forms.size(); ++f) {
            for (const std::uint16_t li : forms[f]) {
                if (li >= layout_.gsub.lookups.size()) continue;
                const LookupInfo& lookup = layout_.gsub.lookups[li];
                for (std::size_t i = 0; i < glyphs.size();) {
                    if (glyphs[i].form != f + 1 || skipped(glyphs[i], lookup)) { ++i; continue; }
                    std::size_t next = 0;
                    if (apply_gsub(lookup, i, &next)) i = std::max(next, i + 1); else ++i;
                }
            }
        }
    }

    void run_gpos(std::span<const std::uint16_t> lookups) {
        for (const std::uint16_t li : lookups) {
            if (li >= layout_.gpos.lookups.size()) continue;
            const LookupInfo& lookup = layout_.gpos.lookups[li];
            for (std::size_t i = 0; i < glyphs.size();) {
                if (skipped(glyphs[i], lookup)) { ++i; continue; }
                std::size_t next = 0;
                if (apply_gpos(lookup, i, &next)) i = std::max(next, i + 1); else ++i;
            }
        }
    }

    // Marks sit at their anchors; bases come first in logical order, so one forward pass settles chains of marks.
    void propagate_attachments(bool right_to_left) {
        for (std::size_t i = 0; i < glyphs.size(); ++i) {
            Placement& p = place[i];
            if (p.attach < 0 || static_cast<std::size_t>(p.attach) >= i) continue;
            const std::size_t j = static_cast<std::size_t>(p.attach);
            float between = 0;
            if (!right_to_left) for (std::size_t k = j; k < i; ++k) between -= place[k].advance;
            else for (std::size_t k = j + 1; k <= i; ++k) between += place[k].advance;
            p.x = place[j].x + p.anchor_x + between;
            p.y = place[j].y + p.anchor_y;
        }
    }

private:
    const OtLayout& layout_;
    ShapeWork& work_;
    std::span<const float> normalized_;
    std::size_t& room_;  // the variation work this shaping call may still do
    Reader gdef_, gsub_, gpos_;
    int depth_ = 0;
    std::uint16_t ligature_counter_ = 0;

    [[nodiscard]] bool in_mark_set(std::uint16_t set, std::uint16_t g) const noexcept {
        if (layout_.mark_glyph_sets == 0) return false;
        const Reader sets = gdef_.sub(layout_.mark_glyph_sets);
        if (set >= sets.u16(2)) return false;
        return detail::coverage_index(sets.sub(sets.u32(4u + set * 4u)), g) >= 0;
    }
    [[nodiscard]] bool skipped(const GlyphInfo& g, const LookupInfo& lookup) const noexcept {
        const std::uint16_t flag = lookup.flag;
        if ((flag & 0x0E) == 0 && (flag & 0xFF00) == 0 && (flag & 0x10) == 0) return false;
        if (g.klass == kBase && (flag & 2) != 0) return true;
        if (g.klass == kLigature && (flag & 4) != 0) return true;
        if (g.klass == kMark) {
            if ((flag & 8) != 0) return true;
            if ((flag & 0x10) != 0 && !in_mark_set(lookup.mark_set, g.glyph)) return true;
            if ((flag & 0xFF00) != 0 && layout_.mark_attach_class_def != 0 && detail::class_of(gdef_.sub(layout_.mark_attach_class_def), g.glyph) != (flag >> 8)) return true;
        }
        return false;
    }
    [[nodiscard]] long next_index(std::size_t from, const LookupInfo& lookup) const noexcept {
        for (std::size_t i = from + 1; i < glyphs.size(); ++i) if (!skipped(glyphs[i], lookup)) return static_cast<long>(i);
        return -1;
    }
    [[nodiscard]] long previous_index(std::size_t from, const LookupInfo& lookup) const noexcept {
        for (std::size_t i = from; i-- > 0;) if (!skipped(glyphs[i], lookup)) return static_cast<long>(i);
        return -1;
    }

    // ---- context matching (GSUB 5 and 6, GPOS 7 and 8) -----------------------------------------------

    template <class Match> bool match_input(const LookupInfo& lookup, std::size_t start, std::size_t count, Match&& m, std::vector<std::size_t>& idx) const {
        idx.assign(1, start);
        for (std::size_t k = 1; k < count; ++k) {
            const long j = next_index(idx.back(), lookup);
            if (j < 0 || !m(k, glyphs[static_cast<std::size_t>(j)].glyph)) return false;
            idx.push_back(static_cast<std::size_t>(j));
        }
        return true;
    }
    template <class Match> bool match_backtrack(const LookupInfo& lookup, std::size_t start, std::size_t count, Match&& m) const {
        std::size_t at = start;
        for (std::size_t k = 0; k < count; ++k) {
            const long j = previous_index(at, lookup);
            if (j < 0 || !m(k, glyphs[static_cast<std::size_t>(j)].glyph)) return false;
            at = static_cast<std::size_t>(j);
        }
        return true;
    }
    template <class Match> bool match_lookahead(const LookupInfo& lookup, std::size_t last, std::size_t count, Match&& m) const {
        std::size_t at = last;
        for (std::size_t k = 0; k < count; ++k) {
            const long j = next_index(at, lookup);
            if (j < 0 || !m(k, glyphs[static_cast<std::size_t>(j)].glyph)) return false;
            at = static_cast<std::size_t>(j);
        }
        return true;
    }
    static void read_records(const Reader& r, std::size_t at, std::uint16_t count, Matched& out) {
        out.records.clear();
        for (std::uint16_t i = 0; i < count; ++i) out.records.push_back(SequenceRecord{r.u16(at + i * 4u), r.u16(at + i * 4u + 2u)});
    }

    // Returns true and fills `out` when the sequence context subtable (format 1, 2, 3) matches at `pos`.
    bool match_sequence_context(const LookupInfo& lookup, const Reader& s, std::size_t pos, Matched& out) const {
        const std::uint16_t format = s.u16(0);
        const std::uint16_t g = glyphs[pos].glyph;
        if (format == 1) {
            const int ci = detail::coverage_index(s.sub(s.u16(2)), g);
            if (ci < 0 || ci >= s.u16(4)) return false;
            const Reader set = s.sub(s.u16(6u + static_cast<std::size_t>(ci) * 2u));
            const std::uint16_t rules = set.u16(0);
            for (std::uint16_t r = 0; r < rules; ++r) {
                const Reader rule = set.sub(set.u16(2u + r * 2u));
                const std::uint16_t input = rule.u16(0), substs = rule.u16(2);
                if (input == 0 || !match_input(lookup, pos, input, [&](std::size_t k, std::uint16_t glyph) { return rule.u16(4u + (k - 1) * 2u) == glyph; }, out.input)) continue;
                read_records(rule, 4u + (input - 1u) * 2u, substs, out);
                return true;
            }
            return false;
        }
        if (format == 2) {
            if (detail::coverage_index(s.sub(s.u16(2)), g) < 0) return false;
            const Reader classes = s.sub(s.u16(4));
            const std::uint16_t sets = s.u16(6);
            const std::uint16_t cls = detail::class_of(classes, g);
            if (cls >= sets || s.u16(8u + cls * 2u) == 0) return false;
            const Reader set = s.sub(s.u16(8u + cls * 2u));
            const std::uint16_t rules = set.u16(0);
            for (std::uint16_t r = 0; r < rules; ++r) {
                const Reader rule = set.sub(set.u16(2u + r * 2u));
                const std::uint16_t input = rule.u16(0), substs = rule.u16(2);
                if (input == 0 || !match_input(lookup, pos, input, [&](std::size_t k, std::uint16_t glyph) { return rule.u16(4u + (k - 1) * 2u) == detail::class_of(classes, glyph); }, out.input)) continue;
                read_records(rule, 4u + (input - 1u) * 2u, substs, out);
                return true;
            }
            return false;
        }
        if (format == 3) {
            const std::uint16_t input = s.u16(2), substs = s.u16(4);
            if (input == 0 || detail::coverage_index(s.sub(s.u16(6)), g) < 0) return false;
            if (!match_input(lookup, pos, input, [&](std::size_t k, std::uint16_t glyph) { return detail::coverage_index(s.sub(s.u16(6u + k * 2u)), glyph) >= 0; }, out.input)) return false;
            read_records(s, 6u + input * 2u, substs, out);
            return true;
        }
        return false;
    }

    bool match_chain_context(const LookupInfo& lookup, const Reader& s, std::size_t pos, Matched& out) const {
        const std::uint16_t format = s.u16(0);
        const std::uint16_t g = glyphs[pos].glyph;
        if (format == 1) {
            const int ci = detail::coverage_index(s.sub(s.u16(2)), g);
            if (ci < 0 || ci >= s.u16(4)) return false;
            const Reader set = s.sub(s.u16(6u + static_cast<std::size_t>(ci) * 2u));
            const std::uint16_t rules = set.u16(0);
            for (std::uint16_t r = 0; r < rules; ++r) {
                const Reader rule = set.sub(set.u16(2u + r * 2u));
                std::size_t at = 0;
                const std::uint16_t back = rule.u16(at); const std::size_t back_at = at + 2; at = back_at + back * 2u;
                const std::uint16_t input = rule.u16(at); const std::size_t input_at = at + 2; at = input_at + (input > 0 ? (input - 1u) * 2u : 0u);
                const std::uint16_t ahead = rule.u16(at); const std::size_t ahead_at = at + 2; at = ahead_at + ahead * 2u;
                const std::uint16_t substs = rule.u16(at);
                if (input == 0 || !match_input(lookup, pos, input, [&](std::size_t k, std::uint16_t glyph) { return rule.u16(input_at + (k - 1) * 2u) == glyph; }, out.input)) continue;
                if (!match_backtrack(lookup, pos, back, [&](std::size_t k, std::uint16_t glyph) { return rule.u16(back_at + k * 2u) == glyph; })) continue;
                if (!match_lookahead(lookup, out.input.back(), ahead, [&](std::size_t k, std::uint16_t glyph) { return rule.u16(ahead_at + k * 2u) == glyph; })) continue;
                read_records(rule, at + 2, substs, out);
                return true;
            }
            return false;
        }
        if (format == 2) {
            if (detail::coverage_index(s.sub(s.u16(2)), g) < 0) return false;
            const Reader back_classes = s.sub(s.u16(4)), input_classes = s.sub(s.u16(6)), ahead_classes = s.sub(s.u16(8));
            const std::uint16_t sets = s.u16(10);
            const std::uint16_t cls = detail::class_of(input_classes, g);
            if (cls >= sets || s.u16(12u + cls * 2u) == 0) return false;
            const Reader set = s.sub(s.u16(12u + cls * 2u));
            const std::uint16_t rules = set.u16(0);
            for (std::uint16_t r = 0; r < rules; ++r) {
                const Reader rule = set.sub(set.u16(2u + r * 2u));
                std::size_t at = 0;
                const std::uint16_t back = rule.u16(at); const std::size_t back_at = at + 2; at = back_at + back * 2u;
                const std::uint16_t input = rule.u16(at); const std::size_t input_at = at + 2; at = input_at + (input > 0 ? (input - 1u) * 2u : 0u);
                const std::uint16_t ahead = rule.u16(at); const std::size_t ahead_at = at + 2; at = ahead_at + ahead * 2u;
                const std::uint16_t substs = rule.u16(at);
                if (input == 0 || !match_input(lookup, pos, input, [&](std::size_t k, std::uint16_t glyph) { return rule.u16(input_at + (k - 1) * 2u) == detail::class_of(input_classes, glyph); }, out.input)) continue;
                if (!match_backtrack(lookup, pos, back, [&](std::size_t k, std::uint16_t glyph) { return rule.u16(back_at + k * 2u) == detail::class_of(back_classes, glyph); })) continue;
                if (!match_lookahead(lookup, out.input.back(), ahead, [&](std::size_t k, std::uint16_t glyph) { return rule.u16(ahead_at + k * 2u) == detail::class_of(ahead_classes, glyph); })) continue;
                read_records(rule, at + 2, substs, out);
                return true;
            }
            return false;
        }
        if (format == 3) {
            std::size_t at = 2;
            const std::uint16_t back = s.u16(at); const std::size_t back_at = at + 2; at = back_at + back * 2u;
            const std::uint16_t input = s.u16(at); const std::size_t input_at = at + 2; at = input_at + input * 2u;
            const std::uint16_t ahead = s.u16(at); const std::size_t ahead_at = at + 2; at = ahead_at + ahead * 2u;
            const std::uint16_t substs = s.u16(at);
            if (input == 0 || detail::coverage_index(s.sub(s.u16(input_at)), g) < 0) return false;
            if (!match_input(lookup, pos, input, [&](std::size_t k, std::uint16_t glyph) { return detail::coverage_index(s.sub(s.u16(input_at + k * 2u)), glyph) >= 0; }, out.input)) return false;
            if (!match_backtrack(lookup, pos, back, [&](std::size_t k, std::uint16_t glyph) { return detail::coverage_index(s.sub(s.u16(back_at + k * 2u)), glyph) >= 0; })) return false;
            if (!match_lookahead(lookup, out.input.back(), ahead, [&](std::size_t k, std::uint16_t glyph) { return detail::coverage_index(s.sub(s.u16(ahead_at + k * 2u)), glyph) >= 0; })) return false;
            read_records(s, at + 2, substs, out);
            return true;
        }
        return false;
    }

    // Applies the nested lookups of a matched context; returns where scanning goes on.
    std::size_t apply_records(bool gsub, const Matched& m, std::size_t pos) {
        const std::vector<std::size_t>& input = m.input;
        long shift = 0;
        std::size_t end = input.empty() ? pos + 1 : input.back() + 1;
        if (depth_ + 1 >= static_cast<int>(kMatchDepths)) return end;  // the deepest match buffer is the last of kMatchDepths
        ++depth_;
        for (const SequenceRecord& rec : m.records) {
            if (rec.index >= input.size()) continue;
            const long at_signed = static_cast<long>(input[rec.index]) + shift;
            if (at_signed < 0 || static_cast<std::size_t>(at_signed) >= glyphs.size()) continue;
            const std::size_t before = glyphs.size();
            const auto& lookups = gsub ? layout_.gsub.lookups : layout_.gpos.lookups;
            if (rec.lookup >= lookups.size()) continue;
            std::size_t next = 0;
            const bool ok = gsub ? apply_gsub(lookups[rec.lookup], static_cast<std::size_t>(at_signed), &next) : apply_gpos(lookups[rec.lookup], static_cast<std::size_t>(at_signed), &next);
            if (ok) { shift += static_cast<long>(glyphs.size()) - static_cast<long>(before); }
        }
        --depth_;
        const long final_end = static_cast<long>(end) + shift;
        return final_end > static_cast<long>(pos) ? static_cast<std::size_t>(final_end) : pos + 1;
    }

    // ---- GSUB ---------------------------------------------------------------------------------------------

    void replace_glyph(std::size_t i, std::uint16_t g) {
        glyphs[i].glyph = g;
        glyphs[i].klass = klass_of(g);
        glyphs[i].ignorable = false;
    }

    bool apply_gsub(const LookupInfo& lookup, std::size_t pos, std::size_t* next = nullptr) {
        if (pos >= glyphs.size()) return false;
        for (std::size_t si = 0; si < lookup.subtables.size(); ++si) {
            const Reader s = gsub_.sub(lookup.subtables[si]);
            const std::uint16_t type = lookup.subtable_types[si];
            const std::uint16_t g = glyphs[pos].glyph;
            switch (type) {
                case 1: {
                    const int ci = detail::coverage_index(s.sub(s.u16(2)), g);
                    if (ci < 0) break;
                    if (s.u16(0) == 1) replace_glyph(pos, static_cast<std::uint16_t>(g + s.s16(4)));
                    else { if (ci >= s.u16(4)) break; replace_glyph(pos, s.u16(6u + static_cast<std::size_t>(ci) * 2u)); }
                    if (next != nullptr) *next = pos + 1;
                    return true;
                }
                case 2: {
                    const int ci = detail::coverage_index(s.sub(s.u16(2)), g);
                    if (ci < 0 || ci >= s.u16(4)) break;
                    const Reader seq = s.sub(s.u16(6u + static_cast<std::size_t>(ci) * 2u));
                    const std::uint16_t count = seq.u16(0);
                    if (count == 0) break;
                    const GlyphInfo original = glyphs[pos];
                    std::vector<GlyphInfo>& repl = work_.repl;
                    repl.clear();
                    for (std::uint16_t k = 0; k < count; ++k) { GlyphInfo gi = original; gi.glyph = seq.u16(2u + k * 2u); gi.klass = klass_of(gi.glyph); gi.ignorable = false; repl.push_back(gi); }
                    glyphs.erase(glyphs.begin() + static_cast<std::ptrdiff_t>(pos));
                    glyphs.insert(glyphs.begin() + static_cast<std::ptrdiff_t>(pos), repl.begin(), repl.end());
                    if (next != nullptr) *next = pos + count;
                    return true;
                }
                case 3: {
                    const int ci = detail::coverage_index(s.sub(s.u16(2)), g);
                    if (ci < 0 || ci >= s.u16(4)) break;
                    const Reader set = s.sub(s.u16(6u + static_cast<std::size_t>(ci) * 2u));
                    if (set.u16(0) == 0) break;
                    replace_glyph(pos, set.u16(2));
                    if (next != nullptr) *next = pos + 1;
                    return true;
                }
                case 4: {
                    const int ci = detail::coverage_index(s.sub(s.u16(2)), g);
                    if (ci < 0 || ci >= s.u16(4)) break;
                    const Reader set = s.sub(s.u16(6u + static_cast<std::size_t>(ci) * 2u));
                    const std::uint16_t ligs = set.u16(0);
                    for (std::uint16_t l = 0; l < ligs; ++l) {
                        const Reader lig = set.sub(set.u16(2u + l * 2u));
                        const std::uint16_t out_glyph = lig.u16(0), components = lig.u16(2);
                        if (components == 0) continue;
                        std::vector<std::size_t>& idx = work_.idx;
                        if (!match_input(lookup, pos, components, [&](std::size_t k, std::uint16_t glyph) { return lig.u16(2u + k * 2u) == glyph; }, idx)) continue;
                        apply_ligature(pos, idx, out_glyph);
                        if (next != nullptr) *next = pos + 1;
                        return true;
                    }
                    break;
                }
                case 5: {
                    Matched& m = work_.matched[static_cast<std::size_t>(depth_)];
                    if (!match_sequence_context(lookup, s, pos, m)) break;
                    const std::size_t end = apply_records(true, m, pos);
                    if (next != nullptr) *next = end;
                    return true;
                }
                case 6: {
                    Matched& m = work_.matched[static_cast<std::size_t>(depth_)];
                    if (!match_chain_context(lookup, s, pos, m)) break;
                    const std::size_t end = apply_records(true, m, pos);
                    if (next != nullptr) *next = end;
                    return true;
                }
                case 8: {
                    if (s.u16(0) != 1) break;
                    const int ci = detail::coverage_index(s.sub(s.u16(2)), g);
                    if (ci < 0) break;
                    const std::uint16_t back = s.u16(4); const std::size_t back_at = 6;
                    const std::uint16_t ahead = s.u16(back_at + back * 2u); const std::size_t ahead_at = back_at + back * 2u + 2;
                    const std::size_t sub_at = ahead_at + ahead * 2u;
                    if (ci >= s.u16(sub_at)) break;
                    if (!match_backtrack(lookup, pos, back, [&](std::size_t k, std::uint16_t glyph) { return detail::coverage_index(s.sub(s.u16(back_at + k * 2u)), glyph) >= 0; })) break;
                    if (!match_lookahead(lookup, pos, ahead, [&](std::size_t k, std::uint16_t glyph) { return detail::coverage_index(s.sub(s.u16(ahead_at + k * 2u)), glyph) >= 0; })) break;
                    replace_glyph(pos, s.u16(sub_at + 2u + static_cast<std::size_t>(ci) * 2u));
                    return true;
                }
                default: break;
            }
        }
        return false;
    }

    void apply_ligature(std::size_t pos, const std::vector<std::size_t>& idx, std::uint16_t lig_glyph) {
        if (++ligature_counter_ == 0) ++ligature_counter_;
        const std::uint16_t id = ligature_counter_;
        GlyphInfo& first = glyphs[pos];
        first.glyph = lig_glyph;
        first.klass = kLigature;
        first.lig_id = id;
        first.ignorable = false;
        // marks between the components stay and attach to the component they followed
        std::vector<GlyphInfo>& kept = work_.kept;
        kept.clear();
        std::uint8_t component = 0;
        std::size_t k = 1;
        for (std::size_t i = pos + 1; i <= idx.back(); ++i) {
            if (k < idx.size() && idx[k] == i) { ++component; ++k; continue; }
            GlyphInfo m = glyphs[i];
            m.lig_id = id;
            m.lig_comp = static_cast<std::uint8_t>(component + 1);
            kept.push_back(m);
        }
        for (std::size_t i = idx.back() + 1; i < glyphs.size() && glyphs[i].klass == kMark; ++i) { glyphs[i].lig_id = id; glyphs[i].lig_comp = static_cast<std::uint8_t>(idx.size()); }
        glyphs.erase(glyphs.begin() + static_cast<std::ptrdiff_t>(pos + 1), glyphs.begin() + static_cast<std::ptrdiff_t>(idx.back() + 1));
        glyphs.insert(glyphs.begin() + static_cast<std::ptrdiff_t>(pos + 1), kept.begin(), kept.end());
    }

    // ---- GPOS ---------------------------------------------------------------------------------------------

    static std::size_t value_size(std::uint16_t format) noexcept { return static_cast<std::size_t>(std::popcount(static_cast<unsigned>(format & 0xFF))) * 2; }
    struct Value { float x = 0, y = 0, advance = 0; };
    float device_variation(const Reader& base, std::uint16_t offset) const noexcept {
        if (offset == 0 || normalized_.empty() || layout_.item_var_store == 0) return 0.0f;
        const Reader dev = base.sub(offset);
        if (dev.n < 6 || dev.u16(4) != 0x8000u) return 0.0f;
        return detail::eval_item_variation_store(gdef_.sub(layout_.item_var_store), dev.u16(0), dev.u16(2), normalized_, room_);
    }
    Value read_value(const Reader& subtable, const Reader& r, std::size_t at, std::uint16_t format) const noexcept {
        Value v;
        std::size_t o = at;
        if ((format & 0x01u) != 0) { v.x = r.s16(o); o += 2; }
        if ((format & 0x02u) != 0) { v.y = r.s16(o); o += 2; }
        if ((format & 0x04u) != 0) { v.advance = r.s16(o); o += 2; }
        if ((format & 0x08u) != 0) { o += 2; }
        if ((format & 0x10u) != 0) { v.x += device_variation(subtable, r.u16(o)); o += 2; }
        if ((format & 0x20u) != 0) { v.y += device_variation(subtable, r.u16(o)); o += 2; }
        if ((format & 0x40u) != 0) { v.advance += device_variation(subtable, r.u16(o)); o += 2; }
        return v;
    }
    void add_value(std::size_t i, const Value& v) { place[i].x += v.x; place[i].y += v.y; place[i].advance += v.advance; }

    struct Anchor { float x = 0, y = 0; bool ok = false; };
    Anchor read_anchor(const Reader& r) const noexcept {
        Anchor a;
        const std::uint16_t fmt = r.empty() ? 0 : r.u16(0);
        if (fmt == 0) return a;
        a.x = r.s16(2); a.y = r.s16(4); a.ok = true;
        if (fmt == 3 && r.n >= 10) {
            a.x += device_variation(r, r.u16(6));
            a.y += device_variation(r, r.u16(8));
        }
        return a;
    }

    bool apply_gpos(const LookupInfo& lookup, std::size_t pos, std::size_t* next = nullptr) {
        if (pos >= glyphs.size()) return false;
        for (std::size_t si = 0; si < lookup.subtables.size(); ++si) {
            const Reader s = gpos_.sub(lookup.subtables[si]);
            const std::uint16_t type = lookup.subtable_types[si];
            const std::uint16_t g = glyphs[pos].glyph;
            switch (type) {
                case 1: {
                    const int ci = detail::coverage_index(s.sub(s.u16(2)), g);
                    if (ci < 0) break;
                    const std::uint16_t format = s.u16(4);
                    if (s.u16(0) == 1) add_value(pos, read_value(s, s, 6, format));
                    else { if (ci >= s.u16(6)) break; add_value(pos, read_value(s, s, 8u + static_cast<std::size_t>(ci) * value_size(format), format)); }
                    if (next != nullptr) *next = pos + 1;
                    return true;
                }
                case 2: {
                    const int ci = detail::coverage_index(s.sub(s.u16(2)), g);
                    if (ci < 0) break;
                    const long j = next_index(pos, lookup);
                    if (j < 0) break;
                    const std::size_t second = static_cast<std::size_t>(j);
                    const std::uint16_t g2 = glyphs[second].glyph;
                    const std::uint16_t f1 = s.u16(4), f2 = s.u16(6);
                    const std::size_t v1 = value_size(f1), v2 = value_size(f2);
                    bool hit = false;
                    if (s.u16(0) == 1) {
                        if (ci >= s.u16(8)) break;
                        const Reader set = s.sub(s.u16(10u + static_cast<std::size_t>(ci) * 2u));
                        const std::uint16_t pairs = set.u16(0);
                        const std::size_t rec = 2 + v1 + v2;
                        for (std::uint16_t p = 0; p < pairs; ++p) {
                            const std::size_t at = 2u + p * rec;
                            if (set.u16(at) != g2) continue;
                            add_value(pos, read_value(s, set, at + 2, f1));
                            add_value(second, read_value(s, set, at + 2 + v1, f2));
                            hit = true;
                            break;
                        }
                    } else {
                        const std::uint16_t c1 = detail::class_of(s.sub(s.u16(8)), g), c2 = detail::class_of(s.sub(s.u16(10)), g2);
                        const std::uint16_t n1 = s.u16(12), n2 = s.u16(14);
                        if (c1 < n1 && c2 < n2) {
                            const std::size_t at = 16u + (static_cast<std::size_t>(c1) * n2 + c2) * (v1 + v2);
                            add_value(pos, read_value(s, s, at, f1));
                            add_value(second, read_value(s, s, at + v1, f2));
                            hit = true;
                        }
                    }
                    if (!hit) break;
                    if (next != nullptr) *next = f2 != 0 ? second + 1 : second;
                    return true;
                }
                case 4:
                case 6: {
                    // mark to base and mark to mark
                    if (glyphs[pos].klass != kMark) break;
                    const int mi = detail::coverage_index(s.sub(s.u16(2)), g);
                    if (mi < 0) break;
                    long b = -1;
                    for (std::size_t i = pos; i-- > 0;) {
                        if (type == 4) { if (glyphs[i].klass != kMark) { b = static_cast<long>(i); break; } }
                        else if (!skipped(glyphs[i], lookup)) { b = static_cast<long>(i); break; }
                    }
                    if (b < 0) break;
                    const std::size_t base = static_cast<std::size_t>(b);
                    if (type == 6 && glyphs[base].klass != kMark) break;
                    const int bi = detail::coverage_index(s.sub(s.u16(4)), glyphs[base].glyph);
                    if (bi < 0) break;
                    const std::uint16_t classes = s.u16(6);
                    const Reader marks = s.sub(s.u16(8)), bases = s.sub(s.u16(10));
                    if (mi >= marks.u16(0) || bi >= bases.u16(0)) break;
                    const std::uint16_t mark_class = marks.u16(2u + static_cast<std::size_t>(mi) * 4u);
                    if (mark_class >= classes) break;
                    const Anchor ma = read_anchor(marks.sub(marks.u16(4u + static_cast<std::size_t>(mi) * 4u)));
                    const Anchor ba = read_anchor(bases.sub(bases.u16(2u + (static_cast<std::size_t>(bi) * classes + mark_class) * 2u)));
                    if (!ma.ok || !ba.ok) break;
                    place[pos].attach = static_cast<int>(base);
                    place[pos].anchor_x = ba.x - ma.x;
                    place[pos].anchor_y = ba.y - ma.y;
                    if (next != nullptr) *next = pos + 1;
                    return true;
                }
                case 5: {
                    // mark to ligature
                    if (glyphs[pos].klass != kMark) break;
                    const int mi = detail::coverage_index(s.sub(s.u16(2)), g);
                    if (mi < 0) break;
                    long b = -1;
                    for (std::size_t i = pos; i-- > 0;) if (glyphs[i].klass != kMark) { b = static_cast<long>(i); break; }
                    if (b < 0) break;
                    const std::size_t base = static_cast<std::size_t>(b);
                    const int li = detail::coverage_index(s.sub(s.u16(4)), glyphs[base].glyph);
                    if (li < 0) break;
                    const std::uint16_t classes = s.u16(6);
                    const Reader marks = s.sub(s.u16(8)), ligs = s.sub(s.u16(10));
                    if (mi >= marks.u16(0) || li >= ligs.u16(0)) break;
                    const std::uint16_t mark_class = marks.u16(2u + static_cast<std::size_t>(mi) * 4u);
                    const Reader attach = ligs.sub(ligs.u16(2u + static_cast<std::size_t>(li) * 2u));
                    const std::uint16_t components = attach.u16(0);
                    if (mark_class >= classes || components == 0) break;
                    std::uint16_t comp = glyphs[pos].lig_comp > 0 ? static_cast<std::uint16_t>(glyphs[pos].lig_comp - 1) : static_cast<std::uint16_t>(components - 1);
                    if (comp >= components) comp = static_cast<std::uint16_t>(components - 1);
                    const Anchor ma = read_anchor(marks.sub(marks.u16(4u + static_cast<std::size_t>(mi) * 4u)));
                    const Anchor ba = read_anchor(attach.sub(attach.u16(2u + (static_cast<std::size_t>(comp) * classes + mark_class) * 2u)));
                    if (!ma.ok || !ba.ok) break;
                    place[pos].attach = static_cast<int>(base);
                    place[pos].anchor_x = ba.x - ma.x;
                    place[pos].anchor_y = ba.y - ma.y;
                    if (next != nullptr) *next = pos + 1;
                    return true;
                }
                case 7: {
                    Matched& m = work_.matched[static_cast<std::size_t>(depth_)];
                    if (!match_sequence_context(lookup, s, pos, m)) break;
                    const std::size_t end = apply_records(false, m, pos);
                    if (next != nullptr) *next = end;
                    return true;
                }
                case 8: {
                    Matched& m = work_.matched[static_cast<std::size_t>(depth_)];
                    if (!match_chain_context(lookup, s, pos, m)) break;
                    const std::size_t end = apply_records(false, m, pos);
                    if (next != nullptr) *next = end;
                    return true;
                }
                default: break;
            }
        }
        return false;
    }
};
}  // namespace

struct ShapeScratch::Impl {
    ShapeWork work;
    PlanTable table;
};

ShapeScratch::ShapeScratch() noexcept = default;
ShapeScratch::~ShapeScratch() = default;
ShapeScratch::ShapeScratch(ShapeScratch&&) noexcept = default;
ShapeScratch& ShapeScratch::operator=(ShapeScratch&&) noexcept = default;
void ShapeScratch::trim() noexcept { impl_.reset(); }
std::uint64_t ShapeScratch::plans_built() const noexcept { return impl_ != nullptr ? impl_->table.built : 0; }

namespace {
template <class T> std::size_t held(const std::vector<T>& v) noexcept { return v.capacity() * sizeof(T); }
template <class T> void cap(std::vector<T>& v, std::size_t limit) {
    if (v.capacity() <= limit) return;
    std::vector<T> kept;
    kept.reserve(limit);
    v.swap(kept);
}
}  // namespace

std::size_t ShapeScratch::bytes() const noexcept {
    if (impl_ == nullptr) return 0;
    const Impl& s = *impl_;
    std::size_t n = sizeof(Impl) + held(s.work.glyphs) + held(s.work.place) + held(s.work.repl) + held(s.work.kept) + held(s.work.idx) + held(s.table.indices) + held(s.table.kern);
    for (const Matched& m : s.work.matched) n += held(m.input) + held(m.records);
    for (const Plan& p : s.table.plans) {
        n += held(p.gsub) + held(p.gpos);
        for (const std::vector<std::uint16_t>& f : p.forms) n += held(f);
        n += held(p.compose);
    }
    return n;
}

void ShapeScratch::shrink_to(std::size_t code_points) noexcept {
    if (impl_ == nullptr) return;
    ShapeWork& w = impl_->work;
    const std::size_t limit = code_points + 1;
    cap(w.glyphs, limit); cap(w.place, limit); cap(w.repl, limit); cap(w.kept, limit); cap(w.idx, limit);
    for (Matched& m : w.matched) { cap(m.input, limit); cap(m.records, limit); }
}

namespace {
constexpr std::uint8_t kOptionLigatures = 1, kOptionKerning = 2, kOptionSubstitution = 4;

// The plan of a font for the options: found by the font's serial, script, language and option bits, else built into the least recently used slot.
const Plan& plan_for(PlanTable& s, std::uint64_t serial, const ShapeOptions& options, const Reader& file, const OtLayout& layout) {
    const std::uint32_t script = script_tag(options.script);
    const std::uint32_t language = options.language.empty() ? 0 : tag_of(options.language);
    const std::uint8_t bits = static_cast<std::uint8_t>((options.ligatures ? kOptionLigatures : 0) | (options.kerning ? kOptionKerning : 0) | (options.substitution ? kOptionSubstitution : 0));
    ++s.clock;
    Plan* slot = &s.plans[0];
    for (Plan& p : s.plans) {
        if (p.serial != 0 && p.serial == serial && p.script == script && p.language == language && p.options == bits) { p.used = s.clock; return p; }
        if (p.used < slot->used) slot = &p;
    }
    Plan& p = *slot;
    p.serial = serial; p.script = script; p.language = language; p.options = bits; p.used = s.clock; p.kern = false;
    p.gsub.clear(); p.gpos.clear();
    for (std::vector<std::uint16_t>& f : p.forms) f.clear();
    p.compose.clear();
    ++s.built;
    const std::uint32_t scripts[] = {script, tag("DFLT"), tag("dflt"), tag("latn")};
    if (layout.gsub.present() && options.substitution) {
        const std::array<std::uint32_t, 7> features = {tag("ccmp"), tag("locl"), tag("rlig"), tag("calt"), tag("clig"), tag("liga"), tag("rclt")};
        const Reader table(file.p + layout.gsub.offset, layout.gsub.length);
        select_lookups(table, layout.gsub, scripts, 4, language, features.data(), options.ligatures ? std::size_t{7} : std::size_t{3}, s.indices, p.gsub);
    }
    if (layout.gsub.present()) {
        const std::array<std::uint32_t, 4> forms = {tag("isol"), tag("fina"), tag("medi"), tag("init")};
        const Reader table(file.p + layout.gsub.offset, layout.gsub.length);
        for (std::size_t f = 0; f < forms.size(); ++f) select_lookups(table, layout.gsub, scripts, 4, language, &forms[f], 1, s.indices, p.forms[f]);
        const std::array<std::uint32_t, 2> compose = {tag("ccmp"), tag("locl")};
        select_lookups(table, layout.gsub, scripts, 4, language, compose.data(), compose.size(), s.indices, p.compose);
    }
    if (layout.gpos.present()) {
        const std::array<std::uint32_t, 4> features = {tag("mark"), tag("mkmk"), tag("dist"), tag("kern")};
        const Reader table(file.p + layout.gpos.offset, layout.gpos.length);
        const std::uint32_t kern_only[] = {tag("kern")};
        select_lookups(table, layout.gpos, scripts, 4, language, kern_only, 1, s.indices, s.kern);
        p.kern = !s.kern.empty();
        select_lookups(table, layout.gpos, scripts, 4, language, features.data(), options.kerning ? std::size_t{4} : std::size_t{3}, s.indices, p.gpos);
    }
    return p;
}
}  // namespace

bool Font::shape(std::span<const char32_t> text, const ShapeOptions& options, std::vector<ShapedGlyph>& out) const {
    ShapeScratch scratch;
    return shape(text, options, out, scratch);
}

bool Font::shape(std::span<const char32_t> text, const ShapeOptions& options, std::vector<ShapedGlyph>& out, ShapeScratch& scratch) const {
    std::size_t work = 0;
    return detail::font_shape_work(*this, text, options, out, scratch, work);
}

namespace detail {
bool font_shape_work(const Font& font, std::span<const char32_t> text, const ShapeOptions& options, std::vector<ShapedGlyph>& out, ShapeScratch& scratch, std::size_t& work) {
    out.clear();
    work = 0;
    if (scratch.impl_ == nullptr) scratch.impl_ = std::make_unique<ShapeScratch::Impl>();
    if (font.buffers_ == nullptr) return false;
    const std::size_t limit = shape_variation_limit(text.size());
    std::size_t room = limit;
    font.shape_at(text, options, out, scratch, font.normalized_, room);
    work = limit - room;
    if (room > 0) return true;
    out.clear();
    font.shape_at(text, options, out, scratch, {}, room);
    if (!font.buffers_->variation_refused.exchange(true, std::memory_order_relaxed)) {
        const std::string name = font.family_.empty() ? std::string("a font without a name") : "'" + font.family_ + "'";
        core::emit(core::Severity::Warning, "assets", "font: " + name + " asks for more than " + std::to_string(limit) + " steps of variation for a text of " + std::to_string(text.size()) + " characters; such a text is laid out with the font's default instance");
    }
    return true;
}
}  // namespace detail

void Font::shape_at(std::span<const char32_t> text, const ShapeOptions& options, std::vector<ShapedGlyph>& out, ShapeScratch& scratch, std::span<const float> normalized, std::size_t& room) const {
    ShapeScratch::Impl& s = *scratch.impl_;
    const detail::Reader file(buffers_->data.data(), buffers_->data.size());
    static const OtLayout none;
    const OtLayout& layout = layout_ != nullptr ? *layout_ : none;
    Shaper shaper(file, layout, s.work, normalized, room);
    shaper.glyphs.clear();
    shaper.glyphs.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) {
        GlyphInfo gi;
        gi.glyph = glyph_index(static_cast<std::uint32_t>(text[i]));
        // a variation selector the font has no glyph for belongs to the cluster of its base and takes no part in substitution
        if (gi.glyph == 0 && ((text[i] >= 0xFE00 && text[i] <= 0xFE0F) || (text[i] >= 0xE0100 && text[i] <= 0xE01EF)) && !shaper.glyphs.empty()) continue;
        gi.cluster = static_cast<std::uint32_t>(i);
        gi.klass = shaper.klass_of(gi.glyph);
        gi.ignorable = default_ignorable(text[i]);
        if (i < options.joining.size()) gi.form = options.joining[i];
        shaper.glyphs.push_back(gi);
    }
    const Plan* plan = layout.gsub.present() || layout.gpos.present() ? &plan_for(s.table, serial_, options, file, layout) : nullptr;
    // substitution
    if (layout.gsub.present() && !options.joining.empty()) {
        if (!options.substitution) shaper.run_gsub(plan->compose);  // a letter the font composes from a base and a mark takes its form on the base
        shaper.run_forms(plan->forms);
    }
    if (layout.gsub.present() && options.substitution) shaper.run_gsub(plan->gsub);
    // metrics
    shaper.place.assign(shaper.glyphs.size(), Placement{});
    for (std::size_t i = 0; i < shaper.glyphs.size(); ++i) shaper.place[i].advance = shaper.glyphs[i].ignorable ? 0.0f : advance_at(shaper.glyphs[i].glyph, normalized, room);
    for (std::size_t i = 0; i < shaper.glyphs.size(); ++i) if (shaper.glyphs[i].klass == kMark) shaper.place[i].advance = 0;
    bool positioned = false;
    if (layout.gpos.present()) {
        positioned = plan->kern;
        shaper.run_gpos(plan->gpos);
        shaper.propagate_attachments(options.right_to_left);
    }
    if (options.kerning && !positioned && !buffers_->kern.empty()) {
        for (std::size_t i = 0; i + 1 < shaper.glyphs.size(); ++i) {
            const std::size_t left = options.right_to_left ? i + 1 : i;
            const std::size_t right = options.right_to_left ? i : i + 1;
            shaper.place[left].advance += kerning(shaper.glyphs[left].glyph, shaper.glyphs[right].glyph);
        }
    }
    out.reserve(shaper.glyphs.size());
    for (std::size_t i = 0; i < shaper.glyphs.size(); ++i) out.push_back(ShapedGlyph{shaper.glyphs[i].glyph, shaper.glyphs[i].cluster, shaper.place[i].advance, shaper.place[i].x, shaper.place[i].y});
}

}  // namespace jage::assets
