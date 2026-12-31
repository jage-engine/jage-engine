#include "jage/text/segmentation.hpp"

#include <algorithm>

#include "segmentation_internal.hpp"
#include "jage/text/unicode_data.hpp"

namespace jage::text {
namespace {
using L = LineBreakClass;

std::size_t range_index(const std::uint32_t* starts, std::size_t count, char32_t cp) noexcept {
    return static_cast<std::size_t>(std::upper_bound(starts, starts + count, static_cast<std::uint32_t>(cp)) - starts) - 1;
}
bool in(L c, std::initializer_list<L> set) noexcept { for (const L s : set) if (c == s) return true; return false; }
}  // namespace

LineBreakProperties line_break_properties(char32_t cp) noexcept {
    LineBreakProperties p;
    if (cp > 0x10FFFF) return p;
    const std::uint16_t v = data::kLineBreakInfo[range_index(data::kLineBreakStarts, data::kLineBreakCount, cp)];
    p.line_break = static_cast<LineBreakClass>(v & 63);
    p.east_asian = (v & (1 << 6)) != 0;
    p.initial_quote = (v & (1 << 7)) != 0;
    p.final_quote = (v & (1 << 8)) != 0;
    p.unassigned = (v & (1 << 9)) != 0;
    p.mark = (v & (1 << 10)) != 0;
    return p;
}

GraphemeBreak grapheme_break(char32_t cp) noexcept {
    if (cp > 0x10FFFF) return GraphemeBreak::Other;
    return static_cast<GraphemeBreak>(data::kGraphemeInfo[range_index(data::kGraphemeStarts, data::kGraphemeCount, cp)] & 15);
}
ConjunctBreak conjunct_break(char32_t cp) noexcept {
    if (cp > 0x10FFFF) return ConjunctBreak::None;
    return static_cast<ConjunctBreak>(data::kGraphemeInfo[range_index(data::kGraphemeStarts, data::kGraphemeCount, cp)] >> 4);
}
EmojiProperties emoji_properties(char32_t cp) noexcept {
    EmojiProperties e;
    if (cp > 0x10FFFF) return e;
    const std::uint8_t v = data::kEmojiInfo[range_index(data::kEmojiStarts, data::kEmojiCount, cp)];
    e.emoji = (v & 1) != 0; e.presentation = (v & 2) != 0; e.modifier = (v & 4) != 0; e.modifier_base = (v & 8) != 0; e.component = (v & 16) != 0; e.pictographic = (v & 32) != 0;
    return e;
}
std::string_view script_code(char32_t cp) noexcept {
    if (cp > 0x10FFFF) return "Zzzz";
    return data::kScriptCodes[data::kScriptIds[range_index(data::kScriptStarts, data::kScriptRangeCount, cp)]];
}

// ---- UAX #29 extended grapheme clusters ----------------------------------------------------------------

void grapheme_boundaries(std::span<const char32_t> cps, std::vector<std::uint8_t>& out) {
    const std::size_t n = cps.size();
    out.assign(n + 1, 0);
    out[0] = 1;
    out[n] = 1;
    if (n == 0) return;
    using G = GraphemeBreak;
    G prev = grapheme_break(cps[0]);
    int emoji_state = 0, conjunct_state = 0, ri_run = 0;
    auto advance_states = [&](char32_t cp, G g) {
        if (emoji_properties(cp).pictographic) emoji_state = 1;
        else if (emoji_state == 1 && g == G::Extend) emoji_state = 1;
        else if (emoji_state == 1 && g == G::ZWJ) emoji_state = 2;
        else emoji_state = 0;
        const ConjunctBreak c = conjunct_break(cp);
        if (c == ConjunctBreak::Consonant) conjunct_state = 1;
        else if (conjunct_state >= 1 && c == ConjunctBreak::Linker) conjunct_state = 2;
        else if (conjunct_state >= 1 && c == ConjunctBreak::Extend) {}
        else conjunct_state = 0;
        ri_run = g == G::RegionalIndicator ? ri_run + 1 : 0;
    };
    advance_states(cps[0], prev);
    for (std::size_t i = 1; i < n; ++i) {
        const G cur = grapheme_break(cps[i]);
        bool boundary;
        if (prev == G::CR && cur == G::LF) boundary = false;
        else if (prev == G::Control || prev == G::CR || prev == G::LF) boundary = true;
        else if (cur == G::Control || cur == G::CR || cur == G::LF) boundary = true;
        else if (prev == G::L && (cur == G::L || cur == G::V || cur == G::LV || cur == G::LVT)) boundary = false;
        else if ((prev == G::LV || prev == G::V) && (cur == G::V || cur == G::T)) boundary = false;
        else if ((prev == G::LVT || prev == G::T) && cur == G::T) boundary = false;
        else if (cur == G::Extend || cur == G::ZWJ || cur == G::SpacingMark) boundary = false;
        else if (prev == G::Prepend) boundary = false;
        else if (conjunct_state == 2 && conjunct_break(cps[i]) == ConjunctBreak::Consonant) boundary = false;
        else if (emoji_state == 2 && emoji_properties(cps[i]).pictographic) boundary = false;
        else if (prev == G::RegionalIndicator && cur == G::RegionalIndicator && (ri_run & 1) != 0) boundary = false;
        else boundary = true;
        out[i] = boundary ? 1 : 0;
        advance_states(cps[i], cur);
        prev = cur;
    }
}

// ---- UAX #14 line breaking ---------------------------------------------------------------------------

namespace {
struct Token {
    std::size_t first = 0;
    L cls = L::AL;
    bool east_asian = false, initial_quote = false, final_quote = false, unassigned = false, zwj_end = false, pictographic = false, dotted = false, thai = false;
};

L resolve_class(const LineBreakProperties& p, char32_t cp, const LineBreakOptions& o) {
    L c = p.line_break;
    if (c == L::AI) return o.east_asian ? L::ID : L::AL;
    if (c == L::SG || c == L::XX) return L::AL;
    if (c == L::SA) return p.mark ? L::CM : L::AL;
    if (c == L::CJ) return o.strictness == LineBreakStrictness::Strict ? L::NS : L::ID;
    if (o.strictness == LineBreakStrictness::Loose) {
        switch (cp) {
            case 0x2010: case 0x2013: case 0x301C: case 0x30A0: case 0x3005: case 0x303B: case 0x309D: case 0x309E: case 0x30FD: case 0x30FE: case 0x30FB: case 0xFF65: return L::ID;
            default: break;
        }
    }
    return c;
}
}  // namespace

struct LineBreakScratch::Impl {
    std::vector<Token> t;
    std::vector<std::uint8_t> number, ri_run, words, clusters;
    std::vector<int> last_not_space;
    std::vector<BreakKind> at;
    detail::ThaiWork thai;
};

LineBreakScratch::LineBreakScratch() noexcept = default;
LineBreakScratch::~LineBreakScratch() = default;
LineBreakScratch::LineBreakScratch(LineBreakScratch&&) noexcept = default;
LineBreakScratch& LineBreakScratch::operator=(LineBreakScratch&&) noexcept = default;

namespace {
template <class T> std::size_t held(const std::vector<T>& v) noexcept { return v.capacity() * sizeof(T); }
std::size_t held(const std::vector<bool>& v) noexcept { return v.capacity() / 8; }
template <class T> void cap(std::vector<T>& v, std::size_t limit) {
    if (v.capacity() <= limit) return;
    std::vector<T> kept;
    kept.reserve(limit);
    v.swap(kept);
}
}  // namespace

std::size_t LineBreakScratch::bytes() const noexcept {
    if (impl_ == nullptr) return 0;
    const Impl& w = *impl_;
    return sizeof(Impl) + held(w.t) + held(w.number) + held(w.ri_run) + held(w.words) + held(w.clusters) + held(w.last_not_space) + held(w.at) +
           held(w.thai.encoded) + held(w.thai.thai) + held(w.thai.known) + held(w.thai.best) + held(w.thai.next);
}

void LineBreakScratch::shrink_to(std::size_t code_points) noexcept {
    if (impl_ == nullptr) return;
    Impl& w = *impl_;
    const std::size_t limit = code_points + 1;
    cap(w.t, limit); cap(w.number, limit); cap(w.ri_run, limit); cap(w.words, limit); cap(w.clusters, limit); cap(w.last_not_space, limit); cap(w.at, limit);
    cap(w.thai.encoded, limit); cap(w.thai.thai, limit); cap(w.thai.known, limit); cap(w.thai.best, limit); cap(w.thai.next, limit);
}

void line_breaks(std::span<const char32_t> cps, const LineBreakOptions& options, std::vector<BreakKind>& out) {
    LineBreakScratch scratch;
    line_breaks(cps, options, out, scratch);
}

void line_breaks(std::span<const char32_t> cps, const LineBreakOptions& options, std::vector<BreakKind>& out, LineBreakScratch& scratch) {
    const std::size_t n = cps.size();
    out.assign(n + 1, BreakKind::None);
    out[n] = BreakKind::Mandatory;
    if (n == 0) return;
    if (scratch.impl_ == nullptr) scratch.impl_ = std::make_unique<LineBreakScratch::Impl>();
    LineBreakScratch::Impl& w = *scratch.impl_;
    // LB1, LB9, LB10: classes and combining sequences collapse into tokens
    std::vector<Token>& t = w.t;
    t.clear();
    t.reserve(n);
    for (std::size_t i = 0; i < n; ++i) {
        const char32_t cp = cps[i];
        const LineBreakProperties p = line_break_properties(cp);
        L cls = resolve_class(p, cp, options);
        if ((cls == L::CM || cls == L::ZWJ) && !t.empty() && !in(t.back().cls, {L::BK, L::CR, L::LF, L::NL, L::SP, L::ZW})) {
            t.back().zwj_end = cls == L::ZWJ;
            continue;
        }
        Token k;
        k.first = i;
        k.east_asian = p.east_asian; k.initial_quote = p.initial_quote; k.final_quote = p.final_quote; k.unassigned = p.unassigned;
        k.pictographic = emoji_properties(cp).pictographic;
        k.dotted = cp == 0x25CC;
        k.zwj_end = cls == L::ZWJ;
        if (cls == L::CM || cls == L::ZWJ) { cls = L::AL; k.east_asian = false; k.pictographic = false; k.unassigned = false; k.initial_quote = k.final_quote = false; }
        k.cls = cls;
        k.thai = p.line_break == L::SA && script_code(cp) == "Thai";
        t.push_back(k);
    }
    const int count = static_cast<int>(t.size());
    std::vector<std::uint8_t>& number = w.number;
    std::vector<std::uint8_t>& ri_run = w.ri_run;
    std::vector<int>& last_not_space = w.last_not_space;
    number.assign(static_cast<std::size_t>(count), 0);
    ri_run.assign(static_cast<std::size_t>(count), 0);
    last_not_space.assign(static_cast<std::size_t>(count), -1);
    for (int k = 0; k < count; ++k) {
        const std::size_t u = static_cast<std::size_t>(k);
        const L c = t[u].cls;
        number[u] = c == L::NU || (k > 0 && number[u - 1] != 0 && (c == L::SY || c == L::IS));
        ri_run[u] = c == L::RI ? static_cast<std::uint8_t>((k > 0 ? ri_run[u - 1] : 0) + 1) : 0;
        last_not_space[u] = c != L::SP ? k : (k > 0 ? last_not_space[u - 1] : -1);
    }
    auto cls_at = [&](int k) { return k >= 0 && k < count ? t[static_cast<std::size_t>(k)].cls : L::XX; };
    auto akish = [&](int k) { return k >= 0 && k < count && (t[static_cast<std::size_t>(k)].cls == L::AK || t[static_cast<std::size_t>(k)].dotted || t[static_cast<std::size_t>(k)].cls == L::AS); };
    std::vector<BreakKind>& at = w.at;
    at.assign(static_cast<std::size_t>(count) + 1, BreakKind::None);
    for (int k = 1; k < count; ++k) {
        const Token& P = t[static_cast<std::size_t>(k - 1)];
        const Token& C = t[static_cast<std::size_t>(k)];
        const L p = P.cls, c = C.cls;
        const int nonspace = last_not_space[static_cast<std::size_t>(k - 1)];
        const L ns = cls_at(nonspace);
        const bool next_exists = k + 1 < count;
        BreakKind r = BreakKind::Allowed;
        // decided in rule order; the first rule that applies wins
        [&] {
            if (p == L::BK) { r = BreakKind::Mandatory; return; }
            if (p == L::CR) { r = c == L::LF ? BreakKind::None : BreakKind::Mandatory; return; }
            if (p == L::LF || p == L::NL) { r = BreakKind::Mandatory; return; }
            if (in(c, {L::BK, L::CR, L::LF, L::NL, L::SP, L::ZW})) { r = BreakKind::None; return; }
            if (ns == L::ZW) { r = BreakKind::Allowed; return; }
            if (P.zwj_end) { r = BreakKind::None; return; }
            if (c == L::WJ || p == L::WJ || p == L::GL) { r = BreakKind::None; return; }
            if (c == L::GL && !in(p, {L::SP, L::BA, L::HY, L::HH})) { r = BreakKind::None; return; }
            if (in(c, {L::CL, L::CP, L::EX, L::SY})) { r = BreakKind::None; return; }
            if (ns == L::OP) { r = BreakKind::None; return; }
            if (ns == L::QU && t[static_cast<std::size_t>(nonspace)].initial_quote) {
                const int b = nonspace - 1;
                if (b < 0 || in(cls_at(b), {L::BK, L::CR, L::LF, L::NL, L::OP, L::QU, L::GL, L::SP, L::ZW})) { r = BreakKind::None; return; }
            }
            if (c == L::QU && C.final_quote && (!next_exists || in(cls_at(k + 1), {L::SP, L::GL, L::WJ, L::CL, L::QU, L::CP, L::EX, L::IS, L::SY, L::BK, L::CR, L::LF, L::NL, L::ZW}))) { r = BreakKind::None; return; }
            if (p == L::SP && c == L::IS && cls_at(k + 1) == L::NU && next_exists) { r = BreakKind::Allowed; return; }
            if (c == L::IS) { r = BreakKind::None; return; }
            if ((ns == L::CL || ns == L::CP) && c == L::NS) { r = BreakKind::None; return; }
            if (ns == L::B2 && c == L::B2) { r = BreakKind::None; return; }
            if (p == L::SP) { r = BreakKind::Allowed; return; }
            if (c == L::QU && !C.initial_quote) { r = BreakKind::None; return; }
            if (p == L::QU && !P.final_quote) { r = BreakKind::None; return; }
            if (c == L::QU) {
                if (!P.east_asian) { r = BreakKind::None; return; }
                if (!next_exists || !t[static_cast<std::size_t>(k + 1)].east_asian) { r = BreakKind::None; return; }
            }
            if (p == L::QU) {
                if (!C.east_asian) { r = BreakKind::None; return; }
                if (k - 2 < 0 || !t[static_cast<std::size_t>(k - 2)].east_asian) { r = BreakKind::None; return; }
            }
            if (c == L::CB || p == L::CB) { r = BreakKind::Allowed; return; }
            if (in(p, {L::HY, L::HH}) && in(c, {L::AL, L::HL})) {
                const int b = k - 2;
                if (b < 0 || in(cls_at(b), {L::BK, L::CR, L::LF, L::NL, L::SP, L::ZW, L::CB, L::GL})) { r = BreakKind::None; return; }
            }
            if (in(c, {L::BA, L::HH, L::HY, L::NS}) || p == L::BB) { r = BreakKind::None; return; }
            if (in(p, {L::HY, L::HH}) && cls_at(k - 2) == L::HL && c != L::HL) { r = BreakKind::None; return; }
            if (p == L::SY && c == L::HL) { r = BreakKind::None; return; }
            if (c == L::IN) { r = BreakKind::None; return; }
            if ((in(p, {L::AL, L::HL}) && c == L::NU) || (p == L::NU && in(c, {L::AL, L::HL}))) { r = BreakKind::None; return; }
            if ((p == L::PR && in(c, {L::ID, L::EB, L::EM})) || (in(p, {L::ID, L::EB, L::EM}) && c == L::PO)) { r = BreakKind::None; return; }
            if ((in(p, {L::PR, L::PO}) && in(c, {L::AL, L::HL})) || (in(p, {L::AL, L::HL}) && in(c, {L::PR, L::PO}))) { r = BreakKind::None; return; }
            const bool number_before = number[static_cast<std::size_t>(k - 1)] != 0;
            if (c == L::PO || c == L::PR) {
                if (number_before) { r = BreakKind::None; return; }
                if (in(p, {L::CL, L::CP}) && k - 2 >= 0 && number[static_cast<std::size_t>(k - 2)] != 0) { r = BreakKind::None; return; }
            }
            if (p == L::PO || p == L::PR) {
                if (c == L::OP && next_exists && (cls_at(k + 1) == L::NU || (cls_at(k + 1) == L::IS && cls_at(k + 2) == L::NU))) { r = BreakKind::None; return; }
                if (c == L::NU) { r = BreakKind::None; return; }
            }
            if ((p == L::HY || p == L::IS) && c == L::NU) { r = BreakKind::None; return; }
            if (number_before && c == L::NU) { r = BreakKind::None; return; }
            if ((p == L::JL && in(c, {L::JL, L::JV, L::H2, L::H3})) || (in(p, {L::JV, L::H2}) && in(c, {L::JV, L::JT})) || (in(p, {L::JT, L::H3}) && c == L::JT)) { r = BreakKind::None; return; }
            if ((in(p, {L::JL, L::JV, L::JT, L::H2, L::H3}) && c == L::PO) || (p == L::PR && in(c, {L::JL, L::JV, L::JT, L::H2, L::H3}))) { r = BreakKind::None; return; }
            if (in(p, {L::AL, L::HL}) && in(c, {L::AL, L::HL})) { r = BreakKind::None; return; }
            if (p == L::AP && (c == L::AK || C.dotted || c == L::AS)) { r = BreakKind::None; return; }
            if (akish(k - 1) && (c == L::VF || c == L::VI)) { r = BreakKind::None; return; }
            if (p == L::VI && akish(k - 2) && (c == L::AK || C.dotted)) { r = BreakKind::None; return; }
            if (akish(k - 1) && akish(k) && cls_at(k + 1) == L::VF && next_exists) { r = BreakKind::None; return; }
            if (p == L::IS && in(c, {L::AL, L::HL})) { r = BreakKind::None; return; }
            if (in(p, {L::AL, L::HL, L::NU}) && c == L::OP && !C.east_asian) { r = BreakKind::None; return; }
            if (p == L::CP && !P.east_asian && in(c, {L::AL, L::HL, L::NU})) { r = BreakKind::None; return; }
            if (p == L::RI && c == L::RI && (ri_run[static_cast<std::size_t>(k - 1)] & 1) != 0) { r = BreakKind::None; return; }
            if ((p == L::EB && c == L::EM) || (P.pictographic && P.unassigned && c == L::EM)) { r = BreakKind::None; return; }
        }();
        at[static_cast<std::size_t>(k)] = r;
    }
    // Thai runs: the dictionary decides where the letters of one run may break
    if (options.words) {
        int k = 0;
        while (k < count) {
            if (!t[static_cast<std::size_t>(k)].thai) { ++k; continue; }
            int e = k;
            while (e + 1 < count && t[static_cast<std::size_t>(e + 1)].thai) ++e;
            const std::size_t begin = t[static_cast<std::size_t>(k)].first, end = e + 1 < count ? t[static_cast<std::size_t>(e + 1)].first : n;
            std::vector<std::uint8_t>& words = w.words;
            detail::thai_word_boundaries(cps.subspan(begin, end - begin), words, w.thai);
            for (int m = k + 1; m <= e; ++m) {
                const std::size_t rel = t[static_cast<std::size_t>(m)].first - begin;
                if (words[rel] != 0 && at[static_cast<std::size_t>(m)] == BreakKind::None) at[static_cast<std::size_t>(m)] = BreakKind::Allowed;
            }
            k = e + 1;
        }
    }
    for (int k = 1; k < count; ++k) out[t[static_cast<std::size_t>(k)].first] = at[static_cast<std::size_t>(k)];
    if (options.anywhere) {
        std::vector<std::uint8_t>& clusters = w.clusters;
        grapheme_boundaries(cps, clusters);
        for (std::size_t i = 1; i < n; ++i) {
            if (clusters[i] == 0 || out[i] != BreakKind::None) continue;
            const L c = line_break_properties(cps[i]).line_break;
            if (!in(c, {L::BK, L::CR, L::LF, L::NL, L::SP, L::ZW, L::WJ})) out[i] = BreakKind::Allowed;
        }
    }
}

}  // namespace jage::text
