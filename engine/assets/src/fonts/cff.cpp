// CFF (OpenType OTTO) outlines, own code: Type 2 charstrings with hints skipped, output as cubic contours.
#include <cstdlib>
#include <cstring>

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

struct Reader {
    const std::uint8_t* base;
    std::size_t size;
    std::size_t pos = 0;
    bool ok = true;
    std::uint32_t u(int n) { std::uint32_t v = 0; if (!detail::Reader(base, size).has(pos, static_cast<std::size_t>(n))) { ok = false; return 0; } for (int i = 0; i < n; ++i) v = (v << 8) | base[pos++]; return v; }
};

struct Index { std::uint32_t count = 0; std::uint32_t data_start = 0; std::vector<std::uint32_t> offsets; std::uint32_t end = 0; };

// offsets start at 1 and never fall, and the last one ends inside the table, all in 64 bits
bool read_index(const std::uint8_t* base, std::size_t size, std::uint32_t at, Index& out) {
    Reader r{base, size, at};
    out.count = static_cast<std::uint32_t>(r.u(2));
    out.offsets.clear();
    if (out.count == 0) { out.end = at + 2; return r.ok; }
    const int osz = static_cast<int>(r.u(1));
    if (osz < 1 || osz > 4) return false;
    out.offsets.resize(out.count + 1);
    for (std::uint32_t i = 0; i <= out.count; ++i) {
        out.offsets[i] = r.u(osz);
        if (!r.ok || (i == 0 ? out.offsets[0] != 1 : out.offsets[i] < out.offsets[i - 1])) return false;
    }
    if (static_cast<std::uint64_t>(r.pos) - 1 + out.offsets[out.count] > size) return false;
    out.data_start = static_cast<std::uint32_t>(r.pos) - 1;
    out.end = out.data_start + out.offsets[out.count];
    return true;
}
bool index_item(const Index& idx, std::uint32_t i, const std::uint8_t*& p, std::uint32_t& len, const std::uint8_t* base) {
    if (i >= idx.count) return false;
    p = base + idx.data_start + idx.offsets[i];
    len = idx.offsets[i + 1] - idx.offsets[i];
    return true;
}

// a DICT: operator -> operands (floats)
struct Dict { std::unordered_map<int, std::vector<float>> ops; };
Dict parse_dict(const std::uint8_t* p, std::uint32_t len) {
    Dict d;
    std::vector<float> operands;
    std::size_t i = 0;
    while (i < len) {
        const std::uint8_t b0 = p[i];
        if (b0 <= 21) {
            int op = b0;
            ++i;
            if (b0 == 12 && i < len) { op = 1200 + p[i]; ++i; }
            d.ops[op] = operands;
            operands.clear();
        } else if (b0 == 28) { if (i + 3 > len) break; operands.push_back(static_cast<float>(static_cast<std::int16_t>(p[i + 1] << 8 | p[i + 2]))); i += 3; }
        else if (b0 == 29) { if (i + 5 > len) break; operands.push_back(static_cast<float>(static_cast<std::int32_t>(static_cast<std::uint32_t>(p[i + 1]) << 24 | static_cast<std::uint32_t>(p[i + 2]) << 16 | static_cast<std::uint32_t>(p[i + 3]) << 8 | p[i + 4]))); i += 5; }
        else if (b0 == 30) {  // real number nibbles
            std::string s;
            ++i;
            bool done = false;
            while (i < len && !done) {
                const std::uint8_t b = p[i++];
                for (int k = 0; k < 2 && !done; ++k) {
                    const int nib = k == 0 ? b >> 4 : b & 15;
                    if (nib <= 9) s += static_cast<char>('0' + nib); else if (nib == 10) s += '.'; else if (nib == 11) s += 'E'; else if (nib == 12) s += "E-"; else if (nib == 14) s += '-'; else if (nib == 15) done = true;
                }
            }
            operands.push_back(static_cast<float>(std::atof(s.c_str())));
        }
        else if (b0 >= 32 && b0 <= 246) { operands.push_back(static_cast<float>(static_cast<int>(b0) - 139)); ++i; }
        else if (b0 >= 247 && b0 <= 250) { if (i + 2 > len) break; operands.push_back(static_cast<float>((static_cast<int>(b0) - 247) * 256 + p[i + 1] + 108)); i += 2; }
        else if (b0 >= 251 && b0 <= 254) { if (i + 2 > len) break; operands.push_back(static_cast<float>(-(static_cast<int>(b0) - 251) * 256 - p[i + 1] - 108)); i += 2; }
        else ++i;
    }
    return d;
}

int bias(std::uint32_t count) { return count < 1240 ? 107 : count < 33900 ? 1131 : 32768; }

// a DICT operand used as an offset or a length: a whole number from 0 to 2^31, else `bad`
std::uint32_t offset_of(float v, std::uint32_t bad = 0xFFFFFFFFu) { return v >= 0.0f && v <= 2147483648.0f ? static_cast<std::uint32_t>(v) : bad; }

constexpr std::size_t kMaxCharstringWork = std::size_t{1} << 20;  // charstring bytes one glyph may run, subroutine calls included
constexpr std::size_t kMaxGlyphContours = std::size_t{1} << 16;
constexpr std::size_t kContourDecodeWork = 64;

struct T2 {
    const std::uint8_t* base;
    std::size_t size;
    const Index* gsubrs;
    const Index* subrs;
    GlyphOutline* out;
    float x = 0, y = 0;
    float stack[48];
    int sp = 0;
    int nstems = 0;
    bool width_parsed = false;
    bool open = false;
    bool overflow = false;
    float trans[32];
    int ntrans = 0;
    int depth = 0;
    std::size_t work = kMaxCharstringWork;
    std::vector<GlyphPoint>* contour = nullptr;

    void moveto(float nx, float ny) { if (open) close(); if (out->contours.size() >= kMaxGlyphContours) { overflow = true; work = 0; contour = nullptr; open = false; return; } out->contours.emplace_back(); contour = &out->contours.back(); x = nx; y = ny; contour->push_back(GlyphPoint{x, y, true}); open = true; }
    void lineto(float nx, float ny) { if (!open) moveto(x, y); if (contour == nullptr) return; x = nx; y = ny; contour->push_back(GlyphPoint{x, y, true}); }
    void curveto(float x1, float y1, float x2, float y2, float x3, float y3) { if (!open) moveto(x, y); if (contour == nullptr) return; contour->push_back(GlyphPoint{x1, y1, false}); contour->push_back(GlyphPoint{x2, y2, false}); x = x3; y = y3; contour->push_back(GlyphPoint{x, y, true}); }
    void close() { open = false; contour = nullptr; }
    void take_width(int even) { if (!width_parsed) { if ((sp % 2) == 1 && even == 0) { for (int i = 0; i < sp - 1; ++i) stack[i] = stack[i + 1]; --sp; } else if (even > 0 && sp > even) { for (int i = 0; i < sp - 1; ++i) stack[i] = stack[i + 1]; --sp; } width_parsed = true; } }

    bool run(const std::uint8_t* p, std::uint32_t len) {
        if (++depth > 10) return false;
        std::size_t i = 0;
        while (i < len) {
            if (work == 0) return false;
            --work;
            const std::uint8_t b0 = p[i++];
            if (b0 >= 32 || b0 == 28) {
                float v;
                if (b0 == 28) { if (i + 2 > len) return false; v = static_cast<float>(static_cast<std::int16_t>(p[i] << 8 | p[i + 1])); i += 2; }
                else if (b0 <= 246) v = static_cast<float>(static_cast<int>(b0) - 139);
                else if (b0 <= 250) { if (i >= len) return false; v = static_cast<float>((static_cast<int>(b0) - 247) * 256 + p[i++] + 108); }
                else if (b0 <= 254) { if (i >= len) return false; v = static_cast<float>(-(static_cast<int>(b0) - 251) * 256 - p[i++] - 108); }
                else { if (i + 4 > len) return false; v = static_cast<float>(static_cast<std::int32_t>(static_cast<std::uint32_t>(p[i]) << 24 | static_cast<std::uint32_t>(p[i + 1]) << 16 | static_cast<std::uint32_t>(p[i + 2]) << 8 | p[i + 3])) / 65536.0f; i += 4; }
                if (sp < 48) stack[sp++] = v;
                continue;
            }
            switch (b0) {
                case 1: case 3: case 18: case 23: if (!width_parsed && (sp % 2) == 1) { for (int k = 0; k < sp - 1; ++k) stack[k] = stack[k + 1]; --sp; } width_parsed = true; nstems += sp / 2; sp = 0; break;  // stems
                case 19: case 20: if (!width_parsed && (sp % 2) == 1) { for (int k = 0; k < sp - 1; ++k) stack[k] = stack[k + 1]; --sp; } width_parsed = true; nstems += sp / 2; sp = 0; i += static_cast<std::size_t>((nstems + 7) / 8); break;  // hintmask
                case 21: if (sp > 2 && !width_parsed) { for (int k = 0; k < sp - 1; ++k) stack[k] = stack[k + 1]; --sp; } width_parsed = true; if (sp >= 2) moveto(x + stack[0], y + stack[1]); sp = 0; break;
                case 22: if (sp > 1 && !width_parsed) { for (int k = 0; k < sp - 1; ++k) stack[k] = stack[k + 1]; --sp; } width_parsed = true; if (sp >= 1) moveto(x + stack[0], y); sp = 0; break;
                case 4: if (sp > 1 && !width_parsed) { for (int k = 0; k < sp - 1; ++k) stack[k] = stack[k + 1]; --sp; } width_parsed = true; if (sp >= 1) moveto(x, y + stack[0]); sp = 0; break;
                case 5: for (int k = 0; k + 1 < sp; k += 2) lineto(x + stack[k], y + stack[k + 1]); sp = 0; break;
                case 6: case 7: { bool horiz = b0 == 6; for (int k = 0; k < sp; ++k) { if (horiz) lineto(x + stack[k], y); else lineto(x, y + stack[k]); horiz = !horiz; } sp = 0; break; }
                case 8: for (int k = 0; k + 5 < sp; k += 6) { const float x1 = x + stack[k], y1 = y + stack[k + 1], x2 = x1 + stack[k + 2], y2 = y1 + stack[k + 3]; curveto(x1, y1, x2, y2, x2 + stack[k + 4], y2 + stack[k + 5]); } sp = 0; break;
                case 24: { int k = 0; for (; k + 5 < sp - 2; k += 6) { const float x1 = x + stack[k], y1 = y + stack[k + 1], x2 = x1 + stack[k + 2], y2 = y1 + stack[k + 3]; curveto(x1, y1, x2, y2, x2 + stack[k + 4], y2 + stack[k + 5]); } if (k + 1 < sp) lineto(x + stack[k], y + stack[k + 1]); sp = 0; break; }
                case 25: { int k = 0; for (; k + 1 < sp - 6; k += 2) lineto(x + stack[k], y + stack[k + 1]); if (k + 5 < sp) { const float x1 = x + stack[k], y1 = y + stack[k + 1], x2 = x1 + stack[k + 2], y2 = y1 + stack[k + 3]; curveto(x1, y1, x2, y2, x2 + stack[k + 4], y2 + stack[k + 5]); } sp = 0; break; }
                case 26: case 27: {  // vvcurveto / hhcurveto
                    int k = 0;
                    float d1 = 0;
                    if (sp % 4 == 1) { d1 = stack[0]; k = 1; }
                    for (; k + 3 < sp; k += 4) {
                        float x1, y1;
                        if (b0 == 26) { x1 = x + d1; y1 = y + stack[k]; } else { x1 = x + stack[k]; y1 = y + d1; }
                        const float x2 = x1 + stack[k + 1], y2 = y1 + stack[k + 2];
                        if (b0 == 26) curveto(x1, y1, x2, y2, x2, y2 + stack[k + 3]); else curveto(x1, y1, x2, y2, x2 + stack[k + 3], y2);
                        d1 = 0;
                    }
                    sp = 0;
                    break;
                }
                case 30: case 31: {  // vhcurveto / hvcurveto
                    bool horiz = b0 == 31;
                    int k = 0;
                    while (k + 3 < sp) {
                        const bool last = k + 8 > sp;
                        const float dlast = (last && k + 4 < sp) ? stack[k + 4] : 0;
                        float x1, y1, x2, y2;
                        if (horiz) { x1 = x + stack[k]; y1 = y; x2 = x1 + stack[k + 1]; y2 = y1 + stack[k + 2]; curveto(x1, y1, x2, y2, x2 + dlast, y2 + stack[k + 3]); }
                        else { x1 = x; y1 = y + stack[k]; x2 = x1 + stack[k + 1]; y2 = y1 + stack[k + 2]; curveto(x1, y1, x2, y2, x2 + stack[k + 3], y2 + dlast); }
                        horiz = !horiz;
                        k += 4;
                    }
                    sp = 0;
                    break;
                }
                case 10: case 29: {  // callsubr / callgsubr
                    if (sp < 1) return false;
                    const Index* idx = b0 == 10 ? subrs : gsubrs;
                    const int n = static_cast<int>(stack[--sp]) + bias(idx != nullptr ? idx->count : 0);
                    const std::uint8_t* sp2;
                    std::uint32_t slen;
                    if (idx == nullptr || n < 0 || !index_item(*idx, static_cast<std::uint32_t>(n), sp2, slen, base)) return false;
                    if (!run(sp2, slen)) return false;
                    if (ended) { --depth; return true; }
                    break;
                }
                case 11: --depth; return true;  // return
                case 14: if (!width_parsed && (sp == 1 || sp == 5)) { for (int k = 0; k < sp - 1; ++k) stack[k] = stack[k + 1]; --sp; } width_parsed = true; if (open) close(); ended = true; --depth; return true;  // endchar (seac accents are not composed)
                case 12: {
                    if (i >= len) return false;
                    const std::uint8_t b1 = p[i++];
                    if (b1 == 35) { if (sp >= 13) { const float x1 = x + stack[0], y1 = y + stack[1], x2 = x1 + stack[2], y2 = y1 + stack[3], jx = x2 + stack[4], jy = y2 + stack[5]; curveto(x1, y1, x2, y2, jx, jy); const float x3 = jx + stack[6], y3 = jy + stack[7], x4 = x3 + stack[8], y4 = y3 + stack[9]; curveto(x3, y3, x4, y4, x4 + stack[10], y4 + stack[11]); } sp = 0; }  // flex
                    else if (b1 == 34) { if (sp >= 7) { const float y0 = y; const float x1 = x + stack[0], y1 = y, x2 = x1 + stack[1], y2 = y + stack[2], jx = x2 + stack[3], jy = y2; curveto(x1, y1, x2, y2, jx, jy); const float x3 = jx + stack[4], y3 = y2, x4 = x3 + stack[5], y4 = y0; curveto(x3, y3, x4, y4, x4 + stack[6], y0); } sp = 0; }  // hflex
                    else if (b1 == 36) { if (sp >= 9) { const float y0 = y; const float x1 = x + stack[0], y1 = y + stack[1], x2 = x1 + stack[2], y2 = y1 + stack[3], jx = x2 + stack[4], jy = y2; curveto(x1, y1, x2, y2, jx, jy); const float x3 = jx + stack[5], y3 = y2, x4 = x3 + stack[6], y4 = y3 + stack[7]; curveto(x3, y3, x4, y4, x4 + stack[8], y0); } sp = 0; }  // hflex1
                    else if (b1 == 37) { if (sp >= 11) { const float sx = x, sy = y; const float x1 = x + stack[0], y1 = y + stack[1], x2 = x1 + stack[2], y2 = y1 + stack[3], jx = x2 + stack[4], jy = y2 + stack[5]; curveto(x1, y1, x2, y2, jx, jy); const float x3 = jx + stack[6], y3 = jy + stack[7], x4 = x3 + stack[8], y4 = y3 + stack[9]; const float dx = x4 - sx + stack[10], dy = y4 - sy; (void)dx; (void)dy; const float sumx = stack[0] + stack[2] + stack[4] + stack[6] + stack[8], sumy = stack[1] + stack[3] + stack[5] + stack[7] + stack[9]; if (std::abs(sumx) > std::abs(sumy)) curveto(x3, y3, x4, y4, x4 + stack[10], sy); else curveto(x3, y3, x4, y4, sx, y4 + stack[10]); } sp = 0; }  // flex1
                    else sp = 0;  // arithmetic operators are not used by modern fonts
                    break;
                }
                default: sp = 0; break;
            }
        }
        --depth;
        return true;
    }
    bool ended = false;
};

}  // namespace

bool Font::parse_cff(std::string& error) {
    const Table* cff = table("CFF ");
    const std::uint8_t* base = buffers_->data.data() + cff->offset;
    const std::size_t size = cff->length;
    if (size < 4) { error = "cff: too short"; return false; }
    const std::uint8_t hdr = base[2];
    Index names, tops, strings, gsubrs;
    if (!read_index(base, size, hdr, names) || !read_index(base, size, names.end, tops) || !read_index(base, size, tops.end, strings) || !read_index(base, size, strings.end, gsubrs)) { error = "cff: bad indexes"; return false; }
    const std::uint8_t* tp;
    std::uint32_t tlen;
    if (!index_item(tops, 0, tp, tlen, base)) { error = "cff: no top dict"; return false; }
    const Dict top = parse_dict(tp, tlen);
    const auto cs = top.ops.find(17);
    if (cs == top.ops.end() || cs->second.empty()) { error = "cff: no charstrings"; return false; }
    cff_charstrings_ = offset_of(cs->second[0]);
    cff_gsubrs_ = strings.end;
    if (const auto fm = top.ops.find(1207); fm != top.ops.end() && fm->second.size() == 6) cff_matrix_ = fm->second;
    cff_subrs_ = 0;
    if (const auto pr = top.ops.find(18); pr != top.ops.end() && pr->second.size() == 2) {
        const std::uint32_t plen = offset_of(pr->second[0]), poff = offset_of(pr->second[1]);
        if (detail::Reader(base, size).has(poff, plen)) {
            const Dict priv = parse_dict(base + poff, plen);
            if (const auto s = priv.ops.find(19); s != priv.ops.end() && !s->second.empty()) cff_subrs_ = poff + offset_of(s->second[0], 0);
            if (const auto w = priv.ops.find(20); w != priv.ops.end() && !w->second.empty()) cff_default_width_ = w->second[0];
            if (const auto w = priv.ops.find(21); w != priv.ops.end() && !w->second.empty()) cff_nominal_width_ = w->second[0];
        }
    }
    cff_fdselect_ = cff_fdarray_ = 0;
    cff_fd_subrs_.clear();
    if (const auto ros = top.ops.find(1230); ros != top.ops.end()) {  // CID-keyed
        if (const auto fs = top.ops.find(1237); fs != top.ops.end() && !fs->second.empty()) cff_fdselect_ = offset_of(fs->second[0], 0);
        if (const auto fa = top.ops.find(1236); fa != top.ops.end() && !fa->second.empty()) cff_fdarray_ = offset_of(fa->second[0], 0);
        Index fds;
        if (cff_fdarray_ != 0 && read_index(base, size, cff_fdarray_, fds)) {
            for (std::uint32_t i = 0; i < fds.count; ++i) {
                const std::uint8_t* fp; std::uint32_t flen;
                std::uint32_t subrs = 0;
                if (index_item(fds, i, fp, flen, base)) {
                    const Dict fd = parse_dict(fp, flen);
                    if (const auto pr = fd.ops.find(18); pr != fd.ops.end() && pr->second.size() == 2) {
                        const std::uint32_t plen = offset_of(pr->second[0]), poff = offset_of(pr->second[1]);
                        if (detail::Reader(base, size).has(poff, plen)) { const Dict priv = parse_dict(base + poff, plen); if (const auto s = priv.ops.find(19); s != priv.ops.end() && !s->second.empty()) subrs = poff + offset_of(s->second[0], 0); }
                    }
                }
                cff_fd_subrs_.push_back(subrs);
            }
        }
    }
    Index chars;
    if (!read_index(base, size, cff_charstrings_, chars)) { error = "cff: bad charstrings index"; return false; }
    if (glyph_count_ == 0 || glyph_count_ > chars.count) glyph_count_ = static_cast<std::uint16_t>(chars.count);
    return true;
}

bool Font::cff_outline(std::uint16_t glyph, GlyphOutline& out, std::size_t* work) const {
    const Table* cff = table("CFF ");
    const std::uint8_t* base = buffers_->data.data() + cff->offset;
    const std::size_t size = cff->length;
    Index chars, gsubrs, subrs;
    if (!read_index(base, size, cff_charstrings_, chars) || !read_index(base, size, cff_gsubrs_, gsubrs)) return false;
    std::uint32_t subrs_at = cff_subrs_;
    if (cff_fdselect_ != 0 && !cff_fd_subrs_.empty()) {
        // FDSelect formats 0 and 3
        const std::size_t fs_at = cff_fdselect_;
        const std::uint8_t* fs = base + (fs_at < size ? fs_at : 0);
        std::uint32_t fd = 0;
        if (fs_at < size) {
            if (fs[0] == 0) { if (fs_at + 1 + glyph < size) fd = fs[1 + glyph]; }
            else if (fs[0] == 3 && fs_at + 3 <= size) {
                const std::uint16_t nr = static_cast<std::uint16_t>(fs[1] << 8 | fs[2]);
                for (std::uint16_t r = 0; r < nr && fs_at + 3 + static_cast<std::size_t>(r) * 3 + 5 <= size; ++r) { const std::uint16_t first = static_cast<std::uint16_t>(fs[3 + r * 3] << 8 | fs[4 + r * 3]), next = static_cast<std::uint16_t>(fs[6 + r * 3] << 8 | fs[7 + r * 3]); if (glyph >= first && glyph < next) { fd = fs[5 + r * 3]; break; } }
            }
        }
        if (fd < cff_fd_subrs_.size()) subrs_at = cff_fd_subrs_[fd];
    }
    const bool has_subrs = subrs_at != 0 && read_index(base, size, subrs_at, subrs);
    const std::uint8_t* cs;
    std::uint32_t clen;
    if (!index_item(chars, glyph, cs, clen, base)) return false;
    T2 t;
    t.base = base; t.size = size; t.gsubrs = &gsubrs; t.subrs = has_subrs ? &subrs : nullptr; t.out = &out;
    GlyphOutline raw;
    t.out = &raw;
    const bool ok = t.run(cs, clen);
    if (work != nullptr) *work += (kMaxCharstringWork - t.work) + raw.contours.size() * kContourDecodeWork;
    if (!ok || t.overflow) return false;
    if (t.open) t.close();
    // apply the font matrix scaled to units per em (CFF fonts declare 1/1000 by default)
    const float scale = static_cast<float>(upem_);
    for (auto& contour : raw.contours) for (GlyphPoint& p : contour) { const float x = p.x, y = p.y; p.x = (cff_matrix_[0] * x + cff_matrix_[2] * y + cff_matrix_[4]) * scale; p.y = (cff_matrix_[1] * x + cff_matrix_[3] * y + cff_matrix_[5]) * scale; }
    out.contours = std::move(raw.contours);
    out.cubic = true;
    return true;
}

}  // namespace jage::assets
