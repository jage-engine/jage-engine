#include "jage/assets/glyph_list.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <limits>
#include <string>
#include <utility>
#include <vector>

#include "jage/assets/glyph_pages.hpp"

namespace jage::assets {
namespace {

constexpr char kListMagic[8] = {'J', 'A', 'G', 'E', 'G', 'L', 'L', '1'};
constexpr char kUserMagic[8] = {'J', 'A', 'G', 'E', 'G', 'L', 'U', '1'};
constexpr std::size_t kListRecord = 8 + 2 + 2, kUserRecord = 8 + 2 + 2 + 4;

void put16(std::vector<std::uint8_t>& o, std::uint32_t v) { o.push_back(static_cast<std::uint8_t>(v)); o.push_back(static_cast<std::uint8_t>(v >> 8)); }
void put32(std::vector<std::uint8_t>& o, std::uint32_t v) { put16(o, v & 0xFFFFu); put16(o, v >> 16); }
void put64(std::vector<std::uint8_t>& o, std::uint64_t v) { put32(o, static_cast<std::uint32_t>(v)); put32(o, static_cast<std::uint32_t>(v >> 32)); }
std::uint16_t get16(const std::uint8_t* p) { return static_cast<std::uint16_t>(p[0] | p[1] << 8); }
std::uint32_t get32(const std::uint8_t* p) { return get16(p) | static_cast<std::uint32_t>(get16(p + 2)) << 16; }
std::uint64_t get64(const std::uint8_t* p) { return get32(p) | static_cast<std::uint64_t>(get32(p + 4)) << 32; }

// The use at `p` (12 bytes: font, glyph, a zero pad); false for glyph 0 or a pad that is not 0.
bool read_use(const std::uint8_t* p, GlyphUse& u) {
    u.font = get64(p);
    u.glyph = get16(p + 8);
    return u.glyph != 0 && get16(p + 10) == 0;
}

}  // namespace

std::uint64_t glyph_font_id(const core::Sha256& font_hash) noexcept { return get64(font_hash.bytes.data()); }

std::vector<std::uint8_t> write_glyph_list(std::span<const GlyphUse> sorted) {
    std::vector<std::uint8_t> out(kListMagic, kListMagic + 8);
    out.reserve(12 + sorted.size() * kListRecord);
    put32(out, static_cast<std::uint32_t>(sorted.size()));
    for (const GlyphUse& u : sorted) { put64(out, u.font); put16(out, u.glyph); put16(out, 0); }
    return out;
}

bool read_glyph_list(std::span<const std::uint8_t> bytes, std::vector<GlyphUse>& out, std::string& error) {
    out.clear();
    if (bytes.size() < 12 || std::memcmp(bytes.data(), kListMagic, 8) != 0) { error = "is not a glyph list"; return false; }
    const std::uint32_t n = get32(bytes.data() + 8);
    if (n != (bytes.size() - 12) / kListRecord || (bytes.size() - 12) % kListRecord != 0) { error = "holds " + std::to_string(n) + " records in " + std::to_string(bytes.size() - 12) + " bytes"; return false; }
    out.resize(n);
    for (std::uint32_t i = 0; i < n; ++i) {
        if (!read_use(bytes.data() + 12 + static_cast<std::size_t>(i) * kListRecord, out[i])) { error = "record " + std::to_string(i) + " names glyph 0 or has a pad that is not 0"; return false; }
        if (i > 0 && !(out[i - 1] < out[i])) { error = "record " + std::to_string(i) + " is not in ascending order"; return false; }
    }
    return true;
}

std::vector<GlyphUse> merge_glyph_lists(std::span<const GlyphUse> a, std::span<const GlyphUse> b) {
    std::vector<GlyphUse> out;
    out.reserve(a.size() + b.size());
    std::set_union(a.begin(), a.end(), b.begin(), b.end(), std::back_inserter(out));
    return out;
}

std::vector<GlyphUse> keep_glyph_fonts(std::span<const GlyphUse> list, std::span<const std::uint64_t> fonts) {
    std::vector<GlyphUse> out;
    for (const GlyphUse& u : list) if (std::find(fonts.begin(), fonts.end(), u.font) != fonts.end()) out.push_back(u);
    return out;
}

std::vector<std::uint8_t> write_glyph_user_list(const GlyphUserList& list) {
    std::vector<std::uint8_t> out(kUserMagic, kUserMagic + 8);
    out.reserve(16 + list.records.size() * kUserRecord);
    put32(out, list.start);
    put32(out, static_cast<std::uint32_t>(list.records.size()));
    for (const GlyphUserRecord& r : list.records) { put64(out, r.use.font); put16(out, r.use.glyph); put16(out, 0); put32(out, r.last_start); }
    return out;
}

bool read_glyph_user_list(std::span<const std::uint8_t> bytes, GlyphUserList& out, std::string& error) {
    out = GlyphUserList{};
    if (bytes.size() < 16 || std::memcmp(bytes.data(), kUserMagic, 8) != 0) { error = "is not a glyph user list"; return false; }
    out.start = get32(bytes.data() + 8);
    const std::uint32_t n = get32(bytes.data() + 12);
    if (n > kGlyphUserListBound) { error = "holds " + std::to_string(n) + " records, more than " + std::to_string(kGlyphUserListBound); return false; }
    if (bytes.size() - 16 != static_cast<std::size_t>(n) * kUserRecord) { error = "holds " + std::to_string(n) + " records in " + std::to_string(bytes.size() - 16) + " bytes"; return false; }
    out.records.resize(n);
    for (std::uint32_t i = 0; i < n; ++i) {
        const std::uint8_t* p = bytes.data() + 16 + static_cast<std::size_t>(i) * kUserRecord;
        GlyphUserRecord& r = out.records[i];
        if (!read_use(p, r.use)) { error = "record " + std::to_string(i) + " names glyph 0 or has a pad that is not 0"; return false; }
        r.last_start = get32(p + 12);
        if (r.last_start == 0 || r.last_start > out.start) { error = "record " + std::to_string(i) + " was drawn by start " + std::to_string(r.last_start) + " of " + std::to_string(out.start); return false; }
        if (i > 0 && !(out.records[i - 1].use < r.use)) { error = "record " + std::to_string(i) + " is not in ascending order"; return false; }
    }
    return true;
}

void record_glyph_start(GlyphUserList& list, std::span<const GlyphUse> drawn) {
    if (list.start == std::numeric_limits<std::uint32_t>::max()) {
        std::vector<GlyphUserRecord*> by_age;
        for (GlyphUserRecord& r : list.records) by_age.push_back(&r);
        std::stable_sort(by_age.begin(), by_age.end(), [](const GlyphUserRecord* a, const GlyphUserRecord* b) { return a->last_start < b->last_start; });
        std::uint32_t number = 0, previous = 0;
        for (GlyphUserRecord* r : by_age) { if (number == 0 || r->last_start != previous) { previous = r->last_start; ++number; } r->last_start = number; }
        list.start = number;
    }
    const std::uint32_t start = ++list.start;
    std::vector<GlyphUse> now(drawn.begin(), drawn.end());
    std::sort(now.begin(), now.end());
    now.erase(std::unique(now.begin(), now.end()), now.end());
    std::erase_if(now, [](const GlyphUse& u) { return u.glyph == 0; });
    std::vector<GlyphUserRecord> merged;
    merged.reserve(list.records.size() + now.size());
    std::size_t i = 0, j = 0;
    while (i < list.records.size() || j < now.size()) {
        if (j == now.size() || (i < list.records.size() && list.records[i].use < now[j])) merged.push_back(list.records[i++]);
        else if (i == list.records.size() || now[j] < list.records[i].use) merged.push_back(GlyphUserRecord{now[j++], start});
        else { merged.push_back(GlyphUserRecord{now[j++], start}); ++i; }
    }
    if (merged.size() > kGlyphUserListBound) {
        // the records kept: the latest starts first, among equals the smaller use
        std::vector<std::size_t> order(merged.size());
        for (std::size_t k = 0; k < order.size(); ++k) order[k] = k;
        std::sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) { return merged[a].last_start != merged[b].last_start ? merged[a].last_start > merged[b].last_start : merged[a].use < merged[b].use; });
        order.resize(kGlyphUserListBound);
        std::sort(order.begin(), order.end());
        std::vector<GlyphUserRecord> kept;
        kept.reserve(order.size());
        for (const std::size_t k : order) kept.push_back(merged[k]);
        merged = std::move(kept);
    }
    list.records = std::move(merged);
}

bool glyph_set_whole(const Font& font) noexcept { return font.pixel_cell() <= 0 && !font.has_color() && font.glyph_count() <= kGlyphWholeFontLimit; }

std::vector<std::uint16_t> glyph_set_list(const Font& font, std::uint64_t font_id, bool whole, std::span<const GlyphUse> recorded, std::span<const GlyphRun> runs) {
    std::vector<std::uint16_t> out;
    const std::uint32_t count = font.glyph_count();
    if (font.pixel_cell() > 0 || count < 2) return out;
    if (whole) {
        out.reserve(count - 1);
        for (std::uint32_t g = 1; g < count; ++g) out.push_back(static_cast<std::uint16_t>(g));
        return out;
    }
    const auto add = [&](std::uint32_t g) { if (g != 0 && g < count) out.push_back(static_cast<std::uint16_t>(g)); };
    const GlyphUse low{font_id, 0};
    for (auto it = std::lower_bound(recorded.begin(), recorded.end(), low); it != recorded.end() && it->font == font_id; ++it) add(it->glyph);
    for (std::uint32_t cp = 0x20; cp <= 0xFF; ++cp) add(font.glyph_index(cp));
    std::vector<ShapedGlyph> shaped;
    for (const GlyphRun& run : runs) {
        for (const char32_t c : run.text) add(font.glyph_index(static_cast<std::uint32_t>(c)));
        for (int pass = 0; pass < (run.language.empty() ? 1 : 2); ++pass) {
            ShapeOptions o;
            o.script = run.script;
            o.language = pass == 0 ? std::string() : run.language;
            o.substitution = run.substitution;
            if (font.shape(std::span<const char32_t>(run.text.data(), run.text.size()), o, shaped)) for (const ShapedGlyph& g : shaped) add(g.glyph);
        }
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

}  // namespace jage::assets
