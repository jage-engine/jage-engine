#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <span>
#include <string>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/assets/font.hpp"
#include "jage/assets/glyph_list.hpp"
#include "jage/assets/glyph_pages.hpp"
#include "jage/core/sha256.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/test/test.hpp"

namespace a = jage::assets;
namespace p = jage::platform;

namespace {
std::string fixtures() { std::string d; if (p::get_env("JAGE_ASSETS_FIXTURES", d)) return d; return p::normalize(p::join(p::executable_directory(), "../../../engine/assets/tests/fixtures")); }
std::string library() { std::string d; if (p::get_env("JAGE_FONT_LIBRARY", d)) return d; return p::normalize(p::join(p::executable_directory(), "../../../share/jage/fonts")); }
bool load(const std::string& path, a::Font& f, std::vector<std::uint8_t>& bytes) {
    std::string error;
    if (!p::read_file(path, bytes)) { std::printf("    missing %s\n", path.c_str()); return false; }
    if (!f.load(bytes, error)) { std::printf("    %s: %s\n", path.c_str(), error.c_str()); return false; }
    return true;
}
std::vector<std::uint16_t> latin1(const a::Font& f, const std::vector<std::uint8_t>& bytes, std::u32string extra = {}, std::string script = "DFLT") {
    std::vector<a::GlyphRun> runs;
    if (!extra.empty()) runs.push_back(a::GlyphRun{std::move(extra), std::move(script), "", true});
    return a::glyph_set_list(f, a::glyph_font_id(jage::core::sha256(bytes)), false, {}, runs);
}
}  // namespace

// Every field of the key changes it; the colour size and format only count for a font with colour glyphs.
JAGE_TEST(glyph_pages, each_key_field_changes_the_key) {
    const jage::core::Sha256 font = jage::core::sha256("font"), other = jage::core::sha256("other");
    const std::vector<std::uint16_t> list{3, 5, 9}, longer{3, 5, 9, 10};
    const a::GlyphPageParams base;
    const jage::core::Sha256 k = a::glyph_pages_key(font, 0, false, list, base);
    a::GlyphPageParams sdf = base, radius = base, page = base, colour = base;
    sdf.sdf_size = 32.001f;
    radius.radius = 4.5f;
    page.page_size = 2048;
    colour.color_size = 72;
    JAGE_CHECK(!(a::glyph_pages_key(other, 0, false, list, base) == k));
    JAGE_CHECK(!(a::glyph_pages_key(font, 1, false, list, base) == k));
    JAGE_CHECK(!(a::glyph_pages_key(font, 0, false, longer, base) == k));
    JAGE_CHECK(!(a::glyph_pages_key(font, 0, false, list, sdf) == k));
    JAGE_CHECK(!(a::glyph_pages_key(font, 0, false, list, radius) == k));
    JAGE_CHECK(!(a::glyph_pages_key(font, 0, false, list, page) == k));
    JAGE_CHECK(!(a::glyph_pages_key(font, 0, true, list, base) == k));
    JAGE_CHECK(!(a::glyph_pages_key(font, 0, true, list, colour) == a::glyph_pages_key(font, 0, true, list, base)));
    JAGE_CHECK(a::glyph_pages_key(font, 0, false, list, colour) == k);
    // the encoder version and the set's format enter as these inputs: a change of either is a new key
    a::DerivationKey same;
    same.input("font", font);
    same.input("face", std::uint64_t{0});
    same.input("encoder", "jage-glyph-pages");
    same.input("version", static_cast<std::uint64_t>(a::kGlyphPageEncoderVersion));
    same.input("format", static_cast<std::uint64_t>(a::kGlyphPageFormat));
    same.input("sdf_size", std::uint64_t{0x42000000});
    same.input("radius", std::uint64_t{0x40800000});
    same.input("page_size", std::uint64_t{1024});
    same.input("glyphs", a::glyph_list_hash(list));
    a::DerivationKey other_cap = same;
    same.input("max_sdf_pages", std::uint64_t{a::kGlyphSetMaxSdfPages});
    same.input("max_color_pages", std::uint64_t{a::kGlyphSetMaxColorPages});
    // the page caps cut a list, so a changed cap is a new key
    other_cap.input("max_sdf_pages", std::uint64_t{a::kGlyphSetMaxSdfPages + 1});
    other_cap.input("max_color_pages", std::uint64_t{a::kGlyphSetMaxColorPages});
    JAGE_CHECK(same.finish() == k && !(other_cap.finish() == k) && a::kGlyphPageFormat == 1 && a::kGlyphPageEncoderVersion == 6);
}

// A set reads back as written, every glyph's rectangle inside its page, the glyphs placed in ascending id, colour glyphs on RGBA pages.
JAGE_TEST(glyph_pages, a_set_reads_back_as_written_with_its_glyphs_in_ascending_order) {
    a::Font f;
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(load(p::join(p::join(fixtures(), "font"), "Roboto-Regular.ttf"), f, bytes));
    const std::vector<std::uint16_t> list = latin1(f, bytes);
    a::GlyphPageSet set;
    std::string error;
    a::GlyphPageParams small;
    small.page_size = 128;  // several pages
    JAGE_CHECK(a::build_glyph_pages(f, jage::core::sha256(bytes), 0, list, small, set, error));
    JAGE_CHECK(set.records.size() == list.size() && set.pages.size() >= 3 && set.font_glyphs == f.glyph_count());
    std::size_t empty = 0;
    for (std::size_t i = 1; i < set.records.size(); ++i) {
        const a::GlyphPageRecord& r = set.records[i];
        const a::GlyphPageRecord& q = set.records[i - 1];
        JAGE_CHECK(q.glyph < r.glyph);
        if (r.page == a::kGlyphNoPage) { ++empty; continue; }
        if (q.page != a::kGlyphNoPage) JAGE_CHECK(q.page < r.page || (q.page == r.page && (q.y < r.y || (q.y == r.y && q.x < r.x))));
        JAGE_CHECK(std::size_t{r.x} + r.width <= 128 && std::size_t{r.y} + r.height <= std::size_t{set.pages[r.page].used_rows()} && r.advance > 0);
    }
    JAGE_CHECK(empty >= 1 && set.find(f.glyph_index(' '))->page == a::kGlyphNoPage);
    const std::vector<std::uint8_t> written = a::write_glyph_pages(set);
    a::GlyphPageSet again;
    JAGE_CHECK(a::read_glyph_pages(written, again, error) && a::write_glyph_pages(again) == written);
    // no time, path or name in the bytes
    const std::string text(written.begin(), written.end());
    JAGE_CHECK(text.find(fixtures()) == std::string::npos && text.find("Roboto") == std::string::npos);
    // a colour face: its colour glyphs on RGBA pages at the colour size, the key carries the colour fields
    a::Font emoji;
    std::vector<std::uint8_t> emoji_bytes;
    JAGE_CHECK(load(p::join(library(), "Noto-COLRv1.ttf"), emoji, emoji_bytes));
    std::vector<std::uint16_t> faces{emoji.glyph_index(0x1F600), emoji.glyph_index(0x1F680), emoji.glyph_index('#')};
    std::sort(faces.begin(), faces.end());
    a::GlyphPageSet colour;
    JAGE_CHECK(a::build_glyph_pages(emoji, jage::core::sha256(emoji_bytes), 0, faces, {}, colour, error));
    const a::GlyphPageRecord* grin = colour.find(emoji.glyph_index(0x1F600));
    JAGE_CHECK(grin != nullptr && grin->page != a::kGlyphNoPage && colour.pages[grin->page].kind == a::GlyphPageKind::Color && grin->width > 40 && grin->width <= 80);
    JAGE_CHECK(a::read_glyph_pages(a::write_glyph_pages(colour), again, error) && again.pages.size() == colour.pages.size());
}

// The writer's own sets (the default faces, Han and colour sets of several pages, the test fonts) meet the reader's page bounds.
JAGE_TEST(glyph_pages, the_writers_sets_meet_the_readers_page_bounds) {
    struct Case { std::string path; std::uint32_t page_size; std::u32string extra; std::string script; bool whole; };
    std::vector<Case> cases;
    for (const std::string_view file : a::default_face_files()) cases.push_back({p::join(library(), std::string(file)), a::kGlyphPageSize, U"", "DFLT", false});
    std::u32string han, emoji;
    {
        a::Font cjk, colour;
        std::vector<std::uint8_t> b;
        JAGE_CHECK(load(p::join(library(), "NotoSansSC-Regular.otf"), cjk, b) && load(p::join(library(), "Noto-COLRv1.ttf"), colour, b));
        for (char32_t c = 0x4E00; han.size() < 1300; ++c) if (cjk.glyph_index(static_cast<std::uint32_t>(c)) != 0) han.push_back(c);
        for (char32_t c = 0x1F300; emoji.size() < 300 && c < 0x1FB00; ++c) {
            const std::uint16_t g = colour.glyph_index(static_cast<std::uint32_t>(c));
            if (g != 0 && colour.has_color_glyph(g)) emoji.push_back(c);
        }
    }
    cases.push_back({p::join(library(), "NotoSansSC-Regular.otf"), a::kGlyphPageSize, han, "Hani", false});
    cases.push_back({p::join(library(), "Noto-COLRv1.ttf"), a::kGlyphPageSize, emoji, "DFLT", false});
    cases.push_back({p::join(p::join(fixtures(), "font"), "Roboto-Regular.ttf"), a::kGlyphPageSize, U"", "DFLT", false});
    cases.push_back({p::join(p::join(fixtures(), "font"), "Roboto-Regular.ttf"), 128, U"", "DFLT", false});
    cases.push_back({p::normalize(p::join(fixtures(), "../../../ui/tests/fixtures/fonts/NotoSansHebrew.ttf")), a::kGlyphPageSize, U"", "DFLT", true});
    std::uint32_t most_sdf = 0, most_colour = 0;
    for (const Case& c : cases) {
        a::Font f;
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(load(c.path, f, bytes));
        const std::vector<std::uint16_t> list = c.whole ? a::glyph_set_list(f, a::glyph_font_id(jage::core::sha256(bytes)), true, {}, {}) : latin1(f, bytes, c.extra, c.script);
        a::GlyphPageParams params;
        params.page_size = c.page_size;
        a::GlyphPageSet set, back;
        std::string error;
        JAGE_CHECK(a::build_glyph_pages(f, jage::core::sha256(bytes), 0, list, params, set, error));
        std::uint32_t sdf = 0, colour = 0;
        for (const a::GlyphPageData& pg : set.pages) ++(pg.kind == a::GlyphPageKind::Color ? colour : sdf);
        const bool read = a::read_glyph_pages(a::write_glyph_pages(set), back, error);
        std::printf("    %s on %u-pixel pages: %zu glyphs, %u SDF and %u colour pages: %s\n", std::string(p::file_name(c.path)).c_str(), c.page_size, list.size(), sdf, colour, read ? "read" : error.c_str());
        JAGE_CHECK(read && sdf <= a::kGlyphSetMaxSdfPages && colour <= a::kGlyphSetMaxColorPages);
        if (c.page_size == a::kGlyphPageSize) { most_sdf = std::max(most_sdf, sdf); most_colour = std::max(most_colour, colour); }
    }
    // the rule between pages of one kind is met where it applies: sets of several pages of each kind at the default size
    JAGE_CHECK(most_sdf >= 3 && most_colour >= 2);
}

// 3.6: the bytes of a TrueType face's set and of a CFF face's set, equal on every platform of the night.
JAGE_TEST(glyph_pages, the_digests_of_a_truetype_and_a_cff_set_are_pinned) {
    struct Case { std::string path; std::u32string extra; std::string script; const char* digest; };
    const Case cases[] = {
        {p::join(p::join(fixtures(), "font"), "Roboto-Regular.ttf"), U"", "DFLT", "6c15a99f36cc31d46509105ef03af9ca19d80b5d53f1eeedb814e2fad21690c6"},
        {p::join(library(), "NotoSansSC-Regular.otf"), U"字形页面集合测试。", "Hani", "1a230e320234100cc6c96bfc01c3ea1ce5b4af0c9e894b12da591811f527a340"},
    };
    for (const Case& c : cases) {
        a::Font f;
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(load(c.path, f, bytes));
        a::GlyphPageSet set;
        std::string error;
        const std::vector<std::uint16_t> list = latin1(f, bytes, c.extra, c.script);
        JAGE_CHECK(a::build_glyph_pages(f, jage::core::sha256(bytes), 0, list, {}, set, error));
        const std::vector<std::uint8_t> written = a::write_glyph_pages(set);
        const std::string digest = jage::core::sha256(written).hex();
        std::printf("    %s (%s): %zu glyphs, %zu pages, %zu bytes, sha256 %s\n", std::string(p::file_name(c.path)).c_str(), f.cff() ? "cff" : "truetype", list.size(), set.pages.size(), written.size(), digest.c_str());
        JAGE_CHECK(digest == c.digest);
    }
}

// The cache answers a second derivation; a cached set that does not read is made again and replaced.
JAGE_TEST(glyph_pages, a_derivation_comes_from_the_cache_and_a_broken_entry_is_made_again) {
    const jage::test::TempDir dir_tmp_1("glyph-pages-cache", false);
    const std::string& dir = dir_tmp_1.path();
    a::Font f;
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(load(p::join(p::join(fixtures(), "font"), "Roboto-Regular.ttf"), f, bytes));
    const jage::core::Sha256 hash = jage::core::sha256(bytes);
    const std::vector<std::uint16_t> list = latin1(f, bytes);
    a::DerivationCache cache(dir);
    a::GlyphPageSet one, two, three;
    std::string error;
    JAGE_CHECK(a::derive_glyph_pages(cache, f, hash, 0, list, {}, one, error) && a::derive_glyph_pages(cache, f, hash, 0, list, {}, two, error));
    JAGE_CHECK(cache.misses() == 1 && cache.hits() == 1 && a::write_glyph_pages(one) == a::write_glyph_pages(two));
    const std::string file = cache.path_of(a::glyph_pages_key(hash, 0, false, list));
    JAGE_CHECK(p::write_text(file, "JAGEGPS1 broken"));
    JAGE_CHECK(a::derive_glyph_pages(cache, f, hash, 0, list, {}, three, error) && a::write_glyph_pages(three) == a::write_glyph_pages(one));
    std::vector<std::uint8_t> stored;
    JAGE_CHECK(p::read_file(file, stored) && stored == a::write_glyph_pages(one));
    (void)p::remove_directory(dir);
}

// A cached set shorter than its list is taken only as the list's cut at a page cap: a header-only set under the key is made again.
JAGE_TEST(glyph_pages, a_cached_set_shorter_than_its_list_without_a_full_kind_is_made_again) {
    const jage::test::TempDir dir_tmp_2("glyph-pages-short-cache", false);
    const std::string& dir = dir_tmp_2.path();
    a::Font f;
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(load(p::join(p::join(fixtures(), "font"), "Roboto-Regular.ttf"), f, bytes));
    const jage::core::Sha256 hash = jage::core::sha256(bytes);
    const std::vector<std::uint16_t> list = latin1(f, bytes);
    a::DerivationCache cache(dir);
    a::GlyphPageSet whole, empty, taken;
    std::string error;
    JAGE_CHECK(a::derive_glyph_pages(cache, f, hash, 0, list, {}, whole, error) && whole.records.size() == list.size());
    // the right font, face and glyph count, no record and no page, written over the entry of the key
    empty.font_hash = hash;
    empty.face = 0;
    empty.font_glyphs = f.glyph_count();
    empty.page_size = whole.page_size;
    const std::string file = cache.path_of(a::glyph_pages_key(hash, 0, false, list));
    JAGE_CHECK(p::write_file(file, a::write_glyph_pages(empty)));
    a::GlyphPageKind full = a::GlyphPageKind::Sdf;
    JAGE_CHECK(!a::glyph_set_cut(f, empty, list, {}, full));
    JAGE_CHECK(a::derive_glyph_pages(cache, f, hash, 0, list, {}, taken, error));
    std::printf("    a header-only set under the key: %zu of %zu glyphs taken after the derivation\n", taken.records.size(), list.size());
    JAGE_CHECK(taken.records.size() == list.size() && a::write_glyph_pages(taken) == a::write_glyph_pages(whole));
    (void)p::remove_directory(dir);
}

// A small project font derives whole; a larger one its recorded glyphs, the shaped runs and Latin-1; a list's other fonts stay out.
JAGE_TEST(glyph_list, a_set_list_takes_the_recorded_glyphs_the_runs_and_latin_1) {
    a::Font cjk;
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(load(p::join(library(), "NotoSansSC-Regular.otf"), cjk, bytes));
    const std::uint64_t id = a::glyph_font_id(jage::core::sha256(bytes));
    JAGE_CHECK(!a::glyph_set_whole(cjk) && cjk.glyph_count() > a::kGlyphWholeFontLimit);
    const std::vector<a::GlyphUse> recorded{{id - 1, 25000}, {id, 30000}, {id, 30001}, {id + 1, 25001}};
    const a::GlyphRun run{U"中文", "Hani", "ZHS ", true};
    const std::vector<std::uint16_t> list = a::glyph_set_list(cjk, id, false, recorded, std::span<const a::GlyphRun>(&run, 1));
    const auto has = [&](std::uint16_t g) { return std::binary_search(list.begin(), list.end(), g); };
    JAGE_CHECK(std::is_sorted(list.begin(), list.end()) && std::adjacent_find(list.begin(), list.end()) == list.end());
    JAGE_CHECK(has(30000) && has(30001) && !has(25000) && !has(25001));
    JAGE_CHECK(has(cjk.glyph_index(0x4E2D)) && has(cjk.glyph_index(0x6587)) && has(cjk.glyph_index('A')) && has(cjk.glyph_index(0xE9)) && !has(cjk.glyph_index(0x5B57)));
    std::printf("    NotoSansSC: %u glyphs, the list %zu\n", cjk.glyph_count(), list.size());
    const std::vector<std::uint16_t> whole = a::glyph_set_list(cjk, id, true, {}, {});
    JAGE_CHECK(whole.size() + 1 == std::size_t{cjk.glyph_count()} && whole.front() == 1);
}

// The recorded list: written sorted, read back, merged as a union, records of a font no longer in the project dropped.
JAGE_TEST(glyph_list, the_recorded_list_reads_back_merges_and_drops_unknown_fonts) {
    const std::vector<a::GlyphUse> x{{1, 5}, {1, 9}, {7, 2}}, y{{1, 9}, {3, 4}, {7, 1}};
    const std::vector<a::GlyphUse> both = a::merge_glyph_lists(x, y);
    JAGE_CHECK((both == std::vector<a::GlyphUse>{{1, 5}, {1, 9}, {3, 4}, {7, 1}, {7, 2}}));
    std::vector<a::GlyphUse> back;
    std::string error;
    const std::vector<std::uint8_t> bytes = a::write_glyph_list(both);
    JAGE_CHECK(bytes.size() == 12 + 5 * 12 && a::read_glyph_list(bytes, back, error) && back == both);
    const std::vector<std::uint64_t> fonts{1, 7};
    JAGE_CHECK((a::keep_glyph_fonts(both, fonts) == std::vector<a::GlyphUse>{{1, 5}, {1, 9}, {7, 1}, {7, 2}}));
    JAGE_CHECK(a::read_glyph_list(a::write_glyph_list({}), back, error) && back.empty());
}

// The per-user list holds 2,048 records; the glyphs drawn longest ago go first; each record keeps the start that drew it last.
JAGE_TEST(glyph_list, the_user_list_keeps_the_bound_and_drops_the_oldest) {
    a::GlyphUserList list;
    std::vector<a::GlyphUse> first, second;
    for (std::uint16_t g = 1; g <= 2000; ++g) first.push_back({5, g});
    a::record_glyph_start(list, first);
    JAGE_CHECK(list.start == 1 && list.records.size() == 2000 && list.records.front().last_start == 1);
    for (std::uint16_t g = 1001; g <= 1100; ++g) second.push_back({9, g});
    second.push_back({5, 1500});
    a::record_glyph_start(list, second);
    // 2,101 records: the 52 of start 1 with the largest uses go, glyph 1500 of font 5 stays (drawn again)
    JAGE_CHECK(list.start == 2 && list.records.size() == a::kGlyphUserListBound);
    JAGE_CHECK(std::is_sorted(list.records.begin(), list.records.end(), [](const a::GlyphUserRecord& l, const a::GlyphUserRecord& r) { return l.use < r.use; }));
    const auto find = [&](a::GlyphUse u) { for (const a::GlyphUserRecord& r : list.records) if (r.use == u) return static_cast<int>(r.last_start); return 0; };
    JAGE_CHECK(find({5, 1500}) == 2 && find({9, 1050}) == 2 && find({5, 1}) == 1 && find({5, 1948}) == 1 && find({5, 1949}) == 0 && find({5, 2000}) == 0);
    a::GlyphUserList back;
    std::string error;
    JAGE_CHECK(a::read_glyph_user_list(a::write_glyph_user_list(list), back, error) && back.start == 2 && back.records == list.records);
    // a start number at its end renumbers the list by age
    list.start = 0xFFFFFFFFu;
    for (a::GlyphUserRecord& r : list.records) r.last_start = r.use.font == 9 ? 0xFFFFFFFFu : 0xFFFFFFF0u;
    a::record_glyph_start(list, std::vector<a::GlyphUse>{{9, 1001}});
    JAGE_CHECK(list.start == 3 && find({9, 1001}) == 3 && find({9, 1002}) == 2 && find({5, 1}) == 1);
}

// A list over the page caps: the set takes its first glyphs, ascending glyph id, up to the caps, the same bytes every time.
JAGE_TEST(glyph_pages, a_list_over_the_page_cap_takes_its_first_glyphs_up_to_the_cap) {
    a::Font f;
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(load(p::normalize(p::join(fixtures(), "../../../ui/tests/fixtures/fonts/NotoSansHebrew.ttf")), f, bytes));
    const std::vector<std::uint16_t> list = a::glyph_set_list(f, a::glyph_font_id(jage::core::sha256(bytes)), true, {}, {});
    a::GlyphPageParams small;
    small.page_size = 64;  // a few glyphs a page: the cap is reached cheaply
    a::GlyphPageSet one, two;
    std::string error;
    JAGE_CHECK(a::build_glyph_pages(f, jage::core::sha256(bytes), 0, list, small, one, error) && a::build_glyph_pages(f, jage::core::sha256(bytes), 0, list, small, two, error));
    std::size_t sdf = 0;
    for (const a::GlyphPageData& pg : one.pages) sdf += pg.kind == a::GlyphPageKind::Sdf ? 1u : 0u;
    bool prefix = one.records.size() < list.size();
    for (std::size_t i = 0; prefix && i < one.records.size(); ++i) prefix = one.records[i].glyph == list[i];
    a::GlyphPageSet back;
    const std::vector<std::uint8_t> written = a::write_glyph_pages(one);
    std::printf("    %zu glyphs listed, %zu taken on %zu SDF pages of 64: %s\n", list.size(), one.records.size(), sdf, a::glyph_cap_warning("NotoSansHebrew.ttf", one.records.size(), list.size(), a::GlyphPageKind::Sdf).c_str());
    JAGE_CHECK(prefix && sdf == a::kGlyphSetMaxSdfPages && written == a::write_glyph_pages(two) && a::read_glyph_pages(written, back, error));
    // the cut names the kind that stood at its cap, and only that kind's cap
    a::GlyphPageKind full = a::GlyphPageKind::Color;
    const std::string warning = a::glyph_cap_warning("NotoSansHebrew.ttf", one.records.size(), list.size(), a::GlyphPageKind::Sdf);
    JAGE_CHECK(a::glyph_set_cut(f, one, list, small, full) && full == a::GlyphPageKind::Sdf);
    JAGE_CHECK(warning.find("as many as 16 SDF pages hold") != std::string::npos && warning.find("colour") == std::string::npos);
}
