#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "jage/assets/font.hpp"
#include "jage/assets/glyph_list.hpp"
#include "jage/assets/glyph_pages.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/sha256.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"
#include "jage/ui/canvas.hpp"
#include "jage/ui/document.hpp"
#include "jage/ui/glyph_sets.hpp"
#include "jage/ui/painter.hpp"
#include "jage/ui/text_layout.hpp"

namespace ui = jage::ui;
namespace a = jage::assets;
namespace p = jage::platform;

namespace {

std::vector<std::uint8_t> roboto_bytes() {
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(p::read_file(std::string(JAGE_UI_FIXTURES) + "/../../../assets/tests/fixtures/font/Roboto-Regular.ttf", bytes));
    return bytes;
}

// Roboto as a project face, its Latin-1 page set taken when `with_set`; `clock` set before any layout.
std::shared_ptr<ui::FontSet> roboto_set(ui::GlyphClock clock, bool with_set, bool defaults = false) {
    auto set = std::make_shared<ui::FontSet>();
    set->set_clock(clock);
    const std::vector<std::uint8_t> bytes = roboto_bytes();
    auto font = std::make_shared<a::Font>();
    std::string error;
    JAGE_CHECK(font->load(bytes, error));
    const std::size_t face = set->add_font("Roboto", font, 32);
    set->face(face).set_font_hash(jage::core::sha256(bytes));
    if (with_set) {
        const std::vector<std::uint16_t> list = a::glyph_set_list(*font, a::glyph_font_id(jage::core::sha256(bytes)), false, {}, {});
        a::GlyphPageSet pages;
        JAGE_CHECK(a::build_glyph_pages(*font, jage::core::sha256(bytes), 0, list, {}, pages, error) && set->face(face).adopt_pages(pages, error));
    }
    if (defaults) JAGE_CHECK(ui::load_default_fonts(*set, error));
    return set;
}

ui::TextStyle style(float size = 20) {
    ui::TextStyle st;
    st.font_size = size;
    st.font_family = "Roboto";
    return st;
}

// A fixed clock's layout leaves its misses to settle(): the layout after the settle has every quad.
ui::TextBlock settled_layout(std::string_view text, const ui::TextStyle& st, ui::FontSet& set) {
    const ui::TextBlock first = ui::layout_text(text, st, set);
    if (first.pending_glyphs == 0) return first;
    set.settle();
    return ui::layout_text(text, st, set);
}

// Every page of face 0 of both sets, byte for byte.
bool same_pages(const ui::FontSet& x, const ui::FontSet& y) {
    std::vector<std::vector<std::uint8_t>> px, py;
    x.face(0).visit_pages([&](std::size_t, const ui::GlyphPage& pg) { px.push_back(pg.pixels); });
    y.face(0).visit_pages([&](std::size_t, const ui::GlyphPage& pg) { py.push_back(pg.pixels); });
    return !px.empty() && px == py;
}

struct Pool {
    explicit Pool(unsigned workers) : on(workers > 0) { if (on) jage::jobs::start(workers); }
    ~Pool() { if (on) jage::jobs::stop(); }
    Pool(const Pool&) = delete;
    Pool& operator=(const Pool&) = delete;
    bool on;
};

}  // namespace

// A face whose file changed takes the new font in its place: its glyphs and pages start anew, a raster of the old font that is still on its
// way is not placed in them, and a text lays out as in a set that began with the new font.
JAGE_TEST(glyph_jobs, a_face_whose_file_changed_takes_the_new_font_in_its_place) {
    const Pool pool(2);
    const std::string fixtures = std::string(JAGE_UI_FIXTURES) + "/../../../assets/tests/fixtures/font/";
    const auto file_set = [&](const char* file) {
        auto set = std::make_shared<ui::FontSet>();
        set->set_clock(ui::GlyphClock::Wall);
        std::string error;
        JAGE_CHECK(set->add_font_file("Roboto", fixtures + file, 32, error) == 0);
        return set;
    };
    const auto set = file_set("STIXGeneral.otf"), fresh = file_set("Roboto-Regular.ttf");
    (void)ui::layout_text("Hello", style(), *set);
    set->settle();
    const std::uint64_t faces = set->face_revision();
    JAGE_CHECK(set->face(0).page_count() == 1);
    (void)ui::layout_text("Quick", style(), *set);
    JAGE_CHECK(set->pending() > 0);
    const std::vector<std::uint8_t> bytes = roboto_bytes();
    auto font = std::make_shared<a::Font>();
    std::string error;
    JAGE_CHECK(font->load(bytes, error) && set->replace_font(0, font, jage::core::sha256(bytes)));
    const ui::FontFace& face = set->face(0);
    JAGE_CHECK(face.font() == font.get() && face.page_count() == 0 && set->pending() == 0 && set->face_revision() == faces + 1);
    JAGE_CHECK(face.atlas.ascender == fresh->face(0).atlas.ascender && face.atlas.descender == fresh->face(0).atlas.descender);
    // the same content again changes nothing
    JAGE_CHECK(!set->replace_font(0, font, jage::core::sha256(bytes)) && set->face_revision() == faces + 1);
    const ui::TextBlock replaced = settled_layout("Hello", style(), *set), wanted = settled_layout("Hello", style(), *fresh);
    JAGE_CHECK(replaced.pending_glyphs == 0 && replaced.width == wanted.width && replaced.height == wanted.height && same_pages(*set, *fresh));
}

// A set taken at load lays out with no raster, no file read and nothing pending, as an inline raster does.
JAGE_TEST(glyph_jobs, a_set_taken_at_load_lays_out_with_no_raster_and_no_file_read) {
    const auto wall = roboto_set(ui::GlyphClock::Wall, true);
    const auto fixed = roboto_set(ui::GlyphClock::Fixed, false);
    const ui::TextBlock b = ui::layout_text("Hello, world: caf\xC3\xA9 \xC2\xBD", style(), *wall);
    const ui::TextBlock f = settled_layout("Hello, world: caf\xC3\xA9 \xC2\xBD", style(), *fixed);
    const ui::GlyphStats s = wall->stats();
    std::printf("    from the set %llu glyphs; rasterised inline %llu, on jobs %llu, in layout %llu; fonts read in layout %llu; pending %zu\n", static_cast<unsigned long long>(s.glyphs_from_sets),
                static_cast<unsigned long long>(s.rasterised_inline), static_cast<unsigned long long>(s.rasterised_on_jobs), static_cast<unsigned long long>(s.rasterised_in_layout),
                static_cast<unsigned long long>(s.faces_read_in_layout), wall->pending());
    JAGE_CHECK(s.glyphs_from_sets > 180 && s.rasterised_inline == 0 && s.rasterised_on_jobs == 0 && s.rasterised_in_layout == 0 && s.faces_read_in_layout == 0 && wall->pending() == 0);
    JAGE_CHECK(b.pending_glyphs == 0 && !b.face_pending && b.glyphs.size() == f.glyphs.size() && b.width == f.width);
    // the same quads; each glyph's pixels equal in both pages (the set places in glyph order, the inline raster in call order)
    for (std::size_t i = 0; i < b.glyphs.size() && i < f.glyphs.size(); ++i) {
        JAGE_CHECK(b.glyphs[i].x == f.glyphs[i].x && b.glyphs[i].y == f.glyphs[i].y && b.glyphs[i].w == f.glyphs[i].w && b.glyphs[i].h == f.glyphs[i].h);
        const ui::GlyphRef gb = wall->face(0).glyph_for_id(b.glyphs[i].glyph), gf = fixed->face(0).glyph_for_id(f.glyphs[i].glyph);
        std::vector<std::uint8_t> pb, pf;
        wall->face(0).visit_pages([&](std::size_t, const ui::GlyphPage& pg) { if (pb.empty()) for (std::uint32_t r = 0; r < gb.glyph->height; ++r) pb.insert(pb.end(), pg.pixels.begin() + static_cast<std::ptrdiff_t>((gb.glyph->y + r) * pg.width + gb.glyph->x), pg.pixels.begin() + static_cast<std::ptrdiff_t>((gb.glyph->y + r) * pg.width + gb.glyph->x + gb.glyph->width)); });
        fixed->face(0).visit_pages([&](std::size_t, const ui::GlyphPage& pg) { if (pf.empty()) for (std::uint32_t r = 0; r < gf.glyph->height; ++r) pf.insert(pf.end(), pg.pixels.begin() + static_cast<std::ptrdiff_t>((gf.glyph->y + r) * pg.width + gf.glyph->x), pg.pixels.begin() + static_cast<std::ptrdiff_t>((gf.glyph->y + r) * pg.width + gf.glyph->x + gf.glyph->width)); });
        JAGE_CHECK(pb == pf);
    }
}

// A wall-clock miss goes to a job, its advance kept; settled, the pages equal an inline raster's.
JAGE_TEST(glyph_jobs, a_miss_on_a_wall_clock_is_rasterised_on_a_job_and_the_layout_keeps_its_advances) {
    const char* text = "\xCE\xA9mega \xE2\x82\xAC 5 \xCE\xB2 \xCE\xB1";  // Omega, the euro, beta, alpha: outside Latin-1
    for (const unsigned workers : {0u, 3u}) {
        const Pool pool(workers);
        const auto wall = roboto_set(ui::GlyphClock::Wall, true);
        const auto fixed = roboto_set(ui::GlyphClock::Fixed, true);
        const ui::TextBlock b = ui::layout_text(text, style(), *wall);
        const ui::TextBlock pending_fixed = ui::layout_text(text, style(), *fixed);
        // a fixed clock's layout rasterises nothing either: its misses wait for the settle before the paint
        JAGE_CHECK(pending_fixed.pending_glyphs == 4 && fixed->pending() == 4 && fixed->stats().rasterised_in_layout == 0);
        fixed->settle();
        const ui::TextBlock f = ui::layout_text(text, style(), *fixed);
        const ui::GlyphStats before = wall->stats();
        std::printf("    %u workers: pending glyphs %u, requests %zu, rasterised in layout %llu, width %.2f against %.2f\n", workers, b.pending_glyphs, wall->pending(), static_cast<unsigned long long>(before.rasterised_in_layout),
                    static_cast<double>(b.width), static_cast<double>(f.width));
        JAGE_CHECK(b.pending_glyphs == 4 && wall->pending() == 4 && before.rasterised_in_layout == 0 && before.rasterised_inline == 0 && b.width == f.width && b.height == f.height);
        std::size_t pending_quads = 0;
        for (const ui::GlyphQuad& q : b.glyphs) pending_quads += q.pending ? 1u : 0u;
        JAGE_CHECK(b.glyphs.size() == f.glyphs.size() && pending_quads == 4 && fixed->stats().rasterised_inline + fixed->stats().rasterised_on_jobs == 4);
        const std::uint64_t revision = wall->revision();
        wall->settle();
        const ui::GlyphStats after = wall->stats();
        JAGE_CHECK(wall->pending() == 0 && after.placed == 4 && wall->revision() == revision + 4 && after.rasterised_in_layout == 0);
        JAGE_CHECK(workers == 0 ? (after.rasterised_inline == 4 && after.rasterised_on_jobs == 0) : (after.rasterised_on_jobs == 4 && after.rasterised_inline == 0));
        JAGE_CHECK(same_pages(*wall, *fixed));
        const ui::TextBlock again = ui::layout_text(text, style(), *wall);
        JAGE_CHECK(again.pending_glyphs == 0 && again.glyphs.size() == f.glyphs.size() && wall->stats().rasterised_in_layout == 0);
        for (std::size_t i = 0; i < again.glyphs.size(); ++i) JAGE_CHECK(again.glyphs[i].u0 == f.glyphs[i].u0 && again.glyphs[i].v0 == f.glyphs[i].v0 && again.glyphs[i].x == f.glyphs[i].x);
    }
}

// A fallback face is read on a job; meanwhile a new text reserves one line and no width.
JAGE_TEST(glyph_jobs, a_fallback_face_is_read_on_a_job_and_a_new_text_reserves_one_line) {
    const Pool pool(2);
    const auto set = roboto_set(ui::GlyphClock::Wall, true, true);
    const std::uint64_t faces = set->face_revision();
    const ui::TextBlock b = ui::layout_text("\xE6\xBC\xA2\xE5\xAD\x97", style(20), *set);  // two Han characters: Noto Sans SC, not read yet
    const ui::GlyphStats s = set->stats();
    std::printf("    pending face %d, %.2f x %.2f, lines %zu; fonts read in layout %llu, requests %zu\n", b.face_pending ? 1 : 0, static_cast<double>(b.width), static_cast<double>(b.height), b.lines.size(),
                static_cast<unsigned long long>(s.faces_read_in_layout), set->pending());
    JAGE_CHECK(b.face_pending && b.width == 0 && b.height == 25 && b.lines.size() == 1 && b.glyphs.empty() && s.faces_read_in_layout == 0 && s.faces_read_inline == 0 && set->pending() >= 1);
    // a Latin text of the read face goes on meanwhile
    JAGE_CHECK(!ui::layout_text("Hello", style(20), *set).face_pending);
    set->settle();
    JAGE_CHECK(set->face_revision() > faces && set->stats().faces_read_on_jobs >= 1 && set->stats().faces_read_in_layout == 0);
    const ui::TextBlock read = ui::layout_text("\xE6\xBC\xA2\xE5\xAD\x97", style(20), *set);
    set->settle();
    const ui::TextBlock done = ui::layout_text("\xE6\xBC\xA2\xE5\xAD\x97", style(20), *set);
    std::printf("    after the read: width %.2f, pending glyphs %u; after the settle %zu quads\n", static_cast<double>(read.width), read.pending_glyphs, done.glyphs.size());
    JAGE_CHECK(!read.face_pending && read.width > 30 && done.glyphs.size() == 2 && done.pending_glyphs == 0 && set->stats().rasterised_in_layout == 0);
}

// A changed text keeps its last size and block while its new face is read.
JAGE_TEST(glyph_jobs, a_changed_text_keeps_its_last_size_and_block_until_its_face_is_read) {
    const Pool pool(2);
    const auto set = roboto_set(ui::GlyphClock::Wall, true, true);
    ui::Painter painter(set);
    ui::Document doc;
    JAGE_CHECK(doc.load_markup(R"(<UI><Label name="old" text="Hello" style="font-size: 20px; align-self: flex-start"/><Label name="new" text="&#x5B57;" style="font-size: 20px; align-self: flex-start"/></UI>)"));
    doc.set_size(400, 200);
    doc.set_measure(painter.measure());
    doc.update();
    ui::Element* old_label = doc.find("old");
    ui::Element* new_label = doc.find("new");
    JAGE_CHECK(old_label != nullptr && new_label != nullptr);
    if (old_label == nullptr || new_label == nullptr) return;
    ui::DrawList list;
    painter.paint(doc, list);
    const ui::Rect hello = old_label->box().rect;
    const std::size_t hello_vertices = list.vertices().size();
    // a new element whose face is not read reserves one line: the height of a line of Latin text, no text width (its padding only)
    std::printf("    a new element: %.1f x %.1f, a line of Latin text %.1f x %.1f\n", static_cast<double>(new_label->box().rect.width), static_cast<double>(new_label->box().rect.height), static_cast<double>(hello.width), static_cast<double>(hello.height));
    JAGE_CHECK(new_label->box().rect.height == hello.height && new_label->box().rect.width < 10 && hello.width > 30);
    old_label->set_text("Hello \xE6\xBC\xA2");
    doc.update();
    painter.paint(doc, list);
    std::printf("    while the face is read: old %.1f x %.1f (was %.1f x %.1f), vertices %zu (were %zu)\n", static_cast<double>(old_label->box().rect.width), static_cast<double>(old_label->box().rect.height),
                static_cast<double>(hello.width), static_cast<double>(hello.height), list.vertices().size(), hello_vertices);
    JAGE_CHECK(old_label->box().rect.width == hello.width && old_label->box().rect.height == hello.height && list.vertices().size() == hello_vertices && set->stats().faces_read_in_layout == 0);
    set->settle();
    set->place_finished();
    doc.root().mark_layout_dirty();
    doc.update();
    set->settle();
    doc.update();
    painter.paint(doc, list);
    std::printf("    after the read: old %.1f wide, new %.1f wide\n", static_cast<double>(old_label->box().rect.width), static_cast<double>(new_label->box().rect.width));
    JAGE_CHECK(old_label->box().rect.width > hello.width && new_label->box().rect.width > 10 && list.vertices().size() > hello_vertices);
}

// The set names each glyph it gave out by its font's hash, sorted.
JAGE_TEST(glyph_jobs, the_drawn_glyphs_name_their_font_by_its_hash) {
    const auto set = roboto_set(ui::GlyphClock::Fixed, true);
    (void)ui::layout_text("AB", style(), *set);
    const std::vector<a::GlyphUse> drawn = set->drawn();
    const std::uint64_t id = a::glyph_font_id(jage::core::sha256(roboto_bytes()));
    const a::Font& f = *set->face(0).font();
    JAGE_CHECK((drawn == std::vector<a::GlyphUse>{{id, f.glyph_index('A')}, {id, f.glyph_index('B')}}));
}

// A glyph the per-user list brings ahead of its first layout is not drawn by that; only a text's glyph takes the start's number.
JAGE_TEST(glyph_jobs, a_prefetched_glyph_no_text_draws_keeps_its_start_and_ages_out_first) {
    const std::uint64_t id = a::glyph_font_id(jage::core::sha256(roboto_bytes()));
    a::GlyphUserList list;
    std::uint16_t ga = 0, gb = 0, gz = 0;
    {
        const auto set = roboto_set(ui::GlyphClock::Fixed, false);
        (void)settled_layout("A", style(), *set);
        a::record_glyph_start(list, set->drawn());
        const a::Font& f = *set->face(0).font();
        ga = f.glyph_index('A');
        gb = f.glyph_index('B');
        gz = f.glyph_index('z');
    }
    JAGE_CHECK(list.start == 1 && list.records.size() == 1 && list.records[0].last_start == 1);
    const auto start = [&](std::string_view text) {
        const auto set = roboto_set(ui::GlyphClock::Fixed, false);
        for (const a::GlyphUserRecord& r : list.records) if (r.use.font == id) set->prefetch(0, r.use.glyph);
        (void)settled_layout(text, style(), *set);
        const std::vector<a::GlyphUse> drawn = set->drawn();
        a::record_glyph_start(list, drawn);
        return drawn;
    };
    const std::vector<a::GlyphUse> second = start("B");
    std::printf("    second start: %zu drawn, the prefetched glyph's start %u\n", second.size(), list.records[0].last_start);
    JAGE_CHECK((second == std::vector<a::GlyphUse>{{id, gb}}));
    JAGE_CHECK(list.start == 2 && list.records.size() == 2 && list.records[0].use.glyph == std::min(ga, gb));
    for (const a::GlyphUserRecord& r : list.records) JAGE_CHECK(r.last_start == (r.use.glyph == ga ? 1u : 2u));
    // a full list: the records of another font drawn by start 2, then a new glyph drawn: the oldest record goes, the prefetched one
    const std::uint64_t other = id + 1;
    for (std::uint16_t g = 1; list.records.size() < a::kGlyphUserListBound; ++g) list.records.push_back(a::GlyphUserRecord{a::GlyphUse{other, g}, 2});
    std::sort(list.records.begin(), list.records.end(), [](const a::GlyphUserRecord& x, const a::GlyphUserRecord& y) { return x.use < y.use; });
    (void)start("z");
    const auto has = [&](std::uint16_t g) { return std::any_of(list.records.begin(), list.records.end(), [&](const a::GlyphUserRecord& r) { return r.use.font == id && r.use.glyph == g; }); };
    std::printf("    third start: %zu records, the prefetched glyph %s, the new glyph %s\n", list.records.size(), has(ga) ? "kept" : "dropped", has(gz) ? "kept" : "dropped");
    JAGE_CHECK(list.records.size() == a::kGlyphUserListBound);
    JAGE_CHECK(!has(ga) && has(gz) && has(gb));
}

namespace {
// Vertices of text quads (distance fields) in a list.
std::size_t text_vertices(const ui::DrawList& list) {
    std::size_t n = 0;
    for (const ui::CanvasVertex& v : list.vertices()) n += v.mode == static_cast<std::uint32_t>(ui::DrawMode::Text) ? 1u : 0u;
    return n;
}
}  // namespace

// A fixed-clock paint of a pending glyph is an Error naming the element, never its text.
JAGE_TEST(glyph_jobs, a_fixed_clock_paint_of_a_pending_glyph_fails_and_names_the_element_never_its_text) {
    const char* secret = "Zq9xW";
    for (int run = 0; run < 2; ++run) {
        const auto set = roboto_set(ui::GlyphClock::Fixed, false);
        ui::Painter painter(set);
        ui::Document doc;
        JAGE_CHECK(doc.load_markup(std::string(R"(<UI><TextField name="pin" password="true" password-mask-reveal="false" text=")") + secret + R"(" style="font-family: Roboto; width: 200px"/></UI>)"));
        doc.set_size(300, 100);
        doc.set_measure(painter.measure());
        doc.update();
        ui::DrawList list;
        const jage::core::ThreadErrorScope errors;
        painter.paint(doc, list);
        const std::string first(errors.first_error());
        std::printf("    run %d: %llu error(s): %s\n", run, static_cast<unsigned long long>(errors.errors()), first.c_str());
        JAGE_CHECK(errors.errors() == 1 && first.find("TextField 'pin'") != std::string::npos && first.find(secret) == std::string::npos && set->stats().pending_at_paint > 0);
    }
    const auto set = roboto_set(ui::GlyphClock::Fixed, false);
    ui::Painter painter(set);
    ui::Document doc;
    JAGE_CHECK(doc.load_markup(R"(<UI><TextField name="pin" password="true" text="Zq9xW" style="font-family: Roboto; width: 200px"/></UI>)"));
    doc.set_size(300, 100);
    doc.set_measure(painter.measure());
    doc.update();
    set->settle();  // the rule: a fixed clock settles before every paint
    ui::DrawList list;
    const jage::core::ThreadErrorScope errors;
    painter.paint(doc, list);
    JAGE_CHECK(errors.errors() == 0 && text_vertices(list) > 0 && set->stats().pending_at_paint == 0);
}

// On a fixed clock a glyph first missed in the paint (the ellipsis) is rasterised there, counted, and in that paint's list.
JAGE_TEST(glyph_jobs, a_miss_first_seen_at_paint_on_a_fixed_clock_is_rasterised_there_and_drawn_by_that_paint) {
    const auto set = roboto_set(ui::GlyphClock::Fixed, false);
    ui::Painter painter(set);
    ui::Document doc;
    JAGE_CHECK(doc.load_markup(R"(<UI><Label name="cut" text="Mainsail and topsail" style="font-family: Roboto; font-size: 20px; width: 90px; overflow: hidden; white-space: nowrap; text-overflow: ellipsis"/></UI>)"));
    doc.set_size(300, 100);
    doc.set_measure(painter.measure());
    doc.update();
    set->settle();
    const ui::GlyphStats before = set->stats();
    ui::DrawList list;
    const jage::core::ThreadErrorScope errors;
    painter.paint(doc, list);
    const ui::GlyphStats after = set->stats();
    // the ellipsis' quad: the widest x of any text vertex lies inside the box, a quad per drawn glyph, none pending
    std::printf("    rasterised at paint %llu (before %llu), errors %llu, text vertices %zu\n", static_cast<unsigned long long>(after.rasterised_at_paint), static_cast<unsigned long long>(before.rasterised_at_paint),
                static_cast<unsigned long long>(errors.errors()), text_vertices(list));
    const ui::GlyphRef ellipsis = set->face(0).glyph_for_code_point(U'…');
    bool drawn = false;
    for (const ui::CanvasVertex& v : list.vertices())
        if (ellipsis.glyph != nullptr && v.mode == static_cast<std::uint32_t>(ui::DrawMode::Text) && std::fabs(v.u - static_cast<float>(ellipsis.glyph->x) / static_cast<float>(ellipsis.texture_width)) < 1e-6f) drawn = true;
    JAGE_CHECK(after.rasterised_at_paint == before.rasterised_at_paint + 1 && after.pending_at_paint == 0 && errors.errors() == 0 && drawn && set->pending() == 0);
}

// On a wall clock a changed text keeps its last complete block until the new one is complete.
JAGE_TEST(glyph_jobs, a_changed_text_keeps_its_last_complete_block_until_the_new_one_is_complete) {
    const auto set = roboto_set(ui::GlyphClock::Wall, true);
    ui::Painter painter(set);
    ui::Document doc;
    JAGE_CHECK(doc.load_markup(R"(<UI><TextField name="chat" text="Ahoy" style="font-family: Roboto; width: 280px"/></UI>)"));
    doc.set_size(300, 100);
    doc.set_measure(painter.measure());
    doc.update();
    ui::DrawList list;
    painter.paint(doc, list);
    const std::size_t typed = text_vertices(list);
    ui::Element* field = doc.find("chat");
    JAGE_CHECK(field != nullptr && typed > 0);
    if (field == nullptr) return;
    // three frames with the new text's euro sign on its way (no pool: only the settle makes it)
    field->set_text("Ahoy \xE2\x82\xAC");
    std::size_t least = ~std::size_t{0};
    for (int frame = 0; frame < 3; ++frame) {
        doc.update();
        set->place_finished();
        painter.paint(doc, list);
        least = std::min(least, text_vertices(list));
    }
    const std::size_t pending = set->pending();
    set->settle();
    doc.update();
    painter.paint(doc, list);
    const std::size_t complete = text_vertices(list);
    std::printf("    the field's text vertices: %zu before, at least %zu while the glyph is on its way (%zu pending), %zu complete\n", typed, least, pending, complete);
    JAGE_CHECK(least == typed && pending == 1 && complete > typed);
    // a new label whose glyph is on its way draws nothing of it until complete
    const auto fresh = roboto_set(ui::GlyphClock::Wall, true);
    ui::Painter fresh_painter(fresh);
    ui::Document fresh_doc;
    JAGE_CHECK(fresh_doc.load_markup(R"(<UI><Label text="5 €" style="font-family: Roboto"/></UI>)"));
    fresh_doc.set_size(300, 100);
    fresh_doc.set_measure(fresh_painter.measure());
    fresh_doc.update();
    fresh_painter.paint(fresh_doc, list);
    const std::size_t absent = text_vertices(list);
    fresh->settle();
    fresh_painter.paint(fresh_doc, list);
    JAGE_CHECK(absent == 0 && text_vertices(list) > 0);
}

// A kept block is placed by its own size inside its box.
JAGE_TEST(glyph_jobs, a_kept_block_is_placed_by_its_own_size_inside_its_box) {
    const auto set = roboto_set(ui::GlyphClock::Wall, true);
    ui::Painter painter(set);
    ui::Document doc;
    JAGE_CHECK(doc.load_markup(R"(<UI><Label name="l" text="Ahoy" style="font-family: Roboto; width: 120px; padding: 0; white-space: nowrap; text-align: right; overflow: hidden"/></UI>)"));
    doc.set_size(300, 100);
    doc.set_measure(painter.measure());
    doc.update();
    ui::DrawList list;
    const auto text_span = [&](float& lo, float& hi) {
        lo = 1e9f; hi = -1e9f;
        for (const ui::CanvasVertex& v : list.vertices()) if (v.mode == static_cast<std::uint32_t>(ui::DrawMode::Text)) { lo = std::min(lo, v.x); hi = std::max(hi, v.x); }
    };
    painter.paint(doc, list);
    float lo0 = 0, hi0 = 0;
    text_span(lo0, hi0);
    ui::Element* label = doc.find("l");
    JAGE_CHECK(label != nullptr);
    if (label == nullptr) return;
    // longer than the box, its euro signs on their way (no pool: only the settle makes them)
    label->set_text("Ahoy, the harbour master asks \xE2\x82\xAC");
    doc.update();
    set->place_finished();
    painter.paint(doc, list);
    float lo1 = 0, hi1 = 0;
    text_span(lo1, hi1);
    const ui::Rect box = label->box().rect;
    std::printf("    box %.1f to %.1f; the last text %.1f to %.1f before, %.1f to %.1f while the new one waits\n", static_cast<double>(box.x), static_cast<double>(box.x + box.width), static_cast<double>(lo0), static_cast<double>(hi0), static_cast<double>(lo1), static_cast<double>(hi1));
    JAGE_CHECK(set->pending() == 1 && hi0 > lo0);
    // the last text before the change reached past the box by its glyphs' distance field rim (radius at the label's size): no more now
    const float rim = set->face(0).atlas.radius * label->style().font_size / set->face(0).atlas.pixel_size;
    std::printf("    the distance field's rim %.2f px; the last text reached %.2f px past the box before the change\n", static_cast<double>(rim), static_cast<double>(hi0 - (box.x + box.width)));
    JAGE_CHECK(lo1 >= std::min(box.x, lo0) && hi1 <= std::max(box.x + box.width, hi0));
    JAGE_CHECK(std::fabs(lo1 - lo0) < 0.01f && std::fabs(hi1 - hi0) < 0.01f);
}

// caret_x comes from the pens and advances: equal while a glyph is pending, after its quad is filled, and in a fresh layout after it arrived.
JAGE_TEST(glyph_jobs, the_caret_x_is_the_same_before_and_after_a_glyph_arrives) {
    const auto set = roboto_set(ui::GlyphClock::Wall, true);
    const char* text = "ab\xE2\x82\xAC" "cd";
    ui::TextBlock b = ui::layout_text(text, style(), *set);
    std::vector<float> before;
    for (int u = 0; u <= 5; ++u) before.push_back(b.caret_x(u, 0));
    set->settle();
    const bool filled = ui::fill_pending(b, *set);
    const ui::TextBlock fresh = ui::layout_text(text, style(), *set);
    bool same = filled && b.pending_glyphs == 0 && fresh.pending_glyphs == 0;
    for (int u = 0; u <= 5; ++u) same = same && b.caret_x(u, 0) == before[static_cast<std::size_t>(u)] && fresh.caret_x(u, 0) == before[static_cast<std::size_t>(u)];
    std::printf("    caret after the euro sign: %.3f pending, %.3f filled, %.3f laid out again\n", static_cast<double>(before[3]), static_cast<double>(b.caret_x(3, 0)), static_cast<double>(fresh.caret_x(3, 0)));
    JAGE_CHECK(same && before[3] > before[2]);
    // the filled quads equal those of the fresh layout
    for (std::size_t i = 0; i < b.glyphs.size() && i < fresh.glyphs.size(); ++i) JAGE_CHECK(b.glyphs[i].x == fresh.glyphs[i].x && b.glyphs[i].u0 == fresh.glyphs[i].u0 && b.glyphs[i].texture_key == fresh.glyphs[i].texture_key);
}

// With feeds attached a placed glyph draws once every feed recorded its page change; the page keys of two sets never meet.
JAGE_TEST(glyph_jobs, a_glyph_draws_once_every_feed_of_its_set_recorded_it) {
    const auto set = roboto_set(ui::GlyphClock::Wall, true);
    const auto other = roboto_set(ui::GlyphClock::Wall, true);
    JAGE_CHECK(set->serial() != other->serial() && set->face(0).page_key(0) != other->face(0).page_key(0));
    const std::shared_ptr<ui::GlyphFeed> one = set->attach_feed(), two = set->attach_feed();
    ui::TextBlock b = ui::layout_text("\xE2\x82\xAC", style(), *set);
    set->settle();
    (void)ui::fill_pending(b, *set);
    std::vector<ui::GlyphPageEvent> events;
    one->take(events);
    JAGE_CHECK(events.size() == 1 && events[0].change == ui::GlyphPageChange::Rect && b.seq == events[0].seq);
    const bool none = b.complete(*set);
    one->recorded(events[0].seq);
    const bool by_one = b.complete(*set);
    two->recorded(events[0].seq);
    const bool by_both = b.complete(*set);
    std::printf("    complete: before any record %d, after one feed %d, after both %d\n", none ? 1 : 0, by_one ? 1 : 0, by_both ? 1 : 0);
    JAGE_CHECK(!none && !by_one && by_both);
}

// A picture runs a Fixed clock; a Fixed clock reads a fallback face at once.
JAGE_TEST(glyph_jobs, a_picture_runs_a_fixed_clock_and_a_fixed_clock_reads_a_face_at_once) {
    const auto set = roboto_set(ui::GlyphClock::Wall, true, true);
    {
        const ui::PictureScope picture;
        JAGE_CHECK(set->clock() == ui::GlyphClock::Fixed);
    }
    JAGE_CHECK(set->clock() == ui::GlyphClock::Wall);
    const auto fixed = roboto_set(ui::GlyphClock::Fixed, true, true);
    const ui::TextBlock han = ui::layout_text("\xE5\xAD\x97", style(), *fixed);
    std::printf("    a Han glyph on a fixed clock: face pending %d, width %.2f, faces read inline %llu\n", han.face_pending ? 1 : 0, static_cast<double>(han.width), static_cast<unsigned long long>(fixed->stats().faces_read_inline));
    JAGE_CHECK(!han.face_pending && han.width > 10 && fixed->stats().faces_read_inline >= 1 && han.pending_glyphs == 1);
}

// A text that needs a face before its read ahead is done reads the file itself, once, and no label lacks the character.
JAGE_TEST(glyph_jobs, a_text_before_the_end_of_a_read_ahead_reads_its_face_itself) {
    const auto set = roboto_set(ui::GlyphClock::Fixed, false, true);
    const std::string_view ahead[] = {"NotoSansSC"};
    JAGE_CHECK(!set->read_ahead(ahead));  // no pool
    const Pool pool(2);
    ui::delay_face_reads(1000);
    JAGE_CHECK(set->read_ahead(ahead) && set->read_ahead(ahead));
    const ui::TextBlock arrow = settled_layout("\xE2\x86\x92", style(), *set);
    const std::uint64_t here = set->stats().faces_read_inline;
    const jage::test::HangDeadline deadline(60.0);
    while (set->stats().faces_read_on_jobs == 0 && deadline.open()) p::sleep_ns(1'000'000);
    ui::delay_face_reads(0);
    const ui::TextBlock again = settled_layout("\xE2\x86\x92", style(), *set);
    std::printf("    the arrow: %zu glyphs, faces read inline %llu, on jobs %llu\n", arrow.glyphs.size(), static_cast<unsigned long long>(here), static_cast<unsigned long long>(set->stats().faces_read_on_jobs));
    JAGE_CHECK(!arrow.face_pending && arrow.glyphs.size() == 1 && here == 1 && set->stats().faces_read_on_jobs == 1);
    JAGE_CHECK(set->stats().faces_read_inline == 1 && again.glyphs.size() == 1 && again.width == arrow.width);
}

// A face that does not read is one Error; its text goes to the next face that serves it.
JAGE_TEST(glyph_jobs, a_face_that_does_not_read_is_one_error_and_its_text_goes_to_the_next_face) {
    const std::string bad = std::string(JAGE_UI_FIXTURES) + "/text.uxml";  // a file, but no font
    const std::string han = p::join(ui::engine_font_directory(), "NotoSansSC-Regular.otf");
    for (const ui::GlyphClock clock : {ui::GlyphClock::Wall, ui::GlyphClock::Fixed}) {
        const auto set = roboto_set(clock, true);
        (void)set->add_file("Broken", bad, 32);
        const std::size_t sc = set->add_file("NotoSansSC", han, 32);
        const jage::core::ThreadErrorScope errors;
        const ui::TextBlock first = ui::layout_text("\xE5\xAD\x97", style(), *set);
        set->settle();
        const ui::TextBlock second = ui::layout_text("\xE5\xAD\x97", style(), *set);
        set->settle();
        const std::size_t pending_after = set->pending();
        const ui::TextBlock third = ui::layout_text("\xE5\xAD\x97", style(), *set);
        const ui::GlyphStats s = set->stats();
        const std::string message(errors.first_error());
        std::printf("    %s clock: errors %llu (%s), faces read %llu, pending %zu, the glyph's face %s\n", clock == ui::GlyphClock::Wall ? "wall" : "fixed", static_cast<unsigned long long>(errors.errors()),
                    message.c_str(), static_cast<unsigned long long>(s.faces_read_inline + s.faces_read_on_jobs), set->pending(), third.glyphs.empty() ? "none" : set->face(third.glyphs[0].face).family.c_str());
        JAGE_CHECK(errors.errors() == 1 && message.find(bad) != std::string::npos && s.faces_read_inline + s.faces_read_on_jobs == 2 && pending_after == 0);
        JAGE_CHECK(!third.face_pending && third.glyphs.size() == 1 && !third.glyphs.empty() && third.glyphs[0].face == sc);
        (void)first;
        (void)second;
    }
}

// A non-colour set is taken whatever colour size it was made with; a colour face compares it.
JAGE_TEST(glyph_jobs, a_non_colour_set_is_taken_whatever_colour_size_it_was_made_with) {
    const std::vector<std::uint8_t> bytes = roboto_bytes();
    auto font = std::make_shared<a::Font>();
    std::string error;
    JAGE_CHECK(font->load(bytes, error));
    const jage::core::Sha256 hash = jage::core::sha256(bytes);
    const std::vector<std::uint16_t> list = a::glyph_set_list(*font, a::glyph_font_id(hash), false, {}, {});
    a::GlyphPageParams other;
    other.color_size = 48;
    a::GlyphPageSet pages;
    JAGE_CHECK(a::build_glyph_pages(*font, hash, 0, list, other, pages, error));
    const bool same_key = a::glyph_pages_key(hash, 0, false, list, other) == a::glyph_pages_key(hash, 0, false, list);
    ui::FontSet set;
    const std::size_t face = set.add_font("Roboto", font, 32);
    std::string why;
    const bool taken = set.face(face).adopt_pages(pages, why);
    std::printf("    a non-colour set made with colour size 48: same key %d, taken by a face of colour size 64 %d (%s)\n", same_key ? 1 : 0, taken ? 1 : 0, why.c_str());
    JAGE_CHECK(same_key && taken);
}

// For faces: a picture that needs a face whose read runs on a job joins that read; it neither reads the file again nor warns.
JAGE_TEST(glyph_jobs, a_picture_joins_a_face_read_running_on_its_job) {
    const Pool pool(2);
    const auto set = roboto_set(ui::GlyphClock::Wall, true, true);
    std::atomic<bool> release{false};
    std::atomic<int> sources{0};
    set->set_page_source([&](const std::string&, const a::Font&, const jage::core::Sha256&, const a::GlyphPageParams&, a::GlyphPageSet&) {
        sources.fetch_add(1);
        while (!release.load()) std::this_thread::yield();  // the read held on its job until the test lets it go
        return false;
    });
    const ui::TextBlock first = ui::layout_text("\xE5\xAD\x97", style(), *set);
    JAGE_CHECK(first.face_pending && set->pending() == 1);
    std::thread releaser([&] { while (sources.load() == 0) std::this_thread::yield(); release.store(true); });
    ui::TextBlock picture_block;
    {
        const ui::PictureScope picture;
        picture_block = ui::layout_text("\xE5\xAD\x97", style(), *set);
        set->settle();
    }
    releaser.join();
    set->place_finished();
    const ui::GlyphStats s = set->stats();
    std::printf("    faces read: on jobs %llu, for the picture %llu, inline %llu; the set read %d times; pending %zu\n", static_cast<unsigned long long>(s.faces_read_on_jobs), static_cast<unsigned long long>(s.faces_read_for_pictures),
                static_cast<unsigned long long>(s.faces_read_inline), sources.load(), set->pending());
    JAGE_CHECK(s.faces_read_on_jobs == 1 && s.faces_read_for_pictures == 0 && s.faces_read_inline == 0 && sources.load() == 1);
    JAGE_CHECK(!picture_block.face_pending && picture_block.width > 10 && set->pending() == 0);
}

// A picture joins the run's requests on jobs and rasterises only its own, placed in request order.
JAGE_TEST(glyph_jobs, a_picture_joins_the_runs_requests_and_rasterises_only_its_own) {
    const Pool pool(2);
    const auto set = roboto_set(ui::GlyphClock::Wall, true);
    (void)ui::layout_text("\xCE\xA9", style(), *set);  // Omega: on a job
    const std::size_t asked = set->pending();
    {
        const ui::PictureScope picture;
        (void)ui::layout_text("\xCE\xA9\xCE\xB2", style(), *set);  // Omega again, beta new
        JAGE_CHECK(set->pending() == 2);
        set->settle();
    }
    const ui::GlyphStats s = set->stats();
    const ui::GlyphRef omega = set->face(0).glyph_for_code_point(U'Ω'), beta = set->face(0).glyph_for_code_point(U'β');
    std::printf("    on jobs %llu, inline %llu, for the picture %llu, placed %llu; omega's page change %llu before beta's %llu\n", static_cast<unsigned long long>(s.rasterised_on_jobs), static_cast<unsigned long long>(s.rasterised_inline),
                static_cast<unsigned long long>(s.rasterised_for_pictures), static_cast<unsigned long long>(s.placed), static_cast<unsigned long long>(omega.seq), static_cast<unsigned long long>(beta.seq));
    // the picture's own raster is counted for the picture, apart from the frame's: the run's inline count stays 0
    JAGE_CHECK(asked == 1 && s.rasterised_on_jobs == 1 && s.rasterised_inline == 0 && s.rasterised_for_pictures == 1 && s.placed == 2 && omega.seq != 0 && omega.seq < beta.seq);
}

namespace {

// A built client's read-only tree in memory: the files a build lays out under the project's root.
struct MemoryTree final : p::MountedTree {
    std::map<std::string, std::vector<std::uint8_t>, std::less<>> files;
    bool read(std::string_view relative, std::vector<std::uint8_t>& out) const override {
        const auto it = files.find(relative);
        if (it == files.end()) return false;
        out = it->second;
        return true;
    }
    bool stat(std::string_view relative, p::FileInfo& out) const override {
        out = p::FileInfo{};
        out.name = std::string(p::file_name(relative));
        if (const auto it = files.find(relative); it != files.end()) { out.size = it->second.size(); return true; }
        const std::string prefix = relative.empty() ? std::string() : std::string(relative) + "/";
        for (const auto& [k, v] : files) if (k.starts_with(prefix)) { out.directory = true; return true; }
        return false;
    }
    bool list(std::string_view, std::vector<p::FileInfo>& out) const override { out.clear(); return false; }
};

}  // namespace

// A built client's default face takes its set from the glyph table with its read.
JAGE_TEST(glyph_jobs, a_built_clients_default_face_takes_its_set_from_the_glyph_table_with_its_read) {
    const Pool pool(2);
    const std::string font_path = std::string(JAGE_UI_FIXTURES) + "/fonts/NotoSansHebrew.ttf";
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(p::read_file(font_path, bytes));
    a::Font font;
    std::string error;
    JAGE_CHECK(font.load(bytes, error));
    const jage::core::Sha256 hash = jage::core::sha256(bytes);
    std::vector<std::uint16_t> list;
    for (std::uint32_t g = 1; g < font.glyph_count(); ++g) list.push_back(static_cast<std::uint16_t>(g));
    const a::GlyphPageParams def_params{ui::kDefaultFaceSdfSize, ui::kDefaultFaceSdfRadius, a::kGlyphColorSize, a::kGlyphPageSize, {}};
    a::GlyphPageSet pages;
    JAGE_CHECK(a::build_glyph_pages(font, hash, 0, list, def_params, pages, error));
    const jage::core::Sha256 key = a::glyph_pages_key(hash, 0, false, list, def_params);
    auto tree = std::make_shared<MemoryTree>();
    const std::string hex = key.hex();
    tree->files["cache/derived/" + hex.substr(0, 2) + "/" + hex] = a::write_glyph_pages(pages);
    a::GlyphTable table;
    table.sets.push_back(a::GlyphTableEntry{"fonts/NotoSansHebrew.ttf", 0, hash, key, static_cast<std::uint32_t>(list.size())});
    const std::string json = a::glyph_table_json(table);
    tree->files[std::string(a::kGlyphTablePath)] = std::vector<std::uint8_t>(json.begin(), json.end());
    const jage::test::TempDir root_tmp_1("glyph-built-client", false);
    const std::string& root = root_tmp_1.path();
    p::mount(root, tree);
    {
        auto sets = std::make_shared<ui::ProjectGlyphSets>(root, std::string(JAGE_UI_FIXTURES) + "/fonts");
        auto set = std::make_shared<ui::FontSet>();
        set->set_clock(ui::GlyphClock::Wall);
        set->set_page_source([sets](const std::string& path, const a::Font& f, const jage::core::Sha256& h, const a::GlyphPageParams& params, a::GlyphPageSet& out) { return sets->set_for(path, f, h, out, params); });
        (void)set->add_file("NotoSansHebrew", font_path, ui::kDefaultFaceSdfSize);
        const std::string shalom = "\xD7\xA9\xD7\x9C\xD7\x95\xD7\x9D";
        ui::TextStyle st = style();
        st.font_family = "NotoSansHebrew";
        const ui::TextBlock before = ui::layout_text(shalom, st, *set);
        set->settle();
        const ui::TextBlock after = ui::layout_text(shalom, st, *set);
        const ui::GlyphStats s = set->stats();
        std::printf("    built client: table answers %d; before the read face pending %d; after it %zu glyphs, %zu pending; faces read on jobs %llu, glyphs from sets %llu, rasterised %llu on jobs and %llu inline\n",
                    sets->built() ? 1 : 0, before.face_pending ? 1 : 0, after.glyphs.size(), static_cast<std::size_t>(after.pending_glyphs), static_cast<unsigned long long>(s.faces_read_on_jobs),
                    static_cast<unsigned long long>(s.glyphs_from_sets), static_cast<unsigned long long>(s.rasterised_on_jobs), static_cast<unsigned long long>(s.rasterised_inline));
        JAGE_CHECK(sets->built() && before.face_pending && !after.face_pending && after.glyphs.size() == 4 && after.pending_glyphs == 0);
        JAGE_CHECK(s.faces_read_on_jobs == 1 && s.faces_read_inline == 0 && s.glyphs_from_sets >= list.size() - 1 && s.rasterised_on_jobs == 0 && s.rasterised_inline == 0 && set->pending() == 0);
    }
    {
        // A per-user record of the default face starts its read at load, before any layout; the glyph comes with its set
        auto sets = std::make_shared<ui::ProjectGlyphSets>(root, std::string(JAGE_UI_FIXTURES) + "/fonts");
        auto set = std::make_shared<ui::FontSet>();
        set->set_clock(ui::GlyphClock::Wall);
        set->set_page_source([sets](const std::string& path, const a::Font& f, const jage::core::Sha256& h, const a::GlyphPageParams& params, a::GlyphPageSet& out) { return sets->set_for(path, f, h, out, params); });
        (void)set->add_file("NotoSansHebrew", font_path, ui::kDefaultFaceSdfSize);
        sets->name_default_faces(*set);
        const a::GlyphUse record{a::glyph_font_id(hash), font.glyph_index(0x05E9)};
        set->prefetch(std::span<const a::GlyphUse>(&record, 1));
        const std::size_t asked = set->pending();
        set->settle();
        const ui::GlyphStats s = set->stats();
        const bool placed = set->face(0).font_read() && set->face(0).glyph_for_id(record.glyph).glyph != nullptr;
        std::printf("    a per-user record of the default face at load: %zu request(s), faces read on jobs %llu, the glyph placed %d, drawn %zu\n", asked, static_cast<unsigned long long>(s.faces_read_on_jobs), placed ? 1 : 0, set->drawn().size());
        JAGE_CHECK(asked == 1 && s.faces_read_on_jobs == 1 && s.faces_read_inline == 0 && s.rasterised_on_jobs == 0 && placed);
    }
    p::unmount(root);
}

// A default face at 48 px/em (radius 6) derives and adopts a matching glyph page set through ProjectGlyphSets without on-demand rasters.
JAGE_TEST(glyph_jobs, a_default_face_adopts_its_forty_eight_px_derived_glyph_pages) {
    const jage::test::TempDir root_tmp("glyph-default-48", false);
    const std::string& root = root_tmp.path();
    const std::string font_dir = ui::engine_font_directory();
    auto sets = std::make_shared<ui::ProjectGlyphSets>(root, font_dir);
    auto set = std::make_shared<ui::FontSet>();
    set->set_clock(ui::GlyphClock::Wall);
    set->set_page_source([sets](const std::string& path, const a::Font& f, const jage::core::Sha256& h, const a::GlyphPageParams& params, a::GlyphPageSet& out) { return sets->set_for(path, f, h, out, params); });
    std::string error;
    JAGE_CHECK(ui::load_default_fonts(*set, error, font_dir));
    const std::size_t noto = set->find_family("NotoSans");
    JAGE_CHECK(noto != static_cast<std::size_t>(-1));
    if (noto == static_cast<std::size_t>(-1)) return;
    JAGE_CHECK(set->face(noto).atlas.pixel_size == ui::kDefaultFaceSdfSize && set->face(noto).atlas.radius == ui::kDefaultFaceSdfRadius);
    ui::TextStyle st = style();
    st.font_family = "NotoSans";
    (void)ui::layout_text("Hallo", st, *set);
    set->settle();
    const ui::TextBlock after = ui::layout_text("Hallo", st, *set);
    const ui::GlyphStats s = set->stats();
    std::printf("    default NotoSans 48 px/em: pages %zu, bytes %zu, from sets %llu, on-demand rasters %llu\n",
                set->face(noto).page_count(), set->face(noto).page_bytes(), static_cast<unsigned long long>(s.glyphs_from_sets),
                static_cast<unsigned long long>(s.rasterised_on_jobs + s.rasterised_inline));
    JAGE_CHECK(!after.face_pending && after.glyphs.size() == 5 && after.pending_glyphs == 0);
    JAGE_CHECK(set->face(noto).page_count() >= 1 && s.glyphs_from_sets > 0 && s.rasterised_on_jobs == 0 && s.rasterised_inline == 0);
}

// Bug: a built client table lookup matched by font hash alone, so a project shipping a default-face file had its 32 px asset sorted first and refused by the 48 px default face.
JAGE_TEST(glyph_jobs, a_built_clients_default_face_picks_its_forty_eight_px_set_over_a_same_hash_project_font) {
    const std::string font_path = p::join(ui::engine_font_directory(), "NotoSans-Regular.ttf");
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(p::read_file(font_path, bytes));
    a::Font font;
    std::string error;
    JAGE_CHECK(font.load(bytes, error));
    const jage::core::Sha256 hash = jage::core::sha256(bytes);
    const std::vector<std::uint16_t> list = a::glyph_set_list(font, a::glyph_font_id(hash), false, {}, {});
    const a::GlyphPageParams proj_params{a::kGlyphSdfSize, a::kGlyphSdfRadius, a::kGlyphColorSize, a::kGlyphPageSize, {}};
    const a::GlyphPageParams def_params{ui::kDefaultFaceSdfSize, ui::kDefaultFaceSdfRadius, a::kGlyphColorSize, a::kGlyphPageSize, {}};
    a::GlyphPageSet proj_set, def_set;
    JAGE_CHECK(a::build_glyph_pages(font, hash, 0, list, proj_params, proj_set, error));
    JAGE_CHECK(a::build_glyph_pages(font, hash, 0, list, def_params, def_set, error));
    const jage::core::Sha256 proj_key = a::glyph_pages_key(hash, 0, false, list, proj_params);
    const jage::core::Sha256 def_key = a::glyph_pages_key(hash, 0, false, list, def_params);
    auto tree = std::make_shared<MemoryTree>();
    tree->files["cache/derived/" + proj_key.hex().substr(0, 2) + "/" + proj_key.hex()] = a::write_glyph_pages(proj_set);
    tree->files["cache/derived/" + def_key.hex().substr(0, 2) + "/" + def_key.hex()] = a::write_glyph_pages(def_set);
    a::GlyphTable table;
    // sorted by file: assets/ comes before fonts/, sharing the exact same font hash
    table.sets.push_back(a::GlyphTableEntry{"assets/fonts/NotoSans-Regular.ttf", 0, hash, proj_key, static_cast<std::uint32_t>(proj_set.records.size())});
    table.sets.push_back(a::GlyphTableEntry{"fonts/NotoSans-Regular.ttf", 0, hash, def_key, static_cast<std::uint32_t>(def_set.records.size())});
    const std::string json = a::glyph_table_json(table);
    tree->files[std::string(a::kGlyphTablePath)] = std::vector<std::uint8_t>(json.begin(), json.end());
    const jage::test::TempDir root_tmp("glyph-same-hash-48", false);
    const std::string& root = root_tmp.path();
    p::mount(root, tree);
    {
        auto sets = std::make_shared<ui::ProjectGlyphSets>(root, ui::engine_font_directory());
        auto set = std::make_shared<ui::FontSet>();
        set->set_clock(ui::GlyphClock::Wall);
        set->set_page_source([sets](const std::string& path, const a::Font& f, const jage::core::Sha256& h, const a::GlyphPageParams& params, a::GlyphPageSet& out) { return sets->set_for(path, f, h, out, params); });
        const std::size_t def_face = set->add_file("NotoSans", font_path, ui::kDefaultFaceSdfSize);
        const std::size_t proj_face = set->add_file("ProjectNoto", font_path, a::kGlyphSdfSize);
        ui::TextStyle st = style();
        st.font_family = "NotoSans";
        (void)ui::layout_text("Hallo", st, *set);
        st.font_family = "ProjectNoto";
        (void)ui::layout_text("Hallo", st, *set);
        set->settle();
        st.font_family = "NotoSans";
        const ui::TextBlock def_after = ui::layout_text("Hallo", st, *set);
        st.font_family = "ProjectNoto";
        const ui::TextBlock proj_after = ui::layout_text("Hallo", st, *set);
        const ui::GlyphStats s = set->stats();
        JAGE_CHECK(!def_after.face_pending && def_after.glyphs.size() == 5 && def_after.pending_glyphs == 0);
        JAGE_CHECK(!proj_after.face_pending && proj_after.glyphs.size() == 5 && proj_after.pending_glyphs == 0);
        std::printf("    same-hash built table: default pages %zu, project pages %zu, from sets %llu, on-demand rasters %llu\n",
                    set->face(def_face).page_count(), set->face(proj_face).page_count(), static_cast<unsigned long long>(s.glyphs_from_sets),
                    static_cast<unsigned long long>(s.rasterised_on_jobs + s.rasterised_inline));
        JAGE_CHECK(set->face(def_face).page_count() >= 1 && set->face(proj_face).page_count() >= 1);
        JAGE_CHECK(s.glyphs_from_sets >= def_set.records.size() + proj_set.records.size() - 2 && s.rasterised_on_jobs == 0 && s.rasterised_inline == 0);
    }
    p::unmount(root);
}

// A set over the adoption budget of a face or the process is one Error; when room for one page stays, the face rasterises on demand and its text draws.
JAGE_TEST(glyph_jobs, a_page_set_over_the_adoption_budget_falls_back_to_rasterising_on_demand) {
    struct BudgetGuard { ui::GlyphPageBudget old; ~BudgetGuard() { (void)ui::set_glyph_page_budget(old); } };
    const std::vector<std::uint8_t> bytes = roboto_bytes();
    auto font = std::make_shared<a::Font>();
    std::string error;
    JAGE_CHECK(font->load(bytes, error));
    const jage::core::Sha256 hash = jage::core::sha256(bytes);
    std::vector<std::uint16_t> all_glyphs;
    all_glyphs.reserve(font->glyph_count());
    for (std::uint16_t g = 1; g < font->glyph_count(); ++g) all_glyphs.push_back(g);
    a::GlyphPageSet pages;
    JAGE_CHECK(a::build_glyph_pages(*font, hash, 0, all_glyphs, {}, pages, error) && pages.pages.size() >= 2);
    const std::size_t page_bytes = std::size_t{1} << 20, set_bytes = pages.pages.size() * page_bytes, held = ui::glyph_pages_adopted_bytes();
    const auto adopt = [&](ui::FontSet& set, std::string& first) {
        const std::size_t face = set.add_font("Roboto", font, 32);
        set.face(face).set_font_hash(hash);
        const jage::core::ThreadErrorScope errors;
        std::string why = "unset";
        const bool taken = set.face(face).adopt_pages(pages, why);
        first = std::string(errors.first_error());
        std::printf("    taken %d, %llu error(s): %s\n", taken ? 1 : 0, static_cast<unsigned long long>(errors.errors()), first.c_str());
        return taken ? 1 : (why.empty() && errors.errors() == 1 && set.face(face).page_count() == 0 ? 0 : -1);
    };
    {
        const BudgetGuard guard{ui::set_glyph_page_budget({page_bytes + page_bytes / 2, ui::kGlyphPageProcessBudget})};
        {
            ui::FontSet set;
            set.set_clock(ui::GlyphClock::Fixed);
            std::string first;
            JAGE_CHECK(adopt(set, first) == 0 && first.find("Roboto") != std::string::npos && first.find(std::to_string(set_bytes)) != std::string::npos);
            JAGE_CHECK(ui::glyph_pages_adopted_bytes() == held);
            const ui::TextBlock block = settled_layout("Budget", style(), set);
            std::size_t drawn = 0;
            for (const ui::GlyphQuad& q : block.glyphs) drawn += !q.pending && q.w > 0 ? 1u : 0u;
            std::printf("    over the face budget: %zu of %zu glyphs drawn, %llu rasterised inline, %zu page bytes\n",
                        drawn, block.glyphs.size(), static_cast<unsigned long long>(set.stats().rasterised_inline), set.page_bytes());
            JAGE_CHECK(block.pending_glyphs == 0 && drawn == 6 && set.stats().rasterised_inline == 6 && set.stats().glyphs_from_sets == 0);
            JAGE_CHECK(set.page_bytes() == page_bytes && ui::glyph_pages_adopted_bytes() == held + page_bytes);
        }
        JAGE_CHECK(ui::glyph_pages_adopted_bytes() == held);
    }
    {
        const BudgetGuard guard{ui::set_glyph_page_budget({ui::kGlyphPageFaceBudget, held + set_bytes + page_bytes / 2})};
        std::string first;
        {
            ui::FontSet one, two;
            JAGE_CHECK(adopt(one, first) == 1 && ui::glyph_pages_adopted_bytes() == held + set_bytes);
            JAGE_CHECK(adopt(two, first) == 0 && first.find("a process") != std::string::npos && ui::glyph_pages_adopted_bytes() == held + set_bytes);
        }
        JAGE_CHECK(ui::glyph_pages_adopted_bytes() == held);
    }
}

// The waiting count is distinct glyphs: once per glyph whatever its page changes and feeds; a derived page counts its glyphs.
JAGE_TEST(glyph_jobs, the_waiting_count_is_distinct_glyphs) {
    ui::FontSet set;
    set.set_clock(ui::GlyphClock::Fixed);
    const std::vector<std::uint8_t> bytes = roboto_bytes();
    auto font = std::make_shared<a::Font>();
    std::string error;
    JAGE_CHECK(font->load(bytes, error));
    const std::size_t face = set.add_font("Roboto", font, 32);
    const auto one = set.attach_feed(), two = set.attach_feed();
    (void)settled_layout("AB", style(), set);
    std::vector<ui::GlyphPageEvent> events;
    one->take(events);
    std::printf("    two new glyphs on a new page: %zu page changes, %zu unrecorded, %zu waiting\n", events.size(), set.unrecorded(), set.waiting());
    JAGE_CHECK(events.size() == 3 && set.unrecorded() == 2 && set.waiting() == 2);
    // a third feed attached while the first two have not recorded them: the same two glyphs, once
    {
        const auto three = set.attach_feed();
        std::printf("    a third feed attached: %zu unrecorded\n", set.unrecorded());
        JAGE_CHECK(set.unrecorded() == 2);
    }
    one->recorded(events.back().seq);
    JAGE_CHECK(set.unrecorded() == 2);
    two->recorded(events.back().seq);
    JAGE_CHECK(set.unrecorded() == 0 && set.waiting() == 0);
    // a derived page brings its glyphs with one change
    ui::FontSet derived;
    const std::size_t dface = derived.add_font("Roboto", font, 32);
    const auto feed = derived.attach_feed();
    const jage::core::Sha256 hash = jage::core::sha256(bytes);
    a::GlyphPageSet pages;
    JAGE_CHECK(a::build_glyph_pages(*font, hash, 0, a::glyph_set_list(*font, a::glyph_font_id(hash), false, {}, {}), {}, pages, error) && derived.face(dface).adopt_pages(pages, error));
    std::size_t with_pixels = 0;
    for (const a::GlyphPageRecord& r : pages.records) with_pixels += r.page != a::kGlyphNoPage ? 1u : 0u;
    std::printf("    a derived page: %zu unrecorded of %zu glyphs with pixels\n", derived.unrecorded(), with_pixels);
    JAGE_CHECK(derived.unrecorded() == with_pixels && with_pixels > 100);
    (void)face;
}

// On-demand pages count against the face and process budgets, warn once per face at a cap, draw missing glyphs without aborting, and report profiler counters.
JAGE_TEST(glyph_jobs, on_demand_pages_count_against_face_and_process_budgets_and_warn_once) {
    struct BudgetGuard { ui::GlyphPageBudget old; ~BudgetGuard() { (void)ui::set_glyph_page_budget(old); } };
    const std::vector<std::uint8_t> bytes = roboto_bytes();
    auto font = std::make_shared<a::Font>();
    std::string error;
    JAGE_CHECK(font->load(bytes, error));
    const std::size_t page_bytes = std::size_t{1} << 20;
    const std::size_t held = ui::glyph_pages_adopted_bytes();

    struct WarnCapture {
        std::size_t count = 0;
        std::string first;
        static void listen(const jage::core::Diagnostic& d, void* user, void*) {
            if (d.severity != jage::core::Severity::Warning || d.subsystem != "ui" || d.message.find("over the budget") == std::string_view::npos) return;
            auto* self = static_cast<WarnCapture*>(user);
            ++self->count;
            if (self->first.empty()) self->first = std::string(d.message);
        }
        WarnCapture() { jage::core::set_diagnostic_listener(&listen, this, nullptr); }
        ~WarnCapture() { jage::core::set_diagnostic_listener(nullptr, nullptr, nullptr); }
    };

    // 1. Face budget below one page: on-demand raster opens no page, warns once, preserves advances, and never hangs.
    {
        const BudgetGuard guard{ui::set_glyph_page_budget({page_bytes / 2, ui::kGlyphPageProcessBudget})};
        WarnCapture cap;
        ui::FontSet set;
        set.set_clock(ui::GlyphClock::Fixed);
        const std::size_t f = set.add_font("Roboto", font, 32);
        const ui::TextBlock b1 = settled_layout("Budget", style(), set);
        const ui::TextBlock b2 = settled_layout("MoreText", style(), set);
        std::size_t drawn = 0;
        for (const ui::GlyphQuad& q : b1.glyphs) drawn += !q.pending && q.w > 0 ? 1u : 0u;
        std::printf("    face cap on-demand: pages=%zu page_bytes=%zu drawn=%zu width=%.1f refused=%llu warnings=%zu (%s)\n",
                    set.face(f).page_count(), set.face(f).page_bytes(), drawn, static_cast<double>(b1.width),
                    static_cast<unsigned long long>(set.stats().glyphs_refused_budget), cap.count, cap.first.c_str());
        JAGE_CHECK(set.face(f).page_count() == 0 && set.face(f).page_bytes() == 0 && ui::glyph_pages_adopted_bytes() == held);
        JAGE_CHECK(b1.pending_glyphs == 0 && b2.pending_glyphs == 0 && b1.width > 30.0f && drawn == 0);
        JAGE_CHECK(set.stats().glyphs_refused_budget >= 6);
        JAGE_CHECK(cap.count == 1 && cap.first.find("Roboto") != std::string::npos);
    }

    // 2. Process budget fits one on-demand page across two faces: face 1 opens and counts it, face 2 warns once and opens none; freeing face 1 returns the bytes and records 0; profiler counters disambiguate sets, sanitise names, and run even when a tooltip is pending.
    {
        const BudgetGuard guard{ui::set_glyph_page_budget({page_bytes * 2, held + page_bytes + page_bytes / 2})};
        WarnCapture warn;
        std::string one_counter;
        {
            ui::FontSet one, two;
            one.set_clock(ui::GlyphClock::Fixed);
            two.set_clock(ui::GlyphClock::Fixed);
            const std::size_t f1 = one.add_font("My Font.v2", font, 32);
            const std::size_t f2 = two.add_font("My Font.v2", font, 32);
            one_counter = std::string(one.face(f1).counter_name());
            const std::string two_counter(two.face(f2).counter_name());
            JAGE_CHECK(one_counter != two_counter);
            JAGE_CHECK(one_counter.find("My_Font_v2") != std::string::npos && one_counter.find(' ') == std::string::npos);

            ui::TextStyle st1 = style();
            st1.font_family = "My Font.v2";
            const ui::TextBlock b1 = settled_layout("Alpha", st1, one);
            JAGE_CHECK(one.face(f1).page_count() == 1 && one.face(f1).page_bytes() == page_bytes && ui::glyph_pages_adopted_bytes() == held + page_bytes);
            std::size_t d1 = 0;
            for (const ui::GlyphQuad& q : b1.glyphs) d1 += !q.pending && q.w > 0 ? 1u : 0u;
            JAGE_CHECK(d1 == 5);

            jage::core::reset();
            one.record_profiler_counters();
            const jage::core::Capture cap_before = jage::core::capture();
            std::int64_t refused_before = -1;
            for (const jage::core::CounterSample& cs : cap_before.counters)
                if (cs.name == "ui.glyph_pages_refused") refused_before = cs.value;
            JAGE_CHECK(refused_before >= 0);

            const ui::TextBlock b2 = settled_layout("Beta", st1, two);
            std::size_t d2 = 0;
            for (const ui::GlyphQuad& q : b2.glyphs) d2 += !q.pending && q.w > 0 ? 1u : 0u;
            JAGE_CHECK(two.face(f2).page_count() == 0 && two.face(f2).page_bytes() == 0 && d2 == 0 && warn.count == 1);
            JAGE_CHECK(two.stats().glyphs_refused_budget == 4);
            JAGE_CHECK(ui::glyph_pages_adopted_bytes() == held + page_bytes);

            jage::core::reset();
            one.record_profiler_counters();
            const jage::core::Capture cap = jage::core::capture();
            std::int64_t total_c = -1, face_b = -1, proc_b = -1, refused_c = -1, face_c = -1;
            for (const jage::core::CounterSample& cs : cap.counters) {
                if (cs.name == "ui.glyph_pages_bytes") total_c = cs.value;
                else if (cs.name == "ui.glyph_pages_face_budget") face_b = cs.value;
                else if (cs.name == "ui.glyph_pages_process_budget") proc_b = cs.value;
                else if (cs.name == "ui.glyph_pages_refused") refused_c = cs.value;
                else if (cs.name == one_counter) face_c = cs.value;
            }
            std::printf("    process cap & counters: total=%lld face_budget=%lld proc_budget=%lld refused=%lld (%+lld) %s=%lld warnings=%zu\n",
                        static_cast<long long>(total_c), static_cast<long long>(face_b),
                        static_cast<long long>(proc_b), static_cast<long long>(refused_c),
                        static_cast<long long>(refused_c - refused_before), one_counter.c_str(),
                        static_cast<long long>(face_c), warn.count);
            JAGE_CHECK(total_c == static_cast<std::int64_t>(held + page_bytes));
            JAGE_CHECK(face_b == static_cast<std::int64_t>(page_bytes * 2));
            JAGE_CHECK(proc_b == static_cast<std::int64_t>(held + page_bytes + page_bytes / 2));
            JAGE_CHECK(refused_c - refused_before == 4);
            JAGE_CHECK(face_c == static_cast<std::int64_t>(page_bytes));
            jage::core::reset();
        }
        JAGE_CHECK(ui::glyph_pages_adopted_bytes() == held);
        const jage::core::Capture cap_after = jage::core::capture();
        std::int64_t zeroed_face = -1, after_total = -1;
        for (const jage::core::CounterSample& cs : cap_after.counters) {
            if (cs.name == one_counter) zeroed_face = cs.value;
            else if (cs.name == "ui.glyph_pages_bytes") after_total = cs.value;
        }
        JAGE_CHECK(zeroed_face == 0 && after_total == static_cast<std::int64_t>(held));
    }

    // 3. A pending tooltip on a Wall clock takes the incomplete-tooltip path in Painter::paint and still records glyph counters.
    {
        auto set = std::make_shared<ui::FontSet>();
        set->set_clock(ui::GlyphClock::Wall);
        (void)set->add_font("Roboto", font, 32);
        ui::hold_glyph_jobs(true);
        ui::Painter painter(set);
        ui::Document doc;
        JAGE_CHECK(doc.load_markup(R"(<UI><Button name="tip" text="" tooltip="PendingTip" style="font-family: Roboto; width: 100px; height: 30px; tooltip-delay: 0ms"/></UI>)"));
        doc.set_size(200, 100);
        doc.set_measure(painter.measure());
        JAGE_CHECK(doc.update());
        const ui::Element* tip = doc.find("tip");
        JAGE_CHECK(tip != nullptr);
        if (tip != nullptr) {
            doc.pointer_move(ui::PointerEvent{tip->box().world.x + 10.0f, tip->box().world.y + 10.0f});
            JAGE_CHECK(doc.update(0.05f));
            JAGE_CHECK(doc.tooltip_element() == tip);
            jage::core::reset();
            ui::DrawList list;
            painter.paint(doc, list);
            const std::size_t pending_tip = set->pending();
            ui::hold_glyph_jobs(false);
            set->settle();
            const jage::core::Capture cap = jage::core::capture();
            bool saw_total = false, saw_budget = false;
            for (const jage::core::CounterSample& cs : cap.counters) {
                if (cs.name == "ui.glyph_pages_bytes") saw_total = true;
                else if (cs.name == "ui.glyph_pages_process_budget") saw_budget = true;
            }
            std::printf("    pending tooltip paint: pending=%zu saw_total=%d saw_budget=%d\n", pending_tip, saw_total ? 1 : 0, saw_budget ? 1 : 0);
            JAGE_CHECK(pending_tip > 0 && saw_total && saw_budget);
        } else {
            ui::hold_glyph_jobs(false);
        }
    }
}

// A text drawn by hand is whole or not there: with a letter on its way it draws nothing and asks for another paint.
JAGE_TEST(glyph_jobs, a_text_drawn_by_hand_waits_for_its_last_letter) {
    const Pool pool(2);
    const auto set = roboto_set(ui::GlyphClock::Wall, false);
    (void)ui::layout_text("Hell", style(), *set);
    set->settle();
    ui::hold_glyph_jobs(true);
    const ui::TextBlock half = ui::layout_text("Hello", style(), *set);
    ui::DrawList list;
    list.text(half, *set, 0, 0, ui::Color::rgba(1, 1, 1, 1), 16);
    std::printf("    %u letter(s) on the way: %zu vertices, waits %d\n", half.pending_glyphs, list.vertices().size(), list.text_waiting() ? 1 : 0);
    JAGE_CHECK(half.pending_glyphs == 1 && list.vertices().empty() && list.text_waiting());
    ui::hold_glyph_jobs(false);
    set->settle();
    list.clear();
    const ui::TextBlock whole = ui::layout_text("Hello", style(), *set);
    list.text(whole, *set, 0, 0, ui::Color::rgba(1, 1, 1, 1), 16);
    JAGE_CHECK(whole.width == half.width && list.vertices().size() == 20 && !list.text_waiting());
}

// The per-user list takes the glyphs a text drew that no page set held; the recorded list for the build takes every glyph drawn.
JAGE_TEST(glyph_jobs, the_per_user_list_takes_only_glyphs_rasterised_on_demand) {
    const auto set = roboto_set(ui::GlyphClock::Fixed, true);
    (void)settled_layout("Ab\xC4\x80", style(), *set);  // U+0100 lies outside the Latin-1 set
    const std::vector<a::GlyphUse> all = set->drawn(), on_demand = set->drawn(true);
    const std::uint16_t extended = set->face(0).glyph_index(0x100);
    std::printf("    drawn %zu glyphs, %zu of them on demand\n", all.size(), on_demand.size());
    JAGE_CHECK(all.size() == 3 && on_demand.size() == 1 && on_demand[0].glyph == extended && set->stats().glyphs_from_sets > 0);
}

// A capture a script asks for during its update: the update laid out on the wall clock, the paint is a picture and draws every glyph whole.
JAGE_TEST(glyph_jobs, a_capture_asked_in_the_update_paints_every_glyph_the_update_asked_for) {
    const auto set = roboto_set(ui::GlyphClock::Wall, true);
    ui::hold_glyph_jobs(true);  // the jobs' timing out of the test: the update's requests wait
    ui::Painter painter(set);
    ui::Document doc;
    JAGE_CHECK(doc.load_markup(R"(<UI><Label text="&#x100;&#x102;&#x104;" style="font-family: Roboto"/></UI>)"));
    doc.set_size(300, 100);
    doc.set_measure(painter.measure());
    doc.update();
    const std::size_t pending = set->pending();
    ui::DrawList list;
    {
        const ui::PictureScope picture;  // the paint of a frame whose capture was asked in its update
        set->settle();
        painter.paint(doc, list);
    }
    ui::hold_glyph_jobs(false);
    const ui::GlyphStats s = set->stats();
    std::printf("    the update left %zu glyphs pending; the picture's paint: %zu texts waiting, %zu glyph quads drawn, %llu rasterised for the picture, %llu on jobs\n", pending, painter.texts_waiting(),
                painter.glyphs_drawn(), static_cast<unsigned long long>(s.rasterised_for_pictures), static_cast<unsigned long long>(s.rasterised_on_jobs));
    JAGE_CHECK(pending == 3 && painter.texts_waiting() == 0 && painter.glyphs_drawn() == 3 && s.rasterised_for_pictures == 3 && s.rasterised_on_jobs == 0);
}

// The largest set the writer may make (16 R8 and 20 RGBA8 pages, each kind's pages full) is read and taken whole by one face.
JAGE_TEST(glyph_jobs, the_largest_set_the_writer_may_make_is_taken_by_one_face) {
    const std::vector<std::uint8_t> bytes = roboto_bytes();
    auto font = std::make_shared<a::Font>();
    std::string error;
    JAGE_CHECK(font->load(bytes, error));
    a::GlyphPageSet largest;
    largest.font_hash = jage::core::sha256(bytes);
    largest.font_glyphs = font->glyph_count();
    const std::uint32_t pages = a::kGlyphSetMaxSdfPages + a::kGlyphSetMaxColorPages;
    for (std::uint32_t i = 0; i < pages; ++i) {
        // a 1023 x 512 glyph at each origin: the next one fits no earlier page of its kind
        largest.records.push_back({static_cast<std::uint16_t>(i + 1), static_cast<std::uint16_t>(i), 0, 0, 1023, 512, 0.0f, 0.0f, 1.0f});
        a::GlyphPageData page;
        page.kind = i < a::kGlyphSetMaxSdfPages ? a::GlyphPageKind::Sdf : a::GlyphPageKind::Color;
        page.cursor_x = 1024;
        page.shelf_height = 512;
        page.pixels.assign(std::size_t{512} * 1024 * page.bytes_per_pixel(), 0x20);
        largest.pages.push_back(std::move(page));
    }
    a::GlyphPageSet back;
    const bool read = a::read_glyph_pages(a::write_glyph_pages(largest), back, error);
    largest = a::GlyphPageSet{};
    ui::FontSet set;
    const std::size_t face = set.add_font("Roboto", font, 32);
    const std::size_t before = ui::glyph_pages_adopted_bytes();
    const bool taken = read && set.face(face).adopt_pages(back, error);
    std::printf("    %u pages read %d, taken %d, %zu bytes adopted of a face budget of %zu (%s)\n", pages, read ? 1 : 0, taken ? 1 : 0, ui::glyph_pages_adopted_bytes() - before, ui::kGlyphPageFaceBudget, error.c_str());
    JAGE_CHECK(read && taken && ui::glyph_pages_adopted_bytes() - before == ui::kGlyphPageFaceBudget && set.face(face).page_count() == pages);
}

// The load step on a copy of a code-built document (classes, inline style, a run-time sheet, Latin and kana): the live document stays
// unstyled, and its first wall-clock frame finds every face and glyph ready: nothing requested, nothing waiting, no picture counter.
JAGE_TEST(glyph_jobs, a_load_step_on_a_copy_prepares_what_the_first_wall_clock_frame_draws) {
    const Pool pool(2);
    auto fonts = std::make_shared<ui::FontSet>();
    std::string error;
    JAGE_CHECK(ui::load_default_fonts(*fonts, error));
    fonts->set_clock(ui::GlyphClock::Wall);
    ui::Document live;
    live.set_size(320, 120);
    JAGE_CHECK(live.add_stylesheet(".big { font-size: 26px; }", "run-time"));
    ui::Element& latin = live.root().add(ui::make_element("Label"));
    latin.set_text("Marker width 42");
    latin.add_class("big");
    ui::Element& kana = live.root().add(ui::make_element("Label"));
    kana.set_attribute("lang", "ja");
    kana.set_text("\xE3\x81\x82\xE3\x81\x84\xE3\x81\x86");
    kana.set_inline_property("font-size", "18px");
    const ui::GlyphStats before = fonts->stats();
    {
        const ui::LoadScope scope;
        const std::unique_ptr<ui::Document> copy = live.copy_for_load();
        ui::Painter painter(fonts);
        copy->set_measure(painter.measure());
        (void)copy->update(0);
        fonts->settle();
        ui::DrawList list;
        painter.paint(*copy, list);
        fonts->settle();
        JAGE_CHECK(copy->root().child_count() == 2 && copy->root().child(0)->has_class("big") && copy->root().child(1)->attribute("lang") == "ja");
    }
    const ui::GlyphStats loaded = fonts->stats();
    JAGE_CHECK(latin.style_dirty() && kana.style_dirty());  // the live tree was not touched
    ui::Painter live_painter(fonts);
    live.set_measure(live_painter.measure());
    const std::uint64_t misses = fonts->face_misses();
    (void)live.update(0);
    ui::DrawList frame;
    live_painter.paint(live, frame);
    const ui::GlyphStats after = fonts->stats();
    std::printf("    at load: %llu faces read, %llu glyphs rasterised; the first frame: %zu texts waiting, %llu new face misses, %zu pending, picture counters %llu and %llu\n",
                static_cast<unsigned long long>(loaded.faces_read_at_load - before.faces_read_at_load), static_cast<unsigned long long>(loaded.rasterised_at_load - before.rasterised_at_load),
                live_painter.texts_waiting(), static_cast<unsigned long long>(fonts->face_misses() - misses), fonts->pending(),
                static_cast<unsigned long long>(after.faces_read_for_pictures), static_cast<unsigned long long>(after.rasterised_for_pictures));
    // SC for the digits and spaces, Noto Sans for the Latin letters, JP for the kana
    JAGE_CHECK(loaded.faces_read_at_load - before.faces_read_at_load == 3 && loaded.rasterised_at_load > before.rasterised_at_load);
    JAGE_CHECK(live_painter.texts_waiting() == 0 && fonts->face_misses() == misses && fonts->pending() == 0);
    JAGE_CHECK(after.faces_read_for_pictures == 0 && after.rasterised_for_pictures == 0 && after.faces_read_on_jobs == 0 && after.rasterised_on_jobs == 0);
}

namespace {
void code_built(ui::Document& doc) {
    doc.set_size(320, 120);
    (void)doc.add_stylesheet(".big { font-size: 26px; transition: color 0.5s; }", "run-time");
    ui::Element& latin = doc.root().add(ui::make_element("Label"));
    latin.set_text("Marker width 42");
    latin.add_class("big");
    ui::Element& kana = doc.root().add(ui::make_element("Label"));
    kana.set_attribute("lang", "ja");
    kana.set_text("\xE3\x81\x82\xE3\x81\x84\xE3\x81\x86");
    kana.set_inline_property("font-size", "18px");
}
}  // namespace

// On a fixed clock the load step changes nothing a frame shows: the same document with and without it lays out, styles and paints the
// same first frame (last_style, issues, every vertex and index).
JAGE_TEST(glyph_jobs, a_load_step_leaves_the_first_fixed_clock_frame_unchanged) {
    std::string error;
    auto fonts_with = std::make_shared<ui::FontSet>(), fonts_without = std::make_shared<ui::FontSet>();
    JAGE_CHECK(ui::load_default_fonts(*fonts_with, error) && ui::load_default_fonts(*fonts_without, error));
    ui::Document with, without;
    code_built(with);
    code_built(without);
    {
        const ui::LoadScope scope;
        const std::unique_ptr<ui::Document> copy = with.copy_for_load();
        ui::Painter painter(fonts_with);
        copy->set_measure(painter.measure());
        (void)copy->update(0);
        fonts_with->settle();
        ui::DrawList list;
        painter.paint(*copy, list);
        fonts_with->settle();
    }
    const auto frame = [](ui::Document& doc, const std::shared_ptr<ui::FontSet>& fonts, ui::DrawList& out) {
        ui::Painter painter(fonts);
        doc.set_measure(painter.measure());
        (void)doc.update(0);
        fonts->settle();
        painter.paint(doc, out);
    };
    ui::DrawList a, b;
    frame(with, fonts_with, a);
    frame(without, fonts_without, b);
    const ui::StyleStats sa = with.last_style(), sb = without.last_style();
    const bool same_style = sa.elements == sb.elements && sa.selectors == sb.selectors && sa.rules == sb.rules && sa.declarations == sb.declarations && sa.var_resolutions == sb.var_resolutions;
    const bool same_draw = a.vertices().size() == b.vertices().size() && a.indices() == b.indices() && a.draw_count() == b.draw_count() &&
                           std::memcmp(a.vertices().data(), b.vertices().data(), a.vertices().size() * sizeof(ui::CanvasVertex)) == 0;
    std::printf("    with and without the load step: style elements %llu and %llu, issues %zu and %zu, vertices %zu and %zu, same draw %d\n",
                static_cast<unsigned long long>(sa.elements), static_cast<unsigned long long>(sb.elements), with.issues().size(), without.issues().size(), a.vertices().size(), b.vertices().size(), same_draw ? 1 : 0);
    JAGE_CHECK(same_style && with.issues().size() == without.issues().size() && same_draw && a.vertices().size() > 0);
}

namespace {
// A built client's tree whose folders list, so its sealed parts are found.
struct ListedTree final : p::MountedTree {
    std::map<std::string, std::vector<std::uint8_t>, std::less<>> files;
    bool read(std::string_view relative, std::vector<std::uint8_t>& out) const override {
        const auto it = files.find(relative);
        if (it == files.end()) return false;
        out = it->second;
        return true;
    }
    bool stat(std::string_view relative, p::FileInfo& out) const override {
        out = p::FileInfo{};
        out.name = std::string(p::file_name(relative));
        if (const auto it = files.find(relative); it != files.end()) { out.size = it->second.size(); return true; }
        const std::string prefix = relative.empty() ? std::string() : std::string(relative) + "/";
        for (const auto& [k, v] : files) if (k.starts_with(prefix)) { out.directory = true; return true; }
        return false;
    }
    bool list(std::string_view relative, std::vector<p::FileInfo>& out) const override {
        out.clear();
        const std::string prefix = relative.empty() ? std::string() : std::string(relative) + "/";
        for (const auto& [k, v] : files) {
            if (!k.starts_with(prefix)) continue;
            const std::string rest = k.substr(prefix.size());
            const std::size_t slash = rest.find('/');
            p::FileInfo fi;
            fi.name = rest.substr(0, slash);
            fi.directory = slash != std::string::npos;
            if (out.empty() || out.back().name != fi.name) out.push_back(std::move(fi));
        }
        return true;
    }
};
}  // namespace

// Acceptance (manual 28, "Sealed parts"): a part of the glyph table that holds the set of a face the table already has is refused whole with one Error.
JAGE_TEST(glyph_jobs, a_glyph_table_part_that_holds_a_face_again_is_refused_with_one_error) {
    a::GlyphTable table;
    table.sets.push_back(a::GlyphTableEntry{"fonts/NotoSansHebrew.ttf", 0, jage::core::sha256("font"), jage::core::sha256("key"), 4});
    const std::string json = a::glyph_table_json(table);
    auto tree = std::make_shared<ListedTree>();
    tree->files[std::string(a::kGlyphTablePath)] = std::vector<std::uint8_t>(json.begin(), json.end());
    tree->files["sealed/story/" + std::string(a::kGlyphTablePath)] = std::vector<std::uint8_t>(json.begin(), json.end());
    const jage::test::TempDir root_tmp("glyph-built-part-twice", false);
    const std::string root = p::normalize(root_tmp.path());
    p::mount(root, tree);
    struct Errors {
        std::vector<std::string> lines;
        jage::core::DiagnosticSink before = nullptr;
        void* before_user = nullptr;
    } said;
    said.before = jage::core::diagnostic_sink(&said.before_user);
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* u) {
        auto* s = static_cast<Errors*>(u);
        if (d.severity == jage::core::Severity::Error && d.subsystem == "ui") s->lines.emplace_back(d.message);
        if (s->before != nullptr) s->before(d, s->before_user);
    }, &said);
    {
        auto sets = std::make_shared<ui::ProjectGlyphSets>(root, std::string(JAGE_UI_FIXTURES) + "/fonts");
        ui::FontSet set;
        sets->name_default_faces(set);
        JAGE_CHECK(sets->built());
    }
    jage::core::set_diagnostic_sink(said.before, said.before_user);
    std::printf("    a part with the table's own set: %zu error(s): %s\n", said.lines.size(), said.lines.empty() ? "(none)" : said.lines.front().c_str());
    JAGE_CHECK(said.lines.size() == 1 && said.lines.front().starts_with("sealed/story/") && said.lines.front().find("fonts/NotoSansHebrew.ttf face 0 a second time") != std::string::npos);
    p::unmount(root);
}
