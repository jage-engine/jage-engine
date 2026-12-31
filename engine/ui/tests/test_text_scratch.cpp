#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "jage/assets/font.hpp"
#include "jage/platform/file.hpp"
#include "jage/test/alloc.hpp"
#include "jage/test/test.hpp"
#include "jage/ui/canvas.hpp"
#include "jage/ui/document.hpp"
#include "jage/ui/painter.hpp"
#include "jage/ui/text_layout.hpp"

namespace ui = jage::ui;
namespace a = jage::assets;
namespace p = jage::platform;

namespace {
// Latin, Arabic and Hebrew from the fixtures, then the default faces: Han, kana, Hangul, Thai and colour emoji.
std::shared_ptr<ui::FontSet> script_fonts() {
    auto set = std::make_shared<ui::FontSet>();
    std::vector<std::uint8_t> bytes;
    std::string error;
    const std::string fixtures = JAGE_UI_FIXTURES;
    const std::string_view latin[] = {"latin", "latin-ext", "greek", "cyrillic"}, arabic[] = {"arabic"}, hebrew[] = {"hebrew"};
    JAGE_CHECK(p::read_file(fixtures + "/../../../assets/tests/fixtures/font/Roboto-Regular.ttf", bytes) && ui::load_font_face(*set, "Roboto", bytes, latin, 32, error));
    JAGE_CHECK(p::read_file(fixtures + "/fonts/NotoNaskhArabic.ttf", bytes) && ui::load_font_face(*set, "NotoNaskhArabic", bytes, arabic, 32, error));
    JAGE_CHECK(p::read_file(fixtures + "/fonts/NotoSansHebrew.ttf", bytes) && ui::load_font_face(*set, "NotoSansHebrew", bytes, hebrew, 32, error));
    JAGE_CHECK(ui::load_default_fonts(*set, error));
    return set;
}

struct Case { std::string text; ui::TextStyle style; };
ui::TextStyle style(float max_width = 0) { ui::TextStyle s; s.font_size = 16; s.font_family = "Roboto"; s.max_width = max_width; return s; }

// The scripts and directions the engine lays out: ligatures and kerning, marks, right to left, mixed lines, wrapping, fallback faces.
std::vector<Case> corpus() {
    std::vector<Case> c;
    c.push_back({"office AVATAR Wave fi fl", style()});
    c.push_back({"Tre\xCC\x80s a\xCC\x88 e\xCC\x81\xCC\x82 combining marks", style()});
    c.push_back({"\xD9\x85\xD8\xB1\xD8\xAD\xD8\xA8\xD8\xA7 \xD8\xA8\xD8\xA7\xD9\x84\xD8\xB9\xD8\xA7\xD9\x84\xD9\x85 \xD9\x84\xD8\xA7", style(200)});
    c.push_back({"\xD7\xA9\xD7\x9C\xD7\x95\xD7\x9D 123 \xD7\xA2\xD7\x95\xD7\x9C\xD7\x9D 45", style()});
    c.push_back({"Hello \xD9\x85\xD8\xB1\xD8\xAD\xD8\xA8\xD8\xA7 world 123 \xD7\xA9\xD7\x9C\xD7\x95\xD7\x9D!", style()});
    ui::TextStyle ja = style(120);
    ja.language = "ja";
    c.push_back({"\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E\xE3\x81\xAE\xE6\x96\x87\xE7\xAB\xA0\xE3\x80\x81\xE3\x81\xA7\xE3\x81\x99\xE3\x80\x82\xE3\x80\x8C\xE5\xBC\x95\xE7\x94\xA8\xE3\x80\x8D\xE3\x83\x86\xE3\x82\xB9\xE3\x83\x88\xE3\x83\xBC\xE3\x81\xA3", ja});
    c.push_back({"\xE0\xB8\xAA\xE0\xB8\xA7\xE0\xB8\xB1\xE0\xB8\xAA\xE0\xB8\x94\xE0\xB8\xB5\xE0\xB8\x84\xE0\xB8\xA3\xE0\xB8\xB1\xE0\xB8\x9A \xE0\xB8\xA0\xE0\xB8\xB2\xE0\xB8\xA9\xE0\xB8\xB2\xE0\xB9\x84\xE0\xB8\x97\xE0\xB8\xA2\xE0\xB8\x81\xE0\xB8\xB4\xE0\xB9\x88\xE0\xB8\x99", style(90)});
    c.push_back({"family \xF0\x9F\x91\xA9\xE2\x80\x8D\xF0\x9F\x91\xA9\xE2\x80\x8D\xF0\x9F\x91\xA7 \xF0\x9F\x91\x8D\xF0\x9F\x8F\xBD", style()});
    ui::TextStyle rich = style();
    rich.rich_text = true;
    c.push_back({"<b>bold</b> and <color=#ff0000>red <i>italic</i></color> tail", rich});
    ui::TextStyle collapsed = style();
    collapsed.collapse_spaces = true;
    c.push_back({"tab\tand    many   spaces", collapsed});
    c.push_back({"one paragraph\ntwo paragraphs that wrap here\nthree", style(100)});
    ui::TextStyle spaced = style(150);
    spaced.letter_spacing = 1.5f;
    spaced.align = ui::TextAlign::Center;
    c.push_back({"Supercalifragilistic office words", spaced});
    ui::TextStyle rtl = style();
    rtl.direction = ui::TextDirection::Rtl;
    c.push_back({"(abc) [\xD7\xA9\xD7\x9C\xD7\x95\xD7\x9D] 7", rtl});
    return c;
}

bool same_block(const ui::TextBlock& x, const ui::TextBlock& y) {
    if (x.glyphs.size() != y.glyphs.size() || x.lines.size() != y.lines.size() || x.pens.size() != y.pens.size()) return false;
    for (std::size_t i = 0; i < x.glyphs.size(); ++i) {
        const ui::GlyphQuad& g = x.glyphs[i];
        const ui::GlyphQuad& h = y.glyphs[i];
        if (g.x != h.x || g.y != h.y || g.w != h.w || g.h != h.h || g.u0 != h.u0 || g.v0 != h.v0 || g.u1 != h.u1 || g.v1 != h.v1 || g.face != h.face || g.code_point != h.code_point ||
            g.unit != h.unit || g.texture_key != h.texture_key || g.color != h.color || g.pen_x != h.pen_x || g.base_y != h.base_y || g.glyph != h.glyph || g.pending != h.pending) return false;
    }
    for (std::size_t i = 0; i < x.lines.size(); ++i) {
        const ui::TextLine& l = x.lines[i];
        const ui::TextLine& m = y.lines[i];
        if (l.x != m.x || l.y != m.y || l.width != m.width || l.height != m.height || l.baseline != m.baseline || l.first_glyph != m.first_glyph || l.glyph_count != m.glyph_count ||
            l.first_unit != m.first_unit || l.end_unit != m.end_unit || l.rtl != m.rtl) return false;
    }
    for (std::size_t i = 0; i < x.pens.size(); ++i) {
        const ui::UnitPen& q = x.pens[i];
        const ui::UnitPen& r = y.pens[i];
        if (q.left != r.left || q.right != r.right || q.rtl != r.rtl || q.laid != r.laid || q.grapheme != r.grapheme) return false;
    }
    return x.width == y.width && x.height == y.height && x.baseline == y.baseline && x.right_to_left == y.right_to_left && x.face_pending == y.face_pending &&
           x.pending_glyphs == y.pending_glyphs && x.seq == y.seq && x.font_size == y.font_size;
}

// Every glyph of the cases placed: a fixed clock's layout leaves its misses to the settle.
void warm(std::span<const Case> cases, ui::FontSet& fonts) {
    for (int pass = 0; pass < 3; ++pass) {
        for (const Case& c : cases) (void)ui::layout_text(c.text, c.style, fonts);
        fonts.settle();
    }
}
}  // namespace

// For every reference text the block of the scratch overloads is the plain call's, glyph for glyph, line for line and pen for pen.
JAGE_TEST(text_layout, a_scratch_gives_the_blocks_of_the_plain_call) {
    const auto fonts = script_fonts();
    const std::vector<Case> cases = corpus();
    warm(cases, *fonts);
    ui::TextScratch scratch;
    ui::TextBlock out, from_shaped;
    ui::ShapedText shaped;
    int differ = 0, rtl = 0, wrapped = 0, pending = 0;
    for (const Case& c : cases) {
        const ui::TextBlock plain = ui::layout_text(c.text, c.style, *fonts);
        ui::layout_text(c.text, c.style, *fonts, scratch, out);
        ui::shape_text(c.text, c.style, *fonts, scratch, shaped);
        ui::layout_shaped_text(shaped, c.style, *fonts, scratch, from_shaped);
        float w = 0, h = 0, b = 0, w2 = 0, h2 = 0, b2 = 0;
        ui::measure_text(c.text, c.style, *fonts, w, h, b);
        ui::measure_text(c.text, c.style, *fonts, scratch, w2, h2, b2);
        const bool same = same_block(plain, out) && same_block(plain, from_shaped) && same_block(plain, ui::layout_shaped_text(ui::shape_text(c.text, c.style, *fonts), c.style, *fonts)) && w == w2 && h == h2 && b == b2;
        if (!same) { ++differ; std::printf("    differs: %s\n", c.text.c_str()); }
        rtl += plain.right_to_left ? 1 : 0;
        wrapped += plain.lines.size() > 1 ? 1 : 0;
        pending += static_cast<int>(plain.pending_glyphs);
    }
    std::printf("    %zu texts: %d right to left, %d on more than one line, %d glyphs pending\n", cases.size(), rtl, wrapped, pending);
    JAGE_CHECK(differ == 0 && rtl >= 2 && wrapped >= 3 && pending == 0);
}

// One scratch and one block through texts of every size, in two orders: each block is the plain call's.
JAGE_TEST(text_layout, a_scratch_carries_nothing_from_one_text_to_the_next) {
    const auto fonts = script_fonts();
    std::vector<Case> cases = corpus();
    std::string long_text;
    for (int i = 0; i < 40; ++i) long_text += "a long line of words " + std::to_string(i) + " ";
    cases.insert(cases.begin() + 3, Case{long_text, style(300)});
    cases.push_back(Case{"", style()});
    cases.push_back(Case{"x", style()});
    warm(cases, *fonts);
    std::vector<ui::TextBlock> plain;
    for (const Case& c : cases) plain.push_back(ui::layout_text(c.text, c.style, *fonts));
    ui::TextScratch scratch;
    ui::TextBlock out;
    int differ = 0;
    for (int order = 0; order < 2; ++order)
        for (std::size_t k = 0; k < cases.size(); ++k) {
            const std::size_t i = order == 0 ? k : cases.size() - 1 - k;
            ui::layout_text(cases[i].text, cases[i].style, *fonts, scratch, out);
            if (!same_block(plain[i], out)) { ++differ; std::printf("    differs in order %d: %s\n", order, cases[i].text.c_str()); }
        }
    JAGE_CHECK(differ == 0);
}

// With a warm scratch, 200 distinct texts no longer than the warm-up's lay out and measure without one allocation.
JAGE_TEST(text_layout, a_warm_scratch_lays_out_and_measures_new_text_without_allocating) {
    if (!jage::test_alloc::counts()) { std::printf("    %s\n", jage::test_alloc::not_counted()); return; }
    const auto fonts = script_fonts();
    std::vector<Case> kinds = corpus();
    std::vector<Case> warm_up, texts;
    for (const Case& k : kinds) warm_up.push_back(Case{k.text + " 0123456789 0123456789", k.style});
    for (int i = 0; i < 200; ++i) {
        const Case& k = kinds[static_cast<std::size_t>(i) % kinds.size()];
        texts.push_back(Case{k.text + " " + std::to_string(i * 7919), k.style});
    }
    warm(warm_up, *fonts);
    warm(texts, *fonts);  // the glyphs: the count is of the scratch, not of a face placing a glyph it never drew
    ui::TextScratch scratch;
    ui::TextBlock out;
    float w = 0, h = 0, b = 0;
    for (const Case& c : warm_up) { ui::layout_text(c.text, c.style, *fonts, scratch, out); ui::measure_text(c.text, c.style, *fonts, scratch, w, h, b); }
    const std::size_t warm_bytes = scratch.bytes();
    jage::test_alloc::start();
    std::size_t glyphs = 0;
    for (const Case& c : texts) {
        ui::layout_text(c.text, c.style, *fonts, scratch, out);
        glyphs += out.glyphs.size();
        ui::measure_text(c.text, c.style, *fonts, scratch, w, h, b);
    }
    const jage::test_alloc::Allocations got = jage::test_alloc::stop();
    std::printf("    200 texts, %zu glyphs: %llu allocations; scratch %zu bytes after the warm-up, %zu after\n", glyphs, static_cast<unsigned long long>(got.thread_count), warm_bytes, scratch.bytes());
    JAGE_CHECK(glyphs > 2000 && got.thread_count == 0 && scratch.bytes() == warm_bytes);
    // printed, not asserted: microseconds a layout without and with the scratch, best of three rounds
    double plain_us = 1e30, scratch_us = 1e30;
    for (int round = 0; round < 3; ++round) {
        auto t0 = std::chrono::steady_clock::now();
        for (const Case& c : texts) (void)ui::layout_text(c.text, c.style, *fonts);
        auto t1 = std::chrono::steady_clock::now();
        for (const Case& c : texts) ui::layout_text(c.text, c.style, *fonts, scratch, out);
        auto t2 = std::chrono::steady_clock::now();
        plain_us = std::min(plain_us, std::chrono::duration<double, std::micro>(t1 - t0).count() / 200);
        scratch_us = std::min(scratch_us, std::chrono::duration<double, std::micro>(t2 - t1).count() / 200);
    }
    std::printf("    a layout: %.2f us without a scratch, %.2f us with a warm one\n", plain_us, scratch_us);
}

// Once a shape scratch has shaped a run as long with a plan for the options, a new text allocates nothing.
JAGE_TEST(text_layout, a_warm_shape_scratch_shapes_new_text_without_allocating) {
    if (!jage::test_alloc::counts()) { std::printf("    %s\n", jage::test_alloc::not_counted()); return; }
    const auto fonts = script_fonts();
    const a::Font* roboto = fonts->face(fonts->find_family("Roboto")).font();
    const a::Font* naskh = fonts->face(fonts->find_family("NotoNaskhArabic")).font();
    const a::Font* thai = fonts->face(fonts->find_family("NotoSansThai")).font();
    JAGE_CHECK(roboto != nullptr && naskh != nullptr && thai != nullptr);
    if (roboto == nullptr || naskh == nullptr || thai == nullptr) return;
    struct Kind { const a::Font* font; std::u32string word; a::ShapeOptions options; };
    a::ShapeOptions latin, arabic, thai_options;
    latin.script = "Latn";
    arabic.script = "Arab";
    arabic.right_to_left = true;
    thai_options.script = "Thai";
    thai_options.language = "THA ";
    const Kind kinds[] = {
        {roboto, U"office AVATAR fi ", latin},
        {naskh, U"مرحبا لا بِسْمِ ", arabic},
        {thai, U"สวัสดี กิ่ ", thai_options},
    };
    std::vector<std::u32string> texts;
    for (int i = 0; i < 200; ++i) {
        std::u32string t = kinds[i % 3].word;
        for (const char c : std::to_string(i * 7919)) t.push_back(static_cast<char32_t>(c));
        texts.push_back(std::move(t));
    }
    a::ShapeScratch scratch;
    std::vector<a::ShapedGlyph> out;
    for (const Kind& k : kinds) {  // each kind's longest text: its plan and the arrays exist
        const std::u32string t = k.word + U"0123456789";
        JAGE_CHECK(k.font->shape(std::span<const char32_t>(t.data(), t.size()), k.options, out, scratch));
    }
    jage::test_alloc::start();
    std::size_t glyphs = 0;
    for (std::size_t i = 0; i < texts.size(); ++i) {
        const Kind& k = kinds[i % 3];
        if (k.font->shape(std::span<const char32_t>(texts[i].data(), texts[i].size()), k.options, out, scratch)) glyphs += out.size();
    }
    const jage::test_alloc::Allocations got = jage::test_alloc::stop();
    std::printf("    200 runs, %zu glyphs: %llu allocations, %llu plans, scratch %zu bytes\n", glyphs, static_cast<unsigned long long>(got.thread_count), static_cast<unsigned long long>(scratch.plans_built()), scratch.bytes());
    JAGE_CHECK(glyphs > 2000 && got.thread_count == 0 && scratch.plans_built() == 3);
    // printed, not asserted: microseconds a shaped run without and with the scratch, best of three rounds of the 200
    double plain_us = 1e30, scratch_us = 1e30;
    for (int round = 0; round < 3; ++round) {
        auto t0 = std::chrono::steady_clock::now();
        for (std::size_t i = 0; i < texts.size(); ++i) (void)kinds[i % 3].font->shape(std::span<const char32_t>(texts[i].data(), texts[i].size()), kinds[i % 3].options, out);
        auto t1 = std::chrono::steady_clock::now();
        for (std::size_t i = 0; i < texts.size(); ++i) (void)kinds[i % 3].font->shape(std::span<const char32_t>(texts[i].data(), texts[i].size()), kinds[i % 3].options, out, scratch);
        auto t2 = std::chrono::steady_clock::now();
        plain_us = std::min(plain_us, std::chrono::duration<double, std::micro>(t1 - t0).count() / 200);
        scratch_us = std::min(scratch_us, std::chrono::duration<double, std::micro>(t2 - t1).count() / 200);
    }
    std::printf("    a shaped run: %.2f us without a scratch (arrays and plan made per call), %.2f us with a warm one\n", plain_us, scratch_us);
}

// A paragraph over the cap leaves the scratch with room for the cap: the cap's paragraph again allocates nothing, the giant's arrays are gone.
JAGE_TEST(text_layout, a_scratch_returns_to_its_cap_after_a_giant_paragraph) {
    const auto fonts = script_fonts();
    const auto paragraph = [](std::size_t code_points) {
        std::string t;
        for (std::size_t i = 0; t.size() < code_points; ++i) t += "word" + std::to_string(i % 10) + ' ';
        t.resize(code_points);
        return t;
    };
    const std::string cap = paragraph(ui::kTextScratchCap), giant = paragraph(10 * ui::kTextScratchCap);
    const ui::TextStyle st = style(400);
    warm(std::vector<Case>{Case{cap, st}}, *fonts);
    ui::TextScratch scratch;
    ui::TextBlock out;
    float w = 0, h = 0, b = 0;
    ui::layout_text(cap, st, *fonts, scratch, out);
    ui::measure_text(cap, st, *fonts, scratch, w, h, b);
    const std::size_t at_cap = scratch.bytes();
    ui::layout_text(giant, st, *fonts, scratch, out);
    const std::size_t after_layout = scratch.bytes();
    ui::measure_text(giant, st, *fonts, scratch, w, h, b);
    const std::size_t after_measure = scratch.bytes();
    std::uint64_t again = 0;
    if (jage::test_alloc::counts()) {
        jage::test_alloc::start();
        ui::layout_text(cap, st, *fonts, scratch, out);
        ui::measure_text(cap, st, *fonts, scratch, w, h, b);
        again = jage::test_alloc::stop().thread_count;
    }
    std::printf("    %zu code points: %zu bytes; after %zu code points %zu (layout) and %zu (measure); the cap's paragraph again: %llu allocations\n", cap.size(), at_cap, giant.size(), after_layout,
                after_measure, static_cast<unsigned long long>(again));
    // kept: room for the cap's code points, up to four UTF-8 bytes each where an array counts bytes; the giant's own would be ten times the cap's
    JAGE_CHECK(at_cap > 0 && after_layout <= 2 * at_cap && after_measure <= 2 * at_cap && again == 0);
}

// Two threads, each with its own scratch, lay the reference texts out to the blocks of the plain call.
JAGE_TEST(text_layout, two_threads_with_their_own_scratch_lay_out_the_same) {
    const auto fonts = script_fonts();
    const std::vector<Case> cases = corpus();
    warm(cases, *fonts);
    std::vector<ui::TextBlock> plain;
    for (const Case& c : cases) plain.push_back(ui::layout_text(c.text, c.style, *fonts));
    std::atomic<int> differ{0};
    const auto run = [&] {
        ui::TextScratch scratch;
        ui::TextBlock out;
        for (int round = 0; round < 3; ++round)
            for (std::size_t i = 0; i < cases.size(); ++i) {
                ui::layout_text(cases[i].text, cases[i].style, *fonts, scratch, out);
                if (!same_block(plain[i], out)) differ.fetch_add(1);
            }
    };
    std::thread one(run), two(run);
    one.join();
    two.join();
    JAGE_CHECK(differ.load() == 0);
}

// The painter of the reference documents lays them out with a scratch of the caller's: what it holds afterwards (manual 12).
JAGE_TEST(text_layout, a_shared_scratch_after_the_reference_documents_holds_its_bytes) {
    const auto fonts = script_fonts();
    ui::TextScratch scratch;
    ui::Painter painter(fonts, &scratch);
    ui::DrawList draw;
    std::size_t texts = 0;
    for (const char* name : {"controls", "layout", "text", "cjk"}) {
        std::string markup;
        JAGE_CHECK(p::read_text(std::string(JAGE_UI_FIXTURES) + "/" + name + ".uxml", markup));
        ui::Document doc;
        const std::string dir = JAGE_UI_FIXTURES;
        JAGE_CHECK(doc.load_markup(markup, name, [&](std::string_view path, std::string& out) { return p::read_text(p::join(dir, std::string(path)), out); }));
        doc.set_size(400, 300);
        doc.set_measure(painter.measure());
        for (int frame = 0; frame < 3; ++frame) { (void)doc.update(); fonts->settle(); painter.paint(doc, draw); }
        texts += painter.texts_painted();
    }
    std::printf("    %zu texts painted: the shared scratch holds %zu bytes\n", texts, scratch.bytes());
    JAGE_CHECK(texts > 10 && scratch.bytes() > 0);
}

namespace {
// Two draw lists alike: the same vertices, indices and batches.
bool same_draw(const ui::DrawList& a, const ui::DrawList& b) {
    if (a.vertices().size() != b.vertices().size() || a.indices() != b.indices() || a.batches().size() != b.batches().size()) return false;
    if (!a.vertices().empty() && std::memcmp(a.vertices().data(), b.vertices().data(), a.vertices().size() * sizeof(ui::CanvasVertex)) != 0) return false;
    for (std::size_t i = 0; i < a.batches().size(); ++i)
        if (a.batches()[i].texture != b.batches()[i].texture || !(a.batches()[i].scissor == b.batches()[i].scissor) || a.batches()[i].first_index != b.batches()[i].first_index || a.batches()[i].index_count != b.batches()[i].index_count) return false;
    return true;
}
const char* const kPainterMarkup = R"(<UI><Label name="a" style="font-family: Roboto; font-size: 16px; width: 180px"/><Label name="cut" style="font-family: Roboto; font-size: 16px; width: 90px; overflow: hidden; white-space: nowrap; text-overflow: ellipsis"/></UI>)";
// One frame of a document: its texts set, laid out with every glyph placed, painted.
void frame(ui::Document& doc, ui::Painter& painter, ui::FontSet& fonts, const std::string& a, const std::string& cut, ui::DrawList& out) {
    doc.find("a")->set_text(a);
    doc.find("cut")->set_text(cut);
    (void)doc.update();
    fonts.settle();
    (void)doc.update();
    painter.paint(doc, out);
    fonts.settle();
    painter.paint(doc, out);
}
}  // namespace

// A painter that has laid texts out before paints what a fresh painter paints: a text a frame, so an element keeps an entry in use
// beside freed ones a later text takes, the spare runs hold the last text's and are refilled in place, the ellipsis search reuses its blocks.
JAGE_TEST(text_layout, a_painter_that_laid_texts_out_before_paints_what_a_fresh_one_paints) {
    const auto fonts = script_fonts();
    const std::vector<Case> cases = corpus();
    warm(cases, *fonts);
    ui::Document kept_doc;
    JAGE_CHECK(kept_doc.load_markup(kPainterMarkup));
    kept_doc.set_size(300, 200);
    ui::Painter kept(fonts);
    kept_doc.set_measure(kept.measure());
    ui::DrawList kept_draw, fresh_draw;
    int differ = 0, steps = 0;
    for (int round = 0; round < 2; ++round)
        for (std::size_t i = 0; i < cases.size(); ++i) {
            const std::string& a = cases[i].text;
            const std::string& cut = cases[(i + 3) % cases.size()].text;
            frame(kept_doc, kept, *fonts, a, cut, kept_draw);
            ui::Document fresh_doc;
            JAGE_CHECK(fresh_doc.load_markup(kPainterMarkup));
            fresh_doc.set_size(300, 200);
            ui::Painter fresh(fonts);
            fresh_doc.set_measure(fresh.measure());
            frame(fresh_doc, fresh, *fonts, a, cut, fresh_draw);
            ++steps;
            if (!same_draw(kept_draw, fresh_draw) || kept_doc.find("a")->box().rect.height != fresh_doc.find("a")->box().rect.height) { ++differ; std::printf("    differs: %s\n", a.c_str()); }
        }
    std::printf("    %d texts painted by a kept and by a fresh painter, %d differ; free entries taken %llu, spare runs refilled in place %llu\n", steps, differ,
                static_cast<unsigned long long>(kept.free_entries_taken()), static_cast<unsigned long long>(kept.spare_refills()));
    JAGE_CHECK(differ == 0 && steps == 2 * static_cast<int>(cases.size()) && kept.free_entries_taken() > 0 && kept.spare_refills() > 0);
}

// A font loaded again (a new serial) between two layouts through one scratch: its own plans, the plain call's block.
JAGE_TEST(text_layout, a_font_loaded_again_between_two_layouts_through_one_scratch_lays_out_the_same) {
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(p::read_file(std::string(JAGE_UI_FIXTURES) + "/../../../assets/tests/fixtures/font/Roboto-Regular.ttf", bytes));
    ui::TextScratch scratch;
    ui::TextBlock out;
    ui::TextStyle st = style(120);
    const std::string text = "office AVATAR fi fl Wave";
    std::uint64_t serial = 0;
    int differ = 0;
    for (int load = 0; load < 3; ++load) {
        ui::FontSet set;
        auto font = std::make_shared<a::Font>();
        std::string error;
        JAGE_CHECK(font->load(bytes, error));
        JAGE_CHECK(font->serial() != serial);
        serial = font->serial();
        (void)set.add_font("Roboto", font, 32);
        warm(std::vector<Case>{Case{text, st}}, set);
        const std::uint64_t plans = scratch.plans_built();
        ui::layout_text(text, st, set, scratch, out);
        if (!same_block(ui::layout_text(text, st, set), out) || scratch.plans_built() == plans) ++differ;
    }
    JAGE_CHECK(differ == 0);
}

// A painter's working copies of a text over the cap are let go: a book once in a label pins no megabytes after its text changes.
// The book ends in a CR LF, one unit of two code points, so the ellipsis search runs its binary search from the start.
JAGE_TEST(text_layout, a_painters_working_copies_return_to_the_cap_after_a_giant_text) {
    const auto fonts = script_fonts();
    std::string book;
    for (int i = 0; book.size() < 10 * ui::kTextScratchCap; ++i) book += "word" + std::to_string(i % 10) + ' ';
    book += "\r\n";
    ui::Document doc;
    JAGE_CHECK(doc.load_markup(kPainterMarkup));
    doc.set_size(300, 200);
    ui::Painter painter(fonts);
    doc.set_measure(painter.measure());
    ui::DrawList draw;
    frame(doc, painter, *fonts, "a short text", "short", draw);
    const std::size_t small = painter.working_bytes();
    frame(doc, painter, *fonts, book, book, draw);
    frame(doc, painter, *fonts, "a short text again", "short again", draw);
    const std::size_t after = painter.working_bytes();
    const std::size_t kept = painter.kept_text_bytes();
    std::printf("    working copies: %zu bytes with short texts, %zu after a text of %zu code points and short ones again; all text memory %zu\n", small, after, book.size(), kept);
    JAGE_CHECK(after < std::size_t{1} << 20 && kept < std::size_t{1} << 20);
}

// Bug: the text caches were pruned by a paint only, so a document that is laid out and never painted grew with every element that went.
JAGE_TEST(text_layout, a_document_updated_without_a_paint_keeps_its_text_caches_bounded) {
    const auto fonts = script_fonts();
    ui::Document doc;
    JAGE_CHECK(doc.load_markup("<UI><VisualElement name=\"list\" style=\"font-family: Roboto; font-size: 16px\"/></UI>"));
    doc.set_size(300, 200);
    ui::Painter painter(fonts);
    doc.set_measure(painter.measure());
    ui::Element* list = doc.find("list");
    std::size_t early = 0;
    for (int i = 0; i < 10'000; ++i) {
        list->clear_children();
        list->add(ui::make_element("Label")).set_text("row " + std::to_string(i % 1000));
        (void)doc.update();
        if (i == 999) early = painter.kept_text_bytes();
    }
    const std::size_t late = painter.kept_text_bytes();
    std::printf("    unpainted document: text caches of %zu KB after 1,000 updates, %zu KB after 10,000\n", early / 1024, late / 1024);
    JAGE_CHECK(early > 0 && late < 2 * early);
}

namespace {
// A book of `code_points` code points that ends in a CR LF (one unit of two code points: the ellipsis search runs its binary search).
std::string book_of(std::size_t code_points) {
    std::string book;
    for (int i = 0; book.size() + 2 < code_points; ++i) book += "word" + std::to_string(i % 10) + ' ';
    book.resize(code_points - 2);
    book += "\r\n";
    return book;
}
}  // namespace

// A panel built again and again in a window nobody paints, as a headless editor's Inspector at every pick, keeps the texts of its last builds only.
JAGE_TEST(text_layout, texts_nobody_asks_for_again_go_without_a_paint) {
    const auto fonts = script_fonts();
    const auto build = [](ui::Document& doc, int round) {
        doc.rebuild(*doc.find("panel"), [&](ui::Element& into) {
            for (int i = 0; i < 100; ++i) into.add(ui::make_element("Label")).set_text("row " + std::to_string(i) + " of build " + std::to_string(round));
        });
        (void)doc.update();
    };
    const char* const markup = R"(<UI><Label name="head" text="a heading that stays"/><VisualElement name="panel" style="font-family: Roboto; font-size: 16px"/></UI>)";
    ui::Document doc, fresh_doc;
    JAGE_CHECK(doc.load_markup(markup) && fresh_doc.load_markup(markup));
    ui::Painter painter(fonts), fresh(fonts);
    for (ui::Document* d : {&doc, &fresh_doc}) d->set_size(400, 4000);
    doc.set_measure(painter.measure());
    fresh_doc.set_measure(fresh.measure());
    std::size_t early = 0, late = 0;
    for (int round = 0; round < 200; ++round) {
        build(doc, round);
        std::size_t& most = round < 50 ? early : late;
        most = std::max(most, painter.kept_text_bytes());
    }
    std::printf("    200 builds of 100 texts and no paint: at most %zu bytes kept in the first 50, %zu after them\n", early, late);
    JAGE_CHECK(early > 0 && late < 2 * early);
    // what went is laid out again where it still shows
    build(fresh_doc, 199);
    ui::DrawList kept_draw, fresh_draw;
    for (int i = 0; i < 2; ++i) { fonts->settle(); (void)doc.update(); (void)fresh_doc.update(); painter.paint(doc, kept_draw); fresh.paint(fresh_doc, fresh_draw); }
    JAGE_CHECK(!kept_draw.vertices().empty() && same_draw(kept_draw, fresh_draw));
}

// An ellipsis label painted after a book's label in the same paint never takes the book's buffer: the second label is too narrow
// for one character and the ellipsis, so its search fits nothing; once the book's label goes short, neither keeps the book's room.
JAGE_TEST(text_layout, an_ellipsis_label_after_a_books_label_keeps_none_of_the_books_room) {
    const auto fonts = script_fonts();
    const std::string book = book_of(10 * ui::kTextScratchCap);
    ui::Document doc;
    JAGE_CHECK(doc.load_markup(R"(<UI><Label name="cut" style="font-family: Roboto; font-size: 16px; width: 90px; overflow: hidden; white-space: nowrap; text-overflow: ellipsis"/><Label name="narrow" style="font-family: Roboto; font-size: 16px; width: 3px; overflow: hidden; white-space: nowrap; text-overflow: ellipsis"/></UI>)"));
    doc.set_size(300, 200);
    ui::Painter painter(fonts);
    doc.set_measure(painter.measure());
    ui::DrawList draw;
    const auto show = [&](const std::string& cut, const std::string& narrow) {
        doc.find("cut")->set_text(cut);
        doc.find("narrow")->set_text(narrow);
        for (int i = 0; i < 2; ++i) { (void)doc.update(); fonts->settle(); (void)doc.update(); painter.paint(doc, draw); }
    };
    show("short", "abc");
    show(book, "a second text");
    show("short again", "a second text");
    const std::size_t narrow = painter.kept_text_bytes(*doc.find("narrow")), all = painter.kept_text_bytes();
    std::printf("    after the book's label went short: the narrow label keeps %zu bytes, the painter %zu\n", narrow, all);
    JAGE_CHECK(narrow < std::size_t{64} << 10 && all < std::size_t{64} << 10);  // the texts' strings included
}

// A giant tooltip, then a short one: the tooltip's block keeps none of the giant's room.
JAGE_TEST(text_layout, a_short_tooltip_after_a_giant_one_keeps_none_of_its_room) {
    const auto fonts = script_fonts();
    ui::Document doc;
    JAGE_CHECK(doc.load_markup(R"(<UI><Button name="tip" text="b" tooltip="a" style="font-family: Roboto; width: 100px; height: 30px; tooltip-delay: 0ms"/></UI>)"));
    doc.set_size(400, 300);
    ui::Painter painter(fonts);
    doc.set_measure(painter.measure());
    ui::DrawList draw;
    ui::Element* tip = doc.find("tip");
    (void)doc.update();
    doc.pointer_move(ui::PointerEvent{tip->box().world.x + 10.0f, tip->box().world.y + 10.0f});
    const auto show = [&](const std::string& text) {
        tip->set_attribute("tooltip", text);
        for (int i = 0; i < 2; ++i) { (void)doc.update(0.05f); fonts->settle(); painter.paint(doc, draw); }
    };
    show(book_of(10 * ui::kTextScratchCap));
    const bool shown = doc.tooltip_element() == tip;
    show("a short tip");
    const std::size_t all = painter.kept_text_bytes();
    std::printf("    a tooltip shown %d; after a short tooltip the painter keeps %zu bytes\n", shown ? 1 : 0, all);
    JAGE_CHECK(shown && all < std::size_t{32} << 10);  // the tooltip's text string included
}

// An element's own blocks follow the one rule: a text whose room stays within twice the cap keeps it under the next text, one beyond it does not.
JAGE_TEST(text_layout, an_elements_blocks_keep_room_within_twice_the_cap_and_release_room_beyond) {
    const auto fonts = script_fonts();
    ui::Document doc;
    JAGE_CHECK(doc.load_markup(R"(<UI><Label name="within" style="font-family: Roboto; font-size: 16px; width: 280px"/><Label name="beyond" style="font-family: Roboto; font-size: 16px; width: 280px"/></UI>)"));
    doc.set_size(300, 400);
    ui::Painter painter(fonts);
    doc.set_measure(painter.measure());
    ui::DrawList draw;
    const auto show = [&](const char* name, const std::string& text) {
        doc.find(name)->set_text(text);
        for (int i = 0; i < 3; ++i) { (void)doc.update(); fonts->settle(); (void)doc.update(); painter.paint(doc, draw); }
        return painter.kept_text_bytes(*doc.find(name));
    };
    const std::size_t small = show("within", "short");
    (void)show("beyond", "short");
    (void)show("within", book_of(5000));
    const std::size_t after_within = show("within", "short");
    (void)show("beyond", book_of(10 * ui::kTextScratchCap));
    const std::size_t after_beyond = show("beyond", "short");
    std::printf("    the element's bytes: %zu short, %zu after a 5,000 code-point text, %zu after a 40,960 code-point one\n", small, after_within, after_beyond);
    JAGE_CHECK(after_within > small && after_within < std::size_t{2} << 20 && after_beyond < std::size_t{16} << 10);  // the element's text strings included
}
