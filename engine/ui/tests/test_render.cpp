#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <initializer_list>
#include <map>
#include <memory>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/assets/font.hpp"
#include "jage/assets/glyph_list.hpp"
#include "jage/assets/glyph_pages.hpp"
#include "jage/core/command.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/engine_part.hpp"
#include "jage/core/json.hpp"
#include "jage/core/sha256.hpp"
#include "jage/assets/image.hpp"
#include "jage/core/profiler.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/inject.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/system_font.hpp"
#if defined(__APPLE__)
#include <TargetConditionals.h>
#if !TARGET_OS_IPHONE
#include <CoreFoundation/CoreFoundation.h>
#include <CoreText/CoreText.h>
#endif
#endif
#include "jage/platform/time.hpp"
#include "jage/platform/window.hpp"
#include "jage/rhi/frame_uploads.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/test/reference.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"
#include "jage/text/unicode.hpp"
#include "jage/ui/canvas.hpp"
#include "jage/ui/device_textures.hpp"
#include "jage/ui/document.hpp"
#include "jage/ui/painter.hpp"
#include "jage/ui/renderer.hpp"
#include "jage/ui/text_layout.hpp"
#include "../../rhi/tests/pausable_device.hpp"

#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

namespace ui = jage::ui;
namespace p = jage::platform;

namespace {

std::string fixture(const char* name) { return std::string(JAGE_UI_FIXTURES) + "/" + name; }
// A fixed clock's layout leaves its misses to settle(): the layout after the settle has every quad.
ui::TextBlock settled_layout(std::string_view text, const ui::TextStyle& st, ui::FontSet& set) {
    const ui::TextBlock first = ui::layout_text(text, st, set);
    if (first.pending_glyphs == 0) return first;
    set.settle();
    return ui::layout_text(text, st, set);
}
std::shared_ptr<ui::FontSet> load_fonts() {
    auto set = std::make_shared<ui::FontSet>();
    std::vector<std::uint8_t> bytes;
    std::string error;
    const std::string_view latin[] = {"latin", "latin-ext", "greek", "cyrillic"};
    if (p::read_file(std::string(JAGE_UI_FIXTURES) + "/../../../assets/tests/fixtures/font/Roboto-Regular.ttf", bytes) && !ui::load_font_face(*set, "Roboto", bytes, latin, 32, error)) std::printf("    Roboto: %s\n", error.c_str());
    const std::string_view arabic[] = {"arabic"};
    if (p::read_file(fixture("fonts/NotoNaskhArabic.ttf"), bytes) && !ui::load_font_face(*set, "NotoNaskhArabic", bytes, arabic, 32, error)) std::printf("    Naskh: %s\n", error.c_str());
    const std::string_view hebrew[] = {"hebrew"};
    if (p::read_file(fixture("fonts/NotoSansHebrew.ttf"), bytes) && !ui::load_font_face(*set, "NotoSansHebrew", bytes, hebrew, 32, error)) std::printf("    Hebrew: %s\n", error.c_str());
    return set;
}
}  // namespace

JAGE_TEST(text_layout, kerning_lookup_is_indexed_not_a_scan_of_the_pair_list) {
    // FontSet::kerning uses an index, not a scan of the atlas pair list per glyph pair (40000 pairs)
    constexpr std::uint32_t kPairs = 40000;
    jage::assets::FontAtlas atlas;
    atlas.pixel_size = 32;
    for (std::uint32_t i = 0; i < kPairs; ++i) atlas.kerning.emplace_back(jage::assets::kerning_key(0x41u + i / 200u, 0x20u + i % 200u), static_cast<float>(i + 1));
    atlas.kerning.emplace_back(jage::assets::kerning_key(0x41u, 0x20u), 999.0f);  // a repeated key: the first entry wins, as in the scan
    atlas.kerning.emplace_back(jage::assets::kerning_key(0, 0x20u), -1.0f);                         // left 0, right 0x20
    ui::FontSet set;
    const std::size_t face = set.add("Synthetic", std::move(atlas));
    bool all = true;
    for (std::uint32_t i = 0; i < kPairs; ++i) all = all && set.kerning(face, 0x41u + i / 200u, 0x20u + i % 200u) == static_cast<float>(i + 1);
    JAGE_CHECK(all);
    // the index holds one entry per distinct key (the repeated key is dropped, left 0 adds one): every lookup is one hash probe, not a scan of the pair list
    JAGE_CHECK(set.face(face).kerning_index.size() == kPairs + 1u && set.face(face).atlas.kerning.size() == kPairs + 2u);
    JAGE_CHECK(set.kerning(face, 0, 0x20) == -1.0f);
    JAGE_CHECK(set.kerning(face, 0x41, 0x20 + 200) == 0.0f && set.kerning(face, 0x7FFF, 0x20) == 0.0f);
    // a left code point past U+0F10 is looked up like any other
    JAGE_CHECK(set.kerning(face, 0x1000, 0x20) == 0.0f);
}

JAGE_TEST(text_layout, kerning_keys_hold_every_code_point_without_wrapping) {
    // the 32-bit pair key wrapped for a left code point from U+0F10 and never matched
    namespace as = jage::assets;
    auto old_key = [](std::uint32_t left, std::uint32_t right) { return static_cast<std::uint32_t>(left * 0x110000ull + right); };
    // Vietnamese (U+1EA0 + V) and CJK (U+4E00 + U+4E01) pairs, each with a low pair whose former key was equal
    JAGE_CHECK(old_key(0x1EA0, 0x56) == old_key(0x81, 0xF0056) && old_key(0x4E00, 0x4E01) == old_key(0x2B4, 0xC4E01));
    as::FontAtlas atlas;
    atlas.pixel_size = 32;
    atlas.kerning = {{as::kerning_key(0x81, 0xF0056), -1.0f}, {as::kerning_key(0x1EA0, 0x56), -2.0f}, {as::kerning_key(0x2B4, 0xC4E01), -3.0f}, {as::kerning_key(0x4E00, 0x4E01), -4.0f}, {as::kerning_key(0xAC00, 0xAC01), -5.0f}, {as::kerning_key(0x10FFFF, 0x10FFFF), -6.0f}};
    ui::FontSet set;
    const std::size_t face = set.add("Synthetic", std::move(atlas));
    JAGE_CHECK(set.kerning(face, 0x1EA0, 0x56) == -2.0f && set.kerning(face, 0x81, 0xF0056) == -1.0f);
    JAGE_CHECK(set.kerning(face, 0x4E00, 0x4E01) == -4.0f && set.kerning(face, 0x2B4, 0xC4E01) == -3.0f);
    JAGE_CHECK(set.kerning(face, 0xAC00, 0xAC01) == -5.0f && set.kerning(face, 0x10FFFF, 0x10FFFF) == -6.0f);
    JAGE_CHECK(set.kerning(face, 0x1EA0, 0x57) == 0.0f && set.kerning(face, 0x4E01, 0x4E00) == 0.0f);
    // a real pair of the Roboto fixture past U+0F10: left single quotation mark + A
    auto fonts = load_fonts();
    JAGE_CHECK(fonts->count() >= 1 && fonts->kerning(0, 0x2018, 'A') < 0 && fonts->kerning(0, 'A', 'V') < 0);
}

JAGE_TEST(text_layout, atlases_fallbacks_wrapping_bidi_and_shaping) {
    auto fonts = load_fonts();
    JAGE_CHECK(fonts->count() == 3);
    ui::TextStyle st;
    st.font_size = 16;
    st.font_family = "Roboto";
    ui::TextBlock b = settled_layout("Hello World", st, *fonts);
    JAGE_CHECK(b.lines.size() == 1 && b.glyphs.size() == 10 && b.width > 60 && b.width < 120 && b.height == 20);  // the space has no quad
    JAGE_CHECK(b.glyphs[0].code_point == 'H' && b.glyphs[0].x < b.glyphs[1].x);
    // wrapping at spaces inside the width
    st.max_width = 60;
    b = settled_layout("Hello World again", st, *fonts);
    JAGE_CHECK(b.lines.size() == 3 && b.lines[1].y == 20 && b.height == 60);
    // CSS overflow-wrap: normal keeps a word wider than the line whole (it overflows), and the rest still wraps
    b = settled_layout("Supercalifragilistic", st, *fonts);
    JAGE_CHECK(b.lines.size() == 1 && b.width > 60);
    b = settled_layout("Supercalifragilistic is long", st, *fonts);
    JAGE_CHECK(b.lines.size() == 2 && b.glyphs.size() == 26);
    // overflow-wrap: anywhere splits it between characters
    st.overflow_wrap = ui::OverflowWrap::Anywhere;
    b = settled_layout("Supercalifragilistic", st, *fonts);
    JAGE_CHECK(b.lines.size() >= 2 && b.width <= 60);
    st.overflow_wrap = ui::OverflowWrap::Normal;
    // CJK breaks between any characters (the default measure; Roboto has no CJK glyphs so quads are skipped, the breaks still happen)
    st.max_width = 0;
    // Arabic: shaped presentation forms from the Naskh face, laid out right to left and right aligned inside a width
    st.max_width = 200;
    b = settled_layout("مرحبا بالعالم", st, *fonts);
    JAGE_CHECK(b.right_to_left && b.lines.size() == 1 && !b.glyphs.empty());
    bool all_naskh = true, presentation = false;
    for (const ui::GlyphQuad& g : b.glyphs) { if (fonts->face(g.face).family != "NotoNaskhArabic") all_naskh = false; if (g.code_point >= 0xFB50 && g.code_point <= 0xFEFF) presentation = true; }
    JAGE_CHECK(all_naskh && presentation);
    JAGE_CHECK(b.glyphs.back().x + b.glyphs.back().w > 150);  // right aligned: the visual end sits at the right edge
    // the first logical letter (meem, unit 0) is the rightmost glyph
    float max_x = 0; int unit_of_max = -1;
    for (const ui::GlyphQuad& g : b.glyphs) if (g.x > max_x) { max_x = g.x; unit_of_max = g.unit; }
    JAGE_CHECK(unit_of_max == 0);
    // mixed: Hebrew word inside Latin keeps Latin order and reverses the Hebrew run
    st.max_width = 0;
    b = settled_layout("abc שלום def", st, *fonts);
    JAGE_CHECK(b.lines.size() == 1 && !b.right_to_left);
    const ui::GlyphQuad* shin = nullptr; const ui::GlyphQuad* mem = nullptr;
    for (const ui::GlyphQuad& g : b.glyphs) { if (g.code_point == 0x05E9) shin = &g; if (g.code_point == 0x05DD) mem = &g; }
    JAGE_CHECK(shin != nullptr && mem != nullptr && shin->x > mem->x && fonts->face(shin->face).family == "NotoSansHebrew");
    // Persian and Urdu letters shape through the extended forms
    b = settled_layout("پنجاب", st, *fonts);
    bool peh_form = false;
    for (const ui::GlyphQuad& g : b.glyphs) if (g.code_point >= 0xFB56 && g.code_point <= 0xFB59) peh_form = true;
    JAGE_CHECK(peh_form);
    // caret mapping
    st.font_size = 16;
    b = settled_layout("abc", st, *fonts);
    JAGE_CHECK(b.caret_x(0, 0) == 0 && b.caret_x(3, 0) > b.caret_x(1, 0) && b.caret_x(1, 0) > 0);
    // measure matches layout
    float w, h, base;
    ui::measure_text("abc", st, *fonts, w, h, base);
    JAGE_CHECK(w == b.width && h == b.height);
}

JAGE_TEST(canvas, draw_list_batches_clip_and_nine_slice) {
    ui::DrawList list;
    const float radii[4] = {4, 4, 4, 4};
    list.rect(ui::Rect{0, 0, 10, 10}, ui::Color::rgba(1, 0, 0, 1));
    list.rect(ui::Rect{10, 0, 10, 10}, ui::Color::rgba(0, 1, 0, 1), radii);
    const float widths[4] = {1, 1, 1, 1};
    list.border(ui::Rect{0, 0, 20, 20}, ui::Color::rgba(0, 0, 1, 1), widths);
    JAGE_CHECK(list.batches().size() == 1 && list.triangle_count() == 12);  // 2 rects + 4 border strips, one batch
    ui::TextureRef tex{42, 30, 30};
    list.image(ui::Rect{0, 0, 30, 30}, tex, ui::Color::rgba(1, 1, 1, 1));
    JAGE_CHECK(list.batches().size() == 1 && list.batches()[0].texture == 42 && list.batches()[0].untextured);  // the plain quads take the image's batch
    const float slice[4] = {10, 10, 10, 10};
    list.image_sliced(ui::Rect{0, 0, 100, 50}, tex, ui::Color::rgba(1, 1, 1, 1), slice);
    JAGE_CHECK(list.batches().size() == 1 && list.batches()[0].index_count == 6 * 16);  // and it grows
    list.image(ui::Rect{0, 0, 30, 30}, ui::TextureRef{43, 30, 30}, ui::Color::rgba(1, 1, 1, 1));
    JAGE_CHECK(list.batches().size() == 2 && list.batches()[1].texture == 43 && !list.batches()[1].untextured);  // another texture is another draw
    list.push_clip(ui::Rect{5, 5, 10, 10});
    list.push_clip(ui::Rect{0, 0, 8, 100});
    list.rect(ui::Rect{0, 0, 50, 50}, ui::Color::rgba(1, 1, 1, 1));
    JAGE_CHECK(list.batches().size() == 3 && list.batches()[2].scissor.x == 5 && list.batches()[2].scissor.width == 3);
    list.pop_clip(); list.pop_clip();
    list.push_opacity(0.5f);
    list.rect(ui::Rect{0, 0, 1, 1}, ui::Color::rgba(1, 1, 1, 1));
    JAGE_CHECK((list.vertices().back().color >> 24) == 128);
    list.pop_opacity();
    const float tri[] = {0, 0, 10, 0, 10, 10, 0, 10};
    list.polygon(tri, ui::Color::rgba(1, 1, 1, 1));
    JAGE_CHECK(list.triangle_count() >= 2);
    list.polyline(tri, 2, ui::Color::rgba(1, 1, 1, 1), true);
    JAGE_CHECK(list.draw_count() == 4);
    list.clear();
    JAGE_CHECK(list.vertices().empty() && list.batches().empty());
}

// Slices shrunk until they meet share one inner edge: width 3 with 21 and 21 put the two edges a float step apart, covering a seam twice
JAGE_TEST(canvas, sliced_image_slices_that_meet_share_one_edge) {
    ui::DrawList list;
    const ui::TextureRef tex{43, 64, 64};
    const float slice[4] = {0, 21, 0, 21};
    list.image_sliced(ui::Rect{0, 0, 3, 40}, tex, ui::Color::rgba(1, 1, 1, 1), slice);
    const auto& v = list.vertices();
    JAGE_CHECK(v.size() == 8);  // the two side slices, no middle
    if (v.size() < 8) return;
    std::printf("    left slice ends at %.9g, right slice starts at %.9g\n", static_cast<double>(v[1].x), static_cast<double>(v[4].x));
    JAGE_CHECK(v[1].x == v[4].x && std::abs(v[4].x - 1.5f) < 1e-5f);
}

// Insets wider or higher than the texture, or its sprite's rect, share it: no quad's texture coordinates run backwards; negative ones are 0.
JAGE_TEST(canvas, sliced_insets_beyond_the_texture_never_invert_the_middle) {
    const ui::TextureRef tex{44, 32, 24};
    const auto inverted = [](const ui::DrawList& list) {
        int bad = 0;
        const auto& v = list.vertices();
        for (std::size_t i = 0; i + 3 < v.size(); i += 4)
            if (v[i].u > v[i + 1].u || v[i].v > v[i + 3].v || v[i].u < 0 || v[i + 1].u > 1 || v[i].v < 0 || v[i + 3].v > 1) ++bad;
        return v.empty() ? -1 : bad;
    };
    const float over[4] = {16, 20, 16, 20}, one_over[4] = {30, 50, 0, 10}, negative[4] = {-10, 8, -5, 8};
    const ui::Rect sub{8, 4, 16, 12};
    int found[6];
    int k = 0;
    for (const float* slice : {over, one_over, negative}) {
        ui::DrawList whole, sprite;
        whole.image_sliced(ui::Rect{0, 0, 100, 80}, tex, ui::Color::rgba(1, 1, 1, 1), slice);
        sprite.image_sliced(ui::Rect{0, 0, 100, 80}, tex, ui::Color::rgba(1, 1, 1, 1), slice, 1, sub);
        found[k++] = inverted(whole);
        found[k++] = inverted(sprite);
    }
    std::printf("    inverted quads: %d %d, %d %d, %d %d\n", found[0], found[1], found[2], found[3], found[4], found[5]);
    for (const int n : found) JAGE_CHECK(n == 0);
    // 20 + 20 of a 32 texel width share it as 16 and 16: the middle column is one texel line, at u 0.5
    ui::DrawList list;
    list.image_sliced(ui::Rect{0, 0, 100, 80}, tex, ui::Color::rgba(1, 1, 1, 1), over);
    JAGE_CHECK(list.vertices().size() == 36 && list.vertices()[4].u == 0.5f && list.vertices()[5].u == 0.5f && list.vertices()[1].x == 16);
}

// Opposite slices exceeding a box shrink on their own axis only; the other axis keeps its full caps, and the sub-rect overload matches.
JAGE_TEST(canvas, sliced_image_shrinks_each_axis_independently) {
    const ui::TextureRef tex{45, 96, 40};
    const float slice[4] = {18, 22, 18, 22};
    const ui::Rect full_sub{0, 0, 96, 40};
    const auto approx = [](float a, float b) { return std::abs(a - b) < 1e-4f; };
    const auto equal_lists = [](const ui::DrawList& a, const ui::DrawList& b) {
        if (a.vertices().size() != b.vertices().size() || a.indices().size() != b.indices().size()) return false;
        if (a.indices() != b.indices()) return false;
        for (std::size_t i = 0; i < a.vertices().size(); ++i) {
            const auto& va = a.vertices()[i];
            const auto& vb = b.vertices()[i];
            if (va.x != vb.x || va.y != vb.y || va.u != vb.u || va.v != vb.v || va.color != vb.color) return false;
        }
        return true;
    };
    const auto cell_rect = [](const ui::DrawList& list, std::size_t cell) {
        const auto& v = list.vertices();
        const std::size_t o = cell * 4;
        return ui::Rect{v[o].x, v[o].y, v[o + 1].x - v[o].x, v[o + 2].y - v[o].y};
    };

    // 1. 100 x 26: vertical shrinks to 13 + 13 (no middle row), horizontal caps stay 22 wide.
    ui::DrawList wide, wide_sub;
    wide.image_sliced(ui::Rect{0, 0, 100, 26}, tex, ui::Color::rgba(1, 1, 1, 1), slice, 1);
    wide_sub.image_sliced(ui::Rect{0, 0, 100, 26}, tex, ui::Color::rgba(1, 1, 1, 1), slice, 1, full_sub);
    JAGE_CHECK(wide.vertices().size() == 24);
    if (wide.vertices().size() == 24) {
        const ui::Rect tl = cell_rect(wide, 0), tm = cell_rect(wide, 1), tr = cell_rect(wide, 2);
        const ui::Rect bl = cell_rect(wide, 3), br = cell_rect(wide, 5);
        std::printf("    100x26: cells=%zu tl=(%.4g,%.4g %.4gx%.4g) tm_w=%.4g tr_w=%.4g bl_y=%.4g br_h=%.4g\n",
                    wide.vertices().size() / 4, static_cast<double>(tl.x), static_cast<double>(tl.y),
                    static_cast<double>(tl.width), static_cast<double>(tl.height), static_cast<double>(tm.width),
                    static_cast<double>(tr.width), static_cast<double>(bl.y), static_cast<double>(br.height));
        JAGE_CHECK(approx(tl.width, 22) && approx(tm.width, 56) && approx(tr.width, 22));
        JAGE_CHECK(approx(tl.height, 13) && approx(bl.height, 13) && tl.y + tl.height == bl.y);
    }
    JAGE_CHECK(equal_lists(wide, wide_sub));

    // 2. 30 x 100: horizontal shrinks to 15 + 15 (no middle column), vertical caps stay 18 high.
    ui::DrawList tall, tall_sub;
    tall.image_sliced(ui::Rect{0, 0, 30, 100}, tex, ui::Color::rgba(1, 1, 1, 1), slice, 1);
    tall_sub.image_sliced(ui::Rect{0, 0, 30, 100}, tex, ui::Color::rgba(1, 1, 1, 1), slice, 1, full_sub);
    JAGE_CHECK(tall.vertices().size() == 24);
    if (tall.vertices().size() == 24) {
        const ui::Rect tl = cell_rect(tall, 0), tr = cell_rect(tall, 1), ml = cell_rect(tall, 2), bl = cell_rect(tall, 4);
        std::printf("    30x100: cells=%zu tl=(%.4gx%.4g) tr_x=%.4g tr_w=%.4g ml_h=%.4g bl_h=%.4g\n",
                    tall.vertices().size() / 4, static_cast<double>(tl.width), static_cast<double>(tl.height),
                    static_cast<double>(tr.x), static_cast<double>(tr.width), static_cast<double>(ml.height),
                    static_cast<double>(bl.height));
        JAGE_CHECK(approx(tl.width, 15) && approx(tr.width, 15) && tl.x + tl.width == tr.x);
        JAGE_CHECK(approx(tl.height, 18) && approx(ml.height, 64) && approx(bl.height, 18));
    }
    JAGE_CHECK(equal_lists(tall, tall_sub));

    // 3. 20 x 20: both axes shrink independently to 10 + 10 (4 cells, no middle row or column).
    ui::DrawList tiny, tiny_sub;
    tiny.image_sliced(ui::Rect{0, 0, 20, 20}, tex, ui::Color::rgba(1, 1, 1, 1), slice, 1);
    tiny_sub.image_sliced(ui::Rect{0, 0, 20, 20}, tex, ui::Color::rgba(1, 1, 1, 1), slice, 1, full_sub);
    std::printf("    20x20: cells=%zu\n", tiny.vertices().size() / 4);
    JAGE_CHECK(tiny.vertices().size() == 16);
    if (tiny.vertices().size() == 16) {
        for (std::size_t c = 0; c < 4; ++c) {
            const ui::Rect r = cell_rect(tiny, c);
            JAGE_CHECK(approx(r.width, 10) && approx(r.height, 10));
        }
        const ui::Rect tl = cell_rect(tiny, 0), tr = cell_rect(tiny, 1), bl = cell_rect(tiny, 2);
        JAGE_CHECK(tl.x + tl.width == tr.x && tl.y + tl.height == bl.y);
    }
    JAGE_CHECK(equal_lists(tiny, tiny_sub));

    // 4. 100 x 60: fits, all nine cells keep full insets.
    ui::DrawList fits, fits_sub;
    fits.image_sliced(ui::Rect{0, 0, 100, 60}, tex, ui::Color::rgba(1, 1, 1, 1), slice, 1);
    fits_sub.image_sliced(ui::Rect{0, 0, 100, 60}, tex, ui::Color::rgba(1, 1, 1, 1), slice, 1, full_sub);
    JAGE_CHECK(fits.vertices().size() == 36);
    if (fits.vertices().size() == 36) {
        const ui::Rect tl = cell_rect(fits, 0), mm = cell_rect(fits, 4), br = cell_rect(fits, 8);
        JAGE_CHECK(approx(tl.width, 22) && approx(tl.height, 18) && approx(mm.width, 56) && approx(mm.height, 24) && approx(br.width, 22) && approx(br.height, 18));
    }
    JAGE_CHECK(equal_lists(fits, fits_sub));
}

// Vector paths join the running batch of untextured quads, clip to a rect without a scissor, count paths and vertices, and take a
// fringe of one target pixel at the pixel grid and the transform's scale.
JAGE_TEST(canvas, vector_paths_batch_clip_without_a_scissor_count_and_scale_their_fringe) {
    namespace va = jage::assets;
    ui::DrawList list;
    va::VecPathBuilder b;
    b.move_to(10, 10); b.line_to(30, 10); b.line_to(30, 30); b.line_to(10, 30); b.close();
    list.rect(ui::Rect{0, 0, 5, 5}, ui::Color::rgba(1, 0, 0, 1));
    JAGE_CHECK(list.fill_path(b.contours(), va::VecFillRule::NonZero, ui::Color::rgba(0, 0, 1, 1)));
    const ui::Rect clip{0, 0, 20, 40};
    va::VecStrokeStyle s;
    s.width = 4;
    JAGE_CHECK(list.stroke_path(b.contours(), s, ui::Color::rgba(0, 1, 0, 1), &clip));
    JAGE_CHECK(list.batches().size() == 1 && list.batches()[0].texture == 0 && list.batches()[0].scissor == ui::Scissor{});
    JAGE_CHECK(list.vector_stats().paths == 2 && list.vector_stats().vertices + 4 == list.vertices().size());
    float right = 0;
    bool faded = false;
    for (std::size_t i = 4; i < list.vertices().size(); ++i) {
        const ui::CanvasVertex& v = list.vertices()[i];
        right = std::max(right, v.x);
        faded = faded || (v.color >> 24) == 0;  // alpha in the high byte: the fringe's outer edge
    }
    std::printf("    rightmost vertex %.3f\n", static_cast<double>(right));
    JAGE_CHECK(right <= 30.5f + 1e-4f && faded);  // the fill's fringe reaches half a pixel out; the stroke stops at the clip's 20
    // the fringe: half a unit out at 1 pixel a unit, a quarter at 2, an eighth at 2 under a transform of scale 2
    const float scales[3][2] = {{1, 1}, {2, 1}, {2, 2}};
    const float reach[3] = {0.5f, 0.25f, 0.125f};
    for (int k = 0; k < 3; ++k) {
        ui::DrawList d;
        d.set_pixels_per_unit(scales[k][0]);
        if (scales[k][1] != 1) d.push_transform(0, scales[k][1], scales[k][1], 0, 0);
        JAGE_CHECK(d.fill_path(b.contours(), va::VecFillRule::NonZero, ui::Color::rgba(0, 0, 1, 1)));
        float xmax = 0;
        for (const ui::CanvasVertex& v : d.vertices()) xmax = std::max(xmax, v.x);
        const float expect = (30 + reach[k]) * scales[k][1];
        std::printf("    scale %g x %g: right edge %.4f, expected %.4f\n", static_cast<double>(scales[k][0]), static_cast<double>(scales[k][1]), static_cast<double>(xmax), static_cast<double>(expect));
        JAGE_CHECK(std::fabs(xmax - expect) < 1e-3f);
    }
    list.clear();
    JAGE_CHECK(list.vector_stats().paths == 0);
}

// Under a squashing transform the fringe stays within a pixel along both axes: a flip-card animation never smears a path.
JAGE_TEST(canvas, a_squashed_path_keeps_its_fringe_within_a_pixel) {
    namespace va = jage::assets;
    va::VecPathBuilder b;
    b.move_to(10, 10); b.line_to(30, 10); b.line_to(30, 30); b.line_to(10, 30); b.close();
    for (const bool wide : {true, false}) {
        ui::DrawList d;
        d.set_pixels_per_unit(1);
        d.push_transform(0, wide ? 1.0f : 0.05f, wide ? 0.05f : 1.0f, 0, 0);
        JAGE_CHECK(d.fill_path(b.contours(), va::VecFillRule::NonZero, ui::Color::rgba(0, 0, 1, 1)));
        float xmax = 0, ymax = 0;
        for (const ui::CanvasVertex& v : d.vertices()) { xmax = std::max(xmax, v.x); ymax = std::max(ymax, v.y); }
        const float ex = wide ? 30.5f : 30.5f * 0.05f, ey = wide ? 30.5f * 0.05f : 30.5f;
        std::printf("    scale %s: right edge %.4f (at most %.4f), bottom edge %.4f (at most %.4f)\n", wide ? "1 x 0.05" : "0.05 x 1", static_cast<double>(xmax), static_cast<double>(ex), static_cast<double>(ymax), static_cast<double>(ey));
        JAGE_CHECK(xmax <= ex + 1e-3f && ymax <= ey + 1e-3f);
    }
}

// The counters sum every paint of the profiler's frame: two documents painted in one frame report both, the next frame starts anew.
JAGE_TEST(canvas, vector_counters_sum_the_paints_of_a_frame) {
    namespace va = jage::assets;
    jage::core::ProfilerConsumer consumer;
    ui::Painter painter(load_fonts());
    ui::Document doc;
    JAGE_CHECK(doc.load_markup(R"(<UI><VisualElement name="box" style="width: 40px; height: 40px"/></UI>)"));
    doc.set_measure(painter.measure());
    doc.set_size(64, 64);
    doc.update();
    ui::Element* box = doc.find("box");
    JAGE_CHECK(box != nullptr);
    if (box == nullptr) return;
    box->on_paint = [](ui::Element&, ui::DrawList& dl, const ui::Rect& r) {
        va::VecPathBuilder b;
        b.set_tolerance(dl.vector_tolerance());
        b.set_offset(r.x, r.y);
        b.move_to(4, 4); b.line_to(30, 4); b.line_to(30, 30); b.close();
        JAGE_CHECK(dl.fill_path(b.contours(), va::VecFillRule::NonZero, ui::Color::rgba(1, 0, 0, 1)));
        va::VecStrokeStyle s;
        s.width = 3;
        JAGE_CHECK(dl.stroke_path(b.contours(), s, ui::Color::rgba(0, 0, 1, 1)));
    };
    jage::core::mark_frame();
    ui::DrawList one, two;
    painter.paint(doc, one);
    const std::int64_t paths_one = jage::core::latest_value("ui.vector_paths", true), vertices_one = jage::core::latest_value("ui.vector_vertices", true);
    painter.paint(doc, two);
    const std::int64_t paths_two = jage::core::latest_value("ui.vector_paths", true), vertices_two = jage::core::latest_value("ui.vector_vertices", true);
    jage::core::mark_frame();
    ui::DrawList three;
    painter.paint(doc, three);
    const std::int64_t paths_next = jage::core::latest_value("ui.vector_paths", true);
    std::printf("    one paint %lld paths %lld vertices, two paints %lld paths %lld vertices, next frame %lld paths\n", static_cast<long long>(paths_one), static_cast<long long>(vertices_one), static_cast<long long>(paths_two), static_cast<long long>(vertices_two), static_cast<long long>(paths_next));
    JAGE_CHECK(paths_one == 2 && vertices_one == static_cast<std::int64_t>(one.vector_stats().vertices) && vertices_one > 0);
    JAGE_CHECK(paths_two == 4 && vertices_two == 2 * vertices_one && paths_next == 2);
}

// A tracing guide's frame (Malen & Schreiben): 720 capsules 24 units wide, 300 dots and one translucent polyline of 240 points; the
// counts are pinned, the time is printed for manual 13 and never checked.
JAGE_TEST(canvas, a_tracing_guide_frame_of_vector_paths) {
    namespace va = jage::assets;
    ui::DrawList list;
    list.set_pixels_per_unit(2);
    va::VecPathBuilder b;
    va::VecStrokeStyle s;
    s.width = 24;
    s.cap = va::VecCap::Round;
    s.join = va::VecJoin::Round;
    const auto curve = [](int i, float& x, float& y) { const float t = static_cast<float>(i) * 0.05f; x = 40 + 300 * t / 12 + 30 * std::cos(t); y = 200 + 120 * std::sin(t * 0.7f); };
    double phase[3] = {0, 0, 0};
    const auto frame = [&] {
        list.clear();
        list.set_pixels_per_unit(2);
        auto t = std::chrono::steady_clock::now();
        const auto lap = [&](int k) { const auto n = std::chrono::steady_clock::now(); phase[k] += std::chrono::duration<double, std::milli>(n - t).count(); t = n; };
        for (int i = 0; i < 720; ++i) {
            float x0 = 0, y0 = 0, x1 = 0, y1 = 0;
            curve(i, x0, y0);
            curve(i + 1, x1, y1);
            b.clear(); b.set_tolerance(list.vector_tolerance()); b.move_to(x0, y0); b.line_to(x1, y1);
            list.stroke_path(b.contours(), s, ui::Color::rgba(0.9f, 0.9f, 0.85f, 1));
        }
        lap(0);
        for (int i = 0; i < 300; ++i) {
            float x = 0, y = 0;
            curve(i * 2, x, y);
            b.clear(); b.arc(x, y, 2.5f, 0, 6.2831855f, false);
            list.fill_path(b.contours(), va::VecFillRule::NonZero, ui::Color::rgba(0.3f, 0.3f, 0.3f, 1));
        }
        lap(1);
        b.clear();
        for (int i = 0; i < 240; ++i) { float x = 0, y = 0; curve(i * 3, x, y); if (i == 0) b.move_to(x, y); else b.line_to(x, y); }
        list.stroke_path(b.contours(), s, ui::Color::rgba(0.2f, 0.5f, 0.9f, 0.5f));
        lap(2);
    };
    frame();
    phase[0] = phase[1] = phase[2] = 0;
    const ui::VectorStats first = list.vector_stats();
    const auto start = std::chrono::steady_clock::now();
    for (int k = 0; k < 10; ++k) frame();
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count() / 10;
    std::printf("    %llu paths, %llu vertices, %.2f ms a frame: capsules %.2f, dots %.2f, polyline %.2f\n", static_cast<unsigned long long>(list.vector_stats().paths), static_cast<unsigned long long>(list.vector_stats().vertices), ms, phase[0] / 10, phase[1] / 10, phase[2] / 10);
    JAGE_CHECK(first.paths == 1021 && list.vector_stats().paths == 1021 && list.vector_stats().vertices == first.vertices && first.vertices > 0);
}

// A paint handler's mesh: its triangles with its texture, placed by the element's scale about its centre, clipped to the scaled
// box; an index past its vertices draws nothing.
JAGE_TEST(canvas, a_mesh_draws_its_triangles_through_the_elements_transform) {
    ui::DrawList list;
    const ui::MeshVertex quad[4] = {{0, 0, 0, 0}, {10, 0, 1, 0}, {10, 10, 1, 1}, {0, 10, 0, 1}};
    const std::uint32_t idx[6] = {0, 1, 2, 0, 2, 3};
    list.push_transform(0, 2, 2, 5, 5);
    list.push_clip(ui::Rect{0, 0, 10, 10});
    list.mesh(quad, idx, 7);
    JAGE_CHECK(list.batches().size() == 1 && list.batches()[0].texture == 7 && list.triangle_count() == 2);
    JAGE_CHECK(list.vertices()[0].x == -5 && list.vertices()[2].x == 15 && list.vertices()[2].u == 1 && list.vertices()[0].mode == static_cast<std::uint32_t>(ui::DrawMode::Image));
    JAGE_CHECK(list.batches()[0].scissor.x == -5 && list.batches()[0].scissor.width == 20);
    const std::uint32_t bad[3] = {0, 1, 9};
    list.mesh(quad, bad, 7);
    JAGE_CHECK(list.triangle_count() == 2);
}

namespace {
struct RefDoc { const char* name; std::uint32_t width, height; const char* focus = nullptr; bool own = false; void (*setup)(ui::Document&) = nullptr; };  // own: every backend keeps its file

// The reference of a backend: its own (name.d3d12.rgba, name.vulkan.rgba) when it has one, else the shared name.rgba.
std::string reference_file(const char* name, jage::rhi::Backend backend, bool own) {
    const std::string shared = std::string(JAGE_UI_REFS) + "/" + name + ".rgba";
    const std::string_view suffix = jage::rhi::reference_suffix(backend);
    if (suffix.empty()) return shared;
    const std::string own_file = std::string(JAGE_UI_REFS) + "/" + name + std::string(suffix) + ".rgba";
    return own || p::exists(own_file) ? own_file : shared;
}

// Renders the documents on the native backend and counts those that differ from their reference; none without a backend.
// `validation`: under the platform layer (D3D12's debug layer, Vulkan's validation), whose messages count as failures too.
std::size_t compare_references(std::span<const RefDoc> docs, const std::shared_ptr<ui::FontSet>& fonts, bool validation = false) {
    if (!jage::test::require_native_backend("UI reference image comparison")) return 0;
    jage::rhi::DeviceDesc dd;
    dd.name = "ui-tests";
    dd.validation = validation;
    std::unique_ptr<jage::rhi::Device> dev = jage::rhi::create_device(dd);
    if (dev == nullptr) return docs.size();
    const std::uint64_t messages = jage::rhi::validation_count_in_process().messages;
    ui::Painter painter(fonts);
    std::size_t failures = 0;
    for (const RefDoc& d : docs) {
        ui::Document doc;
        std::string markup;
        if (!p::read_text(fixture((std::string(d.name) + ".uxml").c_str()), markup)) { ++failures; continue; }
        const std::string dir = fixture("");
        if (!doc.load_markup(markup, d.name, [&](std::string_view path, std::string& out) { return p::read_text(p::join(dir, std::string(path)), out); })) { ++failures; continue; }
        if (d.focus != nullptr) { doc.set_size(static_cast<float>(d.width), static_cast<float>(d.height)); doc.set_measure(painter.measure()); doc.update(); doc.focus(doc.find(d.focus)); doc.update(); }
        if (d.setup != nullptr) d.setup(doc);
        std::vector<std::uint8_t> pixels;
        std::string error;
        if (!ui::render_document_to_image(*dev, doc, painter, d.width, d.height, pixels, error)) { std::printf("    %s: %s\n", d.name, error.c_str()); ++failures; continue; }
        const jage::rhi::Backend backend = dev->capabilities().backend;
        const std::string ref_file = reference_file(d.name, backend, d.own);
        // D3D12 and Vulkan read the file Metal made unless they have their own: the switch leaves it, `jage ui reference --write` makes theirs
        const std::string_view suffix = jage::rhi::reference_suffix(backend);
        const bool shared = !suffix.empty() && !ref_file.ends_with(std::string(suffix) + ".rgba");
        std::vector<std::uint8_t> ref;
        const jage::test::ReferenceLoad loaded = jage::test::load_reference(ref_file, pixels, ref, !shared && (backend == jage::rhi::Backend::Metal || !suffix.empty()));
        if (!loaded) { if (loaded.outcome == jage::test::ReferenceOutcome::Missing) ++failures; continue; }
        const std::size_t diff = jage::rhi::compare_reference(pixels, ref, 2);
        if (diff != 0) { std::printf("    %s: %zu bytes differ\n", d.name, diff); jage::test::keep_actual(ref_file, pixels); ++failures; }
    }
    dev->wait_idle();
    if (const std::uint64_t layer = jage::rhi::validation_count_in_process().messages - messages; validation && layer != 0) {
        std::printf("    %llu validation messages\n", static_cast<unsigned long long>(layer));
        ++failures;
    }
    return failures;
}
}  // namespace

JAGE_TEST(render, default_fonts_put_ink_in_every_nonspace_cell_of_a_mixed_label) {
    if (!jage::test::require_native_backend("UI default fonts in a CLI picture")) return;
    const jage::test::TempDir tmp("ui-latin");
    const std::string source = tmp.child("speed.uxml"), png = tmp.child("speed.png");
    constexpr std::string_view prefix = "ENTERING 5.4 kn 271 ";
    constexpr std::size_t units = prefix.size() + 7;
    const std::string text = std::string(prefix) + "‘’“”…·×";
    JAGE_CHECK(p::write_text(source, "<UI><Label text=\"" + text +
        "\" style=\"font-size: 40px; letter-spacing: 6px; white-space: nowrap; color: #ffffff; padding: 0; margin: 0\"/></UI>"));
    const std::string_view args[] = {"ui", "render", source, "--default-fonts", "--out", png, "--size", "960x96"};
    p::ProcessResult run;
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, JAGE_CLI_BINARY, args, run) && run.exit_code == 0);
    jage::assets::Image image;
    JAGE_CHECK(jage::assets::load_image_rgba8(png, image, "ui"));
    if (image.width != 960 || image.height != 96) { JAGE_CHECK(false); return; }

    const ui::PictureScope picture;
    ui::FontSet fonts;
    std::string error;
    JAGE_CHECK(ui::load_default_fonts(fonts, error));
    (void)ui::add_system_font(fonts);
    ui::TextStyle style;
    style.font_size = 40;
    style.letter_spacing = 6;
    const ui::TextBlock block = settled_layout(text, style, fonts);
    JAGE_CHECK(block.pens.size() >= units);
    if (block.pens.size() < units) return;
    for (std::size_t i = 0; i < units; ++i) {
        if (i < prefix.size() && prefix[i] == ' ') continue;
        JAGE_CHECK(std::any_of(block.glyphs.begin(), block.glyphs.end(), [i](const ui::GlyphQuad& q) {
            return q.unit == static_cast<int>(i) && q.glyph != 0 && !q.pending;
        }));
        const auto& pen = block.pens[i];
        if (i >= prefix.size()) JAGE_CHECK(pen.right - pen.left < style.font_size + style.letter_spacing);
        bool ink = false;
        for (std::uint32_t x = 0; x < image.width; ++x) {
            if (static_cast<float>(x) < pen.left || static_cast<float>(x) >= pen.right) continue;
            for (std::uint32_t y = 0; y < image.height; ++y)
                if (image.pixels[(y * image.width + x) * 4] > 180) ink = true;
        }
        JAGE_CHECK(ink);
    }
}

JAGE_TEST(render, test_documents_match_the_reference_images) {
    const RefDoc docs[] = {{"controls", 320, 270, "t-focus"}, {"layout", 320, 240}, {"text", 320, 240}};
    JAGE_CHECK(compare_references(docs, load_fonts()) == 0);
}

// A check box says its state by a shape in its mark's colour: a tick, a dash where it is mixed, nothing where it is empty; a press
// or a key on a mixed one gives a plain state, and a background image of the game's own takes the shape's place.
JAGE_TEST(render, a_check_box_shows_a_tick_a_dash_or_an_empty_frame) {
    ui::Document doc;
    JAGE_CHECK(doc.load_markup(R"(<UI><Toggle name="t"/></UI>)"));
    JAGE_CHECK(doc.add_stylesheet(R"(.own > .jage-toggle__checkmark { background-image: url("own.png"); } .jage-toggle__checkmark { color: #12e45f; })"));
    doc.set_size(200, 60);
    ui::Painter painter(load_fonts());
    doc.set_measure(painter.measure());
    ui::Element& t = *doc.find("t");
    const ui::Element& mark = *t.child(0);
    struct Shape { std::size_t points = 0; float top = 1e9f, bottom = -1e9f; };
    const auto shape = [&] {
        (void)doc.update();
        ui::DrawList list;
        painter.paint(doc, list);
        Shape out;
        for (const ui::CanvasVertex& v : list.vertices()) {
            if (v.color != mark.style().color.packed()) continue;
            ++out.points;
            out.top = std::min(out.top, v.y);
            out.bottom = std::max(out.bottom, v.y);
        }
        return out;
    };
    JAGE_CHECK(shape().points == 0);
    t.set_checked(true);
    const Shape tick = shape();
    JAGE_CHECK(tick.points > 0 && tick.bottom - tick.top > mark.box().world.height * 0.4f);
    t.add_class("jage-toggle--mixed");
    const Shape dash = shape();
    JAGE_CHECK(dash.points > 0 && dash.bottom - dash.top < mark.box().world.height * 0.4f);
    // mixed over an empty one: a press sets it on
    t.set_checked(false);
    JAGE_CHECK(shape().points == dash.points);
    ui::PointerEvent p{};
    p.x = mark.box().world.x + 4;
    p.y = mark.box().world.y + 4;
    doc.pointer_down(p);
    doc.pointer_up(p);
    JAGE_CHECK(t.checked() && !t.has_class("jage-toggle--mixed") && shape().points == tick.points);
    t.add_class("jage-toggle--mixed");
    doc.focus(&t);
    doc.key_down(ui::KeyEvent{ui::Key::Right});
    JAGE_CHECK(t.checked() && !t.has_class("jage-toggle--mixed"));
    t.add_class("own");
    JAGE_CHECK(shape().points == 0);
}

// Repeats of a picture whose order on the GPU is a race where it is wrong: a single run passes such a race (manual 08, "Creates with data").
constexpr std::size_t kOrderRepeats = 60;

// The text document's glyph pages are created with data and sampled by the next submit: every repeat equals the reference.
JAGE_TEST(render, the_text_document_matches_its_reference_on_every_repeat) {
    const std::vector<RefDoc> docs(kOrderRepeats, RefDoc{"text", 320, 240});
    JAGE_CHECK(compare_references(docs, load_fonts(), true) == 0);
}

JAGE_TEST(render, an_open_number_pad_matches_the_reference_image) {
    const RefDoc docs[] = {{"number-pad", 320, 480, "marker-width", true}};
    JAGE_CHECK(compare_references(docs, load_fonts()) == 0);
}

namespace {
namespace va = jage::assets;
// Paths in the element's content coordinates: strokes with each join and cap, arcs, arc_to, curves, both fill rules, a translucent
// stroke that crosses itself, and in the small element a circle that its box clips.
void vector_paths(ui::Document& doc) {
    doc.find("paper")->on_paint = [](ui::Element&, ui::DrawList& dl, const ui::Rect& r) {
        va::VecPathBuilder b;
        b.set_tolerance(dl.vector_tolerance());
        b.set_offset(r.x, r.y);
        const ui::Rect clip = r;
        va::VecStrokeStyle s;
        s.width = 10;
        const va::VecJoin joins[3] = {va::VecJoin::Miter, va::VecJoin::Round, va::VecJoin::Bevel};
        for (int i = 0; i < 3; ++i) {
            const float x = 12.0f + static_cast<float>(i) * 104.0f;
            b.clear();
            b.move_to(x, 60); b.line_to(x + 28, 14); b.line_to(x + 56, 60); b.line_to(x + 84, 14);
            s.join = joins[i];
            dl.stroke_path(b.contours(), s, ui::Color::rgba(0.15f, 0.25f, 0.55f, 1), &clip);
        }
        const va::VecCap caps[3] = {va::VecCap::Butt, va::VecCap::Round, va::VecCap::Square};
        s.width = 12;
        s.join = va::VecJoin::Miter;
        for (int i = 0; i < 3; ++i) {
            const float x = 24.0f + static_cast<float>(i) * 104.0f;
            b.clear();
            b.move_to(x, 92); b.line_to(x + 56, 92);
            s.cap = caps[i];
            dl.stroke_path(b.contours(), s, ui::Color::rgba(0.7f, 0.25f, 0.2f, 1), &clip);
        }
        s.cap = va::VecCap::Butt;
        // a pie filled, its arc stroked counter-clockwise
        b.clear();
        b.move_to(40, 150); b.arc(40, 150, 28, 0, 4.5f, false); b.close();
        dl.fill_path(b.contours(), va::VecFillRule::NonZero, ui::Color::rgba(0.9f, 0.7f, 0.2f, 1), &clip);
        b.clear();
        b.arc(40, 150, 32, 0, 4.5f, true);
        s.width = 3;
        dl.stroke_path(b.contours(), s, ui::Color::rgba(0.2f, 0.2f, 0.2f, 1), &clip);
        // arc_to: a rounded rectangle
        b.clear();
        b.move_to(100, 122); b.arc_to(150, 122, 150, 178, 14); b.arc_to(150, 178, 86, 178, 14); b.arc_to(86, 178, 86, 122, 14); b.arc_to(86, 122, 150, 122, 14); b.close();
        dl.fill_path(b.contours(), va::VecFillRule::NonZero, ui::Color::rgba(0.3f, 0.6f, 0.4f, 1), &clip);
        dl.stroke_path(b.contours(), s, ui::Color::rgba(0.1f, 0.3f, 0.2f, 1), &clip);
        // a quadratic and a cubic
        b.clear();
        b.move_to(166, 178); b.quad_to(186, 112, 206, 178);
        b.move_to(212, 178); b.cubic_to(212, 118, 252, 178, 252, 122);
        s.width = 4;
        s.cap = va::VecCap::Round;
        dl.stroke_path(b.contours(), s, ui::Color::rgba(0.5f, 0.2f, 0.6f, 1), &clip);
        // a star by both rules
        for (int k = 0; k < 2; ++k) {
            b.clear();
            const float cx = 40.0f + static_cast<float>(k) * 70.0f, cy = 212;
            for (int i = 0; i < 5; ++i) {
                const float ang = -1.5707964f + static_cast<float>(i) * 2.5132742f;
                const float x = cx + 24 * std::cos(ang), y = cy + 24 * std::sin(ang);
                if (i == 0) b.move_to(x, y); else b.line_to(x, y);
            }
            b.close();
            dl.fill_path(b.contours(), k == 0 ? va::VecFillRule::NonZero : va::VecFillRule::EvenOdd, ui::Color::rgba(0.2f, 0.4f, 0.8f, 1), &clip);
        }
        // a translucent stroke crossing itself: each pixel covered once
        b.clear();
        b.move_to(170, 196); b.line_to(240, 232); b.line_to(240, 196); b.line_to(170, 232);
        s.width = 8;
        s.cap = va::VecCap::Butt;
        s.join = va::VecJoin::Round;
        dl.stroke_path(b.contours(), s, ui::Color::rgba(0.1f, 0.1f, 0.1f, 0.5f), &clip);
    };
    doc.find("small")->on_paint = [](ui::Element& e, ui::DrawList& dl, const ui::Rect& r) {
        va::VecPathBuilder b;
        b.set_tolerance(dl.vector_tolerance());
        b.arc(r.x + 40, r.y + 40, 30, 0, 6.2831855f, false);
        const ui::Rect box = e.box().world;
        dl.fill_path(b.contours(), va::VecFillRule::NonZero, ui::Color::rgba(0.8f, 0.2f, 0.3f, 1), &box);
    };
}
}  // namespace

// Strokes, joins, caps, arcs, arc_to, curves and both fill rules, antialiased and clipped to the element, against each backend's image.
JAGE_TEST(render, vector_paths_match_the_reference_image) {
    const RefDoc docs[] = {{"vector", 320, 240, nullptr, true, &vector_paths}};
    JAGE_CHECK(compare_references(docs, load_fonts()) == 0);
}

// A canvas starts with small streams: a screen of ten quads holds under 256 KiB, not 12 MiB.
JAGE_TEST(render, a_canvas_of_ten_quads_holds_under_256_kib_of_stream) {
    jage::rhi::DeviceDesc dd;
    dd.name = "ui-tests";
    std::unique_ptr<jage::rhi::Device> dev = jage::rhi::create_device(dd);
    if (!jage::test::require_graphics_device(dev != nullptr && dev->capabilities().backend != jage::rhi::Backend::Null, "UI rendering")) return;
    ui::Painter painter(load_fonts());
    std::string boxes = "<UI>";
    for (int i = 0; i < 10; ++i) boxes += "<VisualElement style=\"position: absolute; left: 0; top: 0; width: 16px; height: 16px; background-color: #ff0000\"/>";
    boxes += "</UI>";
    ui::Document doc;
    JAGE_CHECK(doc.load_markup(boxes));
    std::vector<std::uint8_t> pixels;
    std::string error;
    std::uint64_t at_draw = 0;
    const ui::UploadHook hook = [&](ui::CanvasRenderer& r) { at_draw = r.stream_bytes(); };
    JAGE_CHECK(ui::render_document_to_image(*dev, doc, painter, 32, 32, pixels, error, ui::Color::rgba(0, 0, 0, 1), hook) && pixels.size() == 32u * 32u * 4u);
    JAGE_CHECK(pixels[0] > 200 && pixels[1] < 40);  // the boxes drew
    std::printf("    streams of a canvas: %llu bytes\n", static_cast<unsigned long long>(at_draw));
    JAGE_CHECK(at_draw > 0 && at_draw < 256u * 1024u);
}

// Global pass enumerator: UI canvas census lists ui-canvas and ui-canvas-resolve for screen and linear formats.
JAGE_TEST(render, the_census_lists_ui_canvas_and_linear_resolve_pipelines) {
    namespace r = jage::rhi;
    std::vector<std::uint8_t> list;
    {
        std::unique_ptr<r::Device> dev = jage::test::create_native_device("ui-census-rec", true, "UI census");
        if (!dev) return;
        r::record_pipelines(true);
        ui::CanvasRenderer::census_pipelines(*dev);
        list = r::recorded_pipelines();
        r::record_pipelines(false);
    }
    {
        std::unique_ptr<r::Device> dev = jage::test::create_native_device("ui-census-play", true, "UI census");
        if (!dev) return;
        const std::size_t replayed = r::replay_pipelines(*dev, list);
        r::note_objects(true);
        (void)r::take_noted_objects();
        ui::CanvasRenderer sdr(*dev, r::Format::BGRA8Unorm);
        ui::CanvasRenderer hdr(*dev, r::Format::RGBA16Float);
        JAGE_CHECK(sdr.valid() && hdr.valid());
        const std::vector<r::NotedObject> noted = r::take_noted_objects();
        r::note_objects(false);
        std::size_t ui_made = 0;
        for (const r::NotedObject& o : noted) {
            if (o.kind == "pipeline" && (o.name == "ui-canvas" || o.name == "ui-canvas-resolve")) {
                ++ui_made;
                std::printf("    ui pipeline built in play: %s\n", o.name.c_str());
            }
        }
        std::printf("    [ui] replayed %zu, ui built in play: %zu\n", replayed, ui_made);
        JAGE_CHECK(replayed > 0 && ui_made == 0);
    }
}

// A canvas over a target of no size yet records no draw and no viewport of zero width or height.
JAGE_TEST(render, a_canvas_over_a_target_without_a_size_draws_nothing) {
    jage::rhi::DeviceDesc dd;
    dd.name = "ui-tests";
    std::unique_ptr<jage::rhi::Device> dev = jage::rhi::create_device(dd);
    if (!jage::test::require_graphics_device(dev != nullptr && dev->capabilities().backend != jage::rhi::Backend::Null, "UI rendering")) return;
    {
        ui::CanvasRenderer canvas(*dev);
        JAGE_CHECK(canvas.valid());
        ui::DrawList list;
        list.rect(ui::Rect{0, 0, 8, 8}, ui::Color::rgba(1, 0, 0, 1));
        jage::rhi::TextureDesc td;
        td.width = td.height = 8;
        td.format = jage::rhi::Format::RGBA8Unorm;
        td.usage = jage::rhi::TextureUsage::RenderTarget;
        const jage::rhi::TextureHandle target = dev->create_texture(td);
        jage::rhi::CommandList* cl = dev->create_command_list(jage::rhi::QueueType::Graphics, "ui-unsized");
        cl->begin();
        const jage::rhi::TextureBarrier to_rt[] = {{target, jage::rhi::ResourceState::Common, jage::rhi::ResourceState::RenderTarget}};
        cl->barrier(to_rt, {});
        jage::rhi::RenderPassDesc rp;
        rp.name = "ui-unsized";
        rp.color_count = 1;
        rp.colors[0].texture = target;
        rp.colors[0].load = jage::rhi::LoadOp::Clear;
        cl->begin_render_pass(rp);
        std::size_t unsized[3] = {};
        const std::uint32_t sizes[3][2] = {{0, 0}, {8, 0}, {0, 8}};
        for (int i = 0; i < 3; ++i) {
            canvas.render(list, *cl, 8, 8, sizes[i][0], sizes[i][1]);
            unsized[i] = canvas.draws();
        }
        canvas.render(list, *cl, 8, 8, 8, 8);
        const std::size_t sized = canvas.draws();
        cl->end_render_pass();
        cl->end();
        jage::rhi::CommandList* lists[] = {cl};
        dev->wait(jage::rhi::QueueType::Graphics, dev->submit(jage::rhi::QueueType::Graphics, lists));
        dev->destroy_command_list(cl);
        dev->destroy(target);
        JAGE_CHECK(unsized[0] == 0 && unsized[1] == 0 && unsized[2] == 0 && sized == 1);
    }
    dev->wait_idle();
}

// Vertices that fit the first buffer and indices that do not: the growth used to free the vertices' buffer and nothing drew.
JAGE_TEST(render, a_list_whose_indices_outgrow_the_stream_buffer_still_draws) {
    jage::rhi::DeviceDesc dd;
    dd.name = "ui-tests";
    std::unique_ptr<jage::rhi::Device> dev = jage::rhi::create_device(dd);
    if (!jage::test::require_graphics_device(dev != nullptr && dev->capabilities().backend != jage::rhi::Backend::Null, "UI rendering")) return;
    ui::Painter painter(load_fonts());
    for (const int quads : {350, 700}) {
        std::string boxes = "<UI>";
        for (int i = 0; i < quads; ++i) boxes += "<VisualElement style=\"position: absolute; left: 0; top: 0; width: 16px; height: 16px; background-color: #ff0000\"/>";
        boxes += "</UI>";
        ui::Document doc;
        JAGE_CHECK(doc.load_markup(boxes));
        std::vector<std::uint8_t> pixels;
        std::string error;
        JAGE_CHECK(ui::render_document_to_image(*dev, doc, painter, 32, 32, pixels, error) && pixels.size() == 32u * 32u * 4u);
        JAGE_CHECK(pixels[0] > 200 && pixels[1] < 40);
    }
}

// A frame's lists larger than the first stream buffer (64 KiB, about 330 quads) still draw: the buffer grows (the city
// hall of the coast game drew nothing at all before, when the first buffer was 4 MiB).
JAGE_TEST(render, a_list_larger_than_the_stream_buffer_still_draws) {
    jage::rhi::DeviceDesc dd;
    dd.name = "ui-tests";
    std::unique_ptr<jage::rhi::Device> dev = jage::rhi::create_device(dd);
    if (!jage::test::require_graphics_device(dev != nullptr && dev->capabilities().backend != jage::rhi::Backend::Null, "UI rendering")) return;
    ui::Painter painter(load_fonts());
    std::string boxes = "<UI>";
    for (int i = 0; i < 26000; ++i) boxes += "<VisualElement style=\"position: absolute; left: 0; top: 0; width: 16px; height: 16px; background-color: #ff0000\"/>";
    boxes += "</UI>";
    ui::Document doc;
    JAGE_CHECK(doc.load_markup(boxes));
    std::vector<std::uint8_t> pixels;
    std::string error;
    JAGE_CHECK(ui::render_document_to_image(*dev, doc, painter, 32, 32, pixels, error) && pixels.size() == 32u * 32u * 4u);
    JAGE_CHECK(pixels[0] > 200 && pixels[1] < 40);  // the red boxes, not the clear colour
}

JAGE_TEST(render, cjk_thai_and_emoji_text_matches_the_reference_image) {
    // the default font set: Han, kana and Hangul by language, Thai marks placed by GPOS, colour emoji from COLR version 1
    auto fonts = load_fonts();
    std::string error;
    JAGE_CHECK(ui::load_default_fonts(*fonts, error));
    if (!error.empty()) std::printf("    %s\n", error.c_str());
    const RefDoc docs[] = {{"cjk", 400, 300}};
    JAGE_CHECK(compare_references(docs, fonts) == 0);
}

// Bold draws the family's bold face where it has one and a synthesised bold elsewhere; the platform's UI font is the family "system".
JAGE_TEST(render, bold_text_and_the_platform_font_match_the_reference) {
    auto fonts = load_fonts();
    std::string error;
    JAGE_CHECK(ui::load_default_fonts(*fonts, error));
    {
        const ui::PictureScope picture;
        const std::size_t roboto = fonts->find_family("Roboto"), noto = fonts->find_family("NotoSans");
        JAGE_CHECK(roboto != static_cast<std::size_t>(-1) && noto != static_cast<std::size_t>(-1) && fonts->bold_of(noto) != static_cast<std::size_t>(-1));
        ui::TextStyle st;
        st.font_size = 20;
        st.font_family = "Roboto";
        const ui::TextBlock regular = settled_layout("Hallo", st, *fonts);
        st.bold = true;
        const ui::TextBlock synthesised = settled_layout("Hallo", st, *fonts);
        st.font_family = "NotoSans";
        const ui::TextBlock twin = settled_layout("Hallo", st, *fonts);
        std::printf("    Roboto %.2f, synthesised bold %.2f px wide; Noto Sans bold from face %zu\n", static_cast<double>(regular.width), static_cast<double>(synthesised.width), twin.glyphs.empty() ? std::size_t{0} : std::size_t{twin.glyphs[0].face});
        JAGE_CHECK(synthesised.width > regular.width && !synthesised.glyphs.empty() && std::all_of(synthesised.glyphs.begin(), synthesised.glyphs.end(), [&](const ui::GlyphQuad& q) { return q.face == roboto && q.embolden > 0; }));
        JAGE_CHECK(!twin.glyphs.empty() && std::all_of(twin.glyphs.begin(), twin.glyphs.end(), [&](const ui::GlyphQuad& q) { return q.face == fonts->bold_of(noto) && q.embolden == 0; }));
#if defined(__APPLE__) && !TARGET_OS_IPHONE
        p::SystemFont system;
        JAGE_CHECK(p::system_ui_font(system) && p::exists(system.regular));
        std::printf("    platform font %s: %s, bold %s\n", system.family.c_str(), system.regular.c_str(), system.bold.empty() ? "same file" : system.bold.c_str());
        JAGE_CHECK(ui::add_system_font(*fonts));
        st.font_family = "system-ui";
        st.bold = false;
        const ui::TextBlock platform = settled_layout("Hallo", st, *fonts);
        const std::size_t face = fonts->find_family(ui::kSystemFamily);
        JAGE_CHECK(face != static_cast<std::size_t>(-1) && platform.glyphs.size() == 5);
        JAGE_CHECK(std::all_of(platform.glyphs.begin(), platform.glyphs.end(), [&](const ui::GlyphQuad& q) { return q.face == face && q.glyph != 0; }));
#endif
    }
#if defined(__APPLE__)
    // the bold reference is Metal's (tools/ci/check_references.py)
    const RefDoc docs[] = {{"bold", 320, 260}};
    JAGE_CHECK(compare_references(docs, fonts) == 0);
#endif
}

JAGE_TEST(text_layout, default_punctuation_follows_the_language_even_inside_mixed_text) {
    const ui::PictureScope picture;
    ui::FontSet fonts;
    std::string error;
    JAGE_CHECK(ui::load_default_fonts(fonts, error));
    ui::TextStyle st;
    st.font_size = 100;
    for (const char* mark : {"‘", "’", "“", "”", "…", "·", "×"}) {
        st.language = "en";
        const auto latin = settled_layout(mark, st, fonts);
        if (latin.glyphs.size() != 1) { JAGE_CHECK(false); return; }
        JAGE_CHECK(fonts.face(latin.glyphs.front().face).family == "NotoSans");
        float width = 0, height = 0, baseline = 0;
        ui::measure_text(mark, st, fonts, width, height, baseline);
        JAGE_CHECK(latin.width > 0 && latin.width < st.font_size && std::abs(latin.width - width) < 0.01f);
        for (const char* language : {"zh-Hans", "zh-Hant", "ja", "ko", "de", "en-GB", "ja-Latn", "zh-Latn-CN"}) {
            st.language = language;
            const auto one = settled_layout(mark, st, fonts);
            if (one.glyphs.size() != 1) { JAGE_CHECK(false); return; }
            const auto& q = one.glyphs.front();
            const bool wide = st.language == "zh-Hans" || st.language == "zh-Hant" || st.language == "ja" || st.language == "ko";
            std::printf("    %s %s %.2f px\n", mark, language, static_cast<double>(one.width));
            JAGE_CHECK(std::abs(one.width - (wide ? st.font_size : latin.width)) < 0.01f);
            const auto& first = latin.glyphs.front();
            JAGE_CHECK((q.face == first.face && q.glyph == first.glyph) != wide);
            const auto mixed = settled_layout(std::string("天") + mark + "A", st, fonts);
            JAGE_CHECK(mixed.glyphs.size() == 3 && mixed.glyphs[1].face == q.face && mixed.glyphs[1].glyph == q.glyph);
        }
    }
}

JAGE_TEST(text_layout, a_pack_without_latin_keeps_the_sc_marks) {
    const ui::PictureScope picture;
    ui::FontSet fonts;
    const auto sc = fonts.add_file("NotoSansSC", p::join(ui::engine_font_directory(), "NotoSansSC-Regular.otf"), 32);
    ui::TextStyle st;
    st.language = "en";
    const auto check = [&] {
        const auto line = settled_layout("‘’“”…·×", st, fonts);
        JAGE_CHECK(line.glyphs.size() == 7 && std::abs(line.width - 7 * st.font_size) < 0.01f);
        for (const auto& q : line.glyphs) JAGE_CHECK(q.face == sc && q.glyph != 0);
    };
    check();
    const auto latin = fonts.add_file("NotoSans", p::join(ui::engine_font_directory(), "NotoSans-Regular.ttf"), 32);
    fonts.face(latin).fallback = false;
    check();
    fonts.face(latin).scripts = {"Latn"};
    fonts.face(latin).fallback = true;
    check();
}

JAGE_TEST(text_layout, latin_marks_leave_the_sc_baseline_and_line_height_alone) {
    const ui::PictureScope picture;
    ui::FontSet fonts;
    std::string error;
    JAGE_CHECK(ui::load_default_fonts(fonts, error));
    ui::TextStyle st;
    st.font_family = "NotoSansSC";
    st.line_height = -1;
    st.language = "zh-Hans";
    const auto wide = settled_layout("“…”", st, fonts);
    st.language = "de";
    const auto narrow = settled_layout("“…”", st, fonts);
    JAGE_CHECK(narrow.width < wide.width && wide.baseline == narrow.baseline && wide.height == narrow.height);
    JAGE_CHECK(narrow.glyphs.size() == 3 && wide.glyphs.size() == 3 && narrow.glyphs.front().base_y == wide.glyphs.front().base_y);
}

// the editor's chrome and `jage ui reference` load their Latin and Arabic faces from the font library, which holds the bytes the references were drawn with
// A language's own fallback order: its faces before the set's order for its text and its regions, the style's family still first.
JAGE_TEST(text_layout, a_languages_fallback_order_comes_before_the_sets_order) {
    ui::FontSet fonts;
    std::vector<std::uint8_t> bytes;
    std::string error;
    const std::string_view latin[] = {"latin", "cyrillic"};
    JAGE_CHECK(p::read_file(std::string(JAGE_UI_FIXTURES) + "/../../../assets/tests/fixtures/font/Roboto-Regular.ttf", bytes));
    JAGE_CHECK(ui::load_font_face(fonts, "First", bytes, latin, 32, error) && ui::load_font_face(fonts, "Second", bytes, latin, 32, error));
    if (fonts.count() != 2) return;
    auto faces = [&](std::string_view language, std::string_view family = {}) {
        ui::TextStyle st;
        st.language = std::string(language);
        st.font_family = std::string(family);
        std::string out;
        for (const auto text_layout_owner = settled_layout("Привет", st, fonts); const ui::GlyphQuad& g : text_layout_owner.glyphs) out += fonts.face(g.face).family + " ";
        return out;
    };
    const std::string first = "First First First First First First ", second = "Second Second Second Second Second Second ";
    JAGE_CHECK(faces("ru") == first);
    fonts.set_language_order("ru", {1});
    JAGE_CHECK(faces("ru") == second && faces("ru-RU") == second && faces("RU") == second);
    JAGE_CHECK(faces("en") == first && faces("") == first && faces("rus") == first);
    JAGE_CHECK(faces("ru", "First") == first);  // the style's family before the language's order
    fonts.set_language_order("ru", {7, 1});
    JAGE_CHECK(fonts.language_order("ru").size() == 1 && faces("ru") == second);  // a face the set does not hold is left out
    fonts.set_language_order("ru", {});
    JAGE_CHECK(fonts.language_order("ru").empty() && faces("ru") == first);
}

// A language's own order leads the engine's Han face for its Han text, not for a language the engine gives another Han face.
JAGE_TEST(text_layout, a_languages_fallback_order_leads_the_han_language_face) {
    const ui::PictureScope picture;
    ui::FontSet fonts;
    std::string error;
    JAGE_CHECK(ui::load_default_fonts(fonts, error));
    // the project's Han face after the default faces, as Font.Load adds it: a library file under the project's family
    const std::size_t project = fonts.add_font_file("ProjectHan", p::join(ui::engine_font_directory(), "NotoSansJP-Regular.otf"), 32, error);
    const std::size_t none = ~std::size_t{0};
    JAGE_CHECK(project != none && fonts.find_family("NotoSansSC") != none && fonts.find_family("NotoSansTC") != none);
    if (project == none) return;
    auto faces = [&](std::string_view language, std::string_view family = {}) {
        ui::TextStyle st;
        st.language = std::string(language);
        st.font_family = std::string(family);
        std::string out;
        for (const auto text_layout_owner = settled_layout("天文知", st, fonts); const ui::GlyphQuad& g : text_layout_owner.glyphs) out += fonts.face(g.face).family + " ";
        return out;
    };
    const std::string sc = "NotoSansSC NotoSansSC NotoSansSC ", tc = "NotoSansTC NotoSansTC NotoSansTC ", own = "ProjectHan ProjectHan ProjectHan ";
    JAGE_CHECK(faces("zh-CN") == sc && faces("zh-Hant") == tc);
    fonts.set_language_order("zh-CN", {project});
    JAGE_CHECK(faces("zh-CN") == own && faces("zh-cn") == own);
    JAGE_CHECK(faces("zh") == sc && faces("zh-Hant") == tc);
    JAGE_CHECK(faces("zh-CN", "NotoSansSC") == sc);  // the style's family before the language's order
    fonts.set_language_order("zh-CN", {});
    fonts.set_language_order("zh", {project});
    JAGE_CHECK(faces("zh") == own && faces("zh-CN") == own && faces("zh-Hans") == own);
    JAGE_CHECK(faces("zh-Hant") == tc && faces("zh-TW") == tc);  // Traditional text keeps its face before a "zh" order
    fonts.set_language_order("zh-Hant", {project});
    JAGE_CHECK(faces("zh-Hant") == own && faces("zh-Hant-TW") == own && faces("zh-TW") == tc);
}

JAGE_TEST(text_layout, the_chrome_faces_are_files_of_the_font_library_with_the_fixtures_bytes) {
    const std::string library = ui::engine_font_directory();
    JAGE_CHECK(library.find("fixtures") == std::string::npos);
    const std::pair<std::string_view, std::string> faces[] = {{ui::kChromeLatinFont, std::string(JAGE_UI_FIXTURES) + "/../../../assets/tests/fixtures/font/Roboto-Regular.ttf"},
                                                              {ui::kChromeArabicFont, fixture("fonts/NotoNaskhArabic.ttf")}};
    for (const auto& [name, reference_file] : faces) {
        std::vector<std::uint8_t> chrome, reference;
        JAGE_CHECK(p::read_file(p::join(library, name), chrome) && p::read_file(reference_file, reference));
        JAGE_CHECK(!chrome.empty() && chrome == reference);
        ui::FontSet set;
        const std::string_view scripts[] = {"latin"};
        std::string error;
        JAGE_CHECK(ui::load_font_face(set, "Chrome", chrome, scripts, 32, error));
    }
}

// A built game ships the default faces its languages need: the loader adds the files there are, the later ones past a missing one.
JAGE_TEST(text_layout, the_default_font_loader_adds_the_faces_past_a_missing_file) {
    const jage::test::TempDir tmp("ui-default-fonts");
    for (const char* f : {"NotoSansSC-Regular.otf", "NotoSansTC-Regular.otf", "Noto-COLRv1.ttf"}) JAGE_CHECK(p::write_text(p::join(tmp.path(), f), "stand-in"));
    ui::FontSet set;
    std::string error;
    std::vector<std::string> missing;
    const bool loaded = ui::load_default_fonts(set, error, tmp.path(), &missing);
    std::string families;
    for (std::size_t i = 0; i < set.count(); ++i) families += set.face(i).family + " ";
    std::printf("    loaded %d, faces: %s%s\n", loaded ? 1 : 0, families.c_str(), error.c_str());
    JAGE_CHECK(loaded && families == "NotoSansSC NotoSansTC NotoColorEmoji ");
    JAGE_CHECK(set.count() == 3 && set.face(2).color_hint && !set.face(1).color_hint);
    // the tools that read the full library name what it lacks
    JAGE_CHECK((missing == std::vector<std::string>{"NotoSansJP-Regular.otf", "NotoSansKR-Regular.otf", "NotoSansThai-Regular.ttf", "NotoSans-Regular.ttf", "NotoSansArabic-Regular.ttf", "NotoSansHebrew-Regular.ttf"}));
    JAGE_CHECK(ui::missing_default_fonts_text(tmp.path(), missing) == "the font library " + tmp.path() + " lacks NotoSansJP-Regular.otf, NotoSansKR-Regular.otf, NotoSansThai-Regular.ttf, NotoSans-Regular.ttf, NotoSansArabic-Regular.ttf, NotoSansHebrew-Regular.ttf");
    const jage::test::TempDir empty("ui-default-fonts-none");
    ui::FontSet none;
    JAGE_CHECK(!ui::load_default_fonts(none, error, empty.path()) && none.count() == 0);
}

namespace {
// an engine without its part fonts-cjk: the library folder it lacks the faces in, and whether a fetch may bring them
std::string g_part_library;
std::atomic<bool> g_part_comes{false};
std::atomic<int> g_part_asked{0};
constexpr const char* kPartFaces[] = {"NotoSansJP-Regular.otf", "NotoSansTC-Regular.otf", "NotoSansKR-Regular.otf"};

bool lacks_cjk(std::string_view part) { return part == "fonts-cjk" && !p::exists(p::join(g_part_library, kPartFaces[0])); }
bool fetch_cjk(std::string_view part, std::string& error) {
    if (part != "fonts-cjk") return false;
    ++g_part_asked;
    if (!g_part_comes.load()) { error = "this engine lacks its part fonts-cjk"; return false; }
    bool ok = true;
    const std::string from = p::normalize(p::join(p::executable_directory(), "../../../share/jage/fonts"));
    for (const char* f : kPartFaces) ok = p::copy_file(p::join(from, f), p::join(g_part_library, f)) && ok;
    return ok;
}
}  // namespace

// The first text of a script asks for the engine part that draws it, other text never does; a part that came later is read without a restart.
JAGE_TEST(text_layout, a_face_of_a_part_the_engine_lacks_is_fetched_by_the_first_text_of_its_script) {
    const jage::test::TempDir tmp("ui-font-part");
    const std::string library = ui::engine_font_directory();
    g_part_library = tmp.path();
    for (const char* f : {"NotoSansSC-Regular.otf", "NotoSans-Regular.ttf"}) JAGE_CHECK(p::copy_file(p::join(library, f), p::join(tmp.path(), f)));
    JAGE_CHECK(p::exists(p::normalize(p::join(p::executable_directory(), "../../../share/jage/fonts/NotoSansKR-Regular.otf"))));
    std::string before;
    const bool had = p::get_env("JAGE_FONT_LIBRARY", before);
    JAGE_CHECK(p::set_env("JAGE_FONT_LIBRARY", tmp.path()));
    const auto families = [](const ui::FontSet& set) {
        std::string out;
        for (std::size_t i = 0; i < set.count(); ++i) out += set.face(i).family + " ";
        return out;
    };
    const auto face_of = [](ui::FontSet& set, std::string_view text) {
        const ui::TextBlock b = settled_layout(text, ui::TextStyle{}, set);
        return b.glyphs.empty() ? std::string("none") : set.face(b.glyphs[0].face).family;
    };
    std::string error;
    std::vector<std::string> missing;
    ui::FontSet without;
    JAGE_CHECK(ui::load_default_fonts(without, error, {}, &missing) && families(without) == "NotoSansSC NotoSans " && std::find(missing.begin(), missing.end(), "NotoSansKR-Regular.otf") != missing.end());
    jage::core::set_engine_part_provider({&lacks_cjk, &fetch_cjk});
    {
        ui::FontSet set;
        missing.clear();
        JAGE_CHECK(ui::load_default_fonts(set, error, {}, &missing) && families(set) == "NotoSansSC NotoSansJP NotoSansTC NotoSansKR NotoSans " &&
                   std::find(missing.begin(), missing.end(), "NotoSansKR-Regular.otf") == missing.end());
        // Latin, digits, punctuation and Han of no language ask for nothing
        JAGE_CHECK(face_of(set, "Trade winds, 2026: ") == "NotoSans" && face_of(set, "\xE5\xA4\xA9\xE6\x96\x87") == "NotoSansSC" && g_part_asked.load() == 0);
        // the part does not come: the text falls to the next face, and once the files are there the face is read
        JAGE_CHECK(face_of(set, "\xEB\xAC\xB4\xEC\x97\xAD") != "NotoSansKR" && g_part_asked.load() == 1 && !set.retry_unread_faces());
        g_part_comes = true;
        JAGE_CHECK(fetch_cjk("fonts-cjk", error) && set.retry_unread_faces() && face_of(set, "\xEB\xAC\xB4\xEC\x97\xAD") == "NotoSansKR");
    }
    // a command that may fetch: the first Korean text brings the part
    for (const char* f : kPartFaces) JAGE_CHECK(p::remove_file(p::join(tmp.path(), f)));
    g_part_asked = 0;
    ui::FontSet fetched;
    JAGE_CHECK(ui::load_default_fonts(fetched, error) && face_of(fetched, "\xEB\xAC\xB4\xEC\x97\xAD") == "NotoSansKR" && g_part_asked.load() == 1);
    jage::core::set_engine_part_provider({});
    if (had) (void)p::set_env("JAGE_FONT_LIBRARY", before);
    else (void)p::unset_env("JAGE_FONT_LIBRARY");
}

// Script UI's default set draws one sample of every script the tablet game's languages need: no character falls to .notdef or no face.
JAGE_TEST(text_layout, the_default_fonts_draw_a_sample_of_every_shipped_script_without_notdef) {
    const ui::PictureScope picture;
    ui::FontSet set;
    std::string error;
    JAGE_CHECK(ui::load_default_fonts(set, error));
    ui::add_noto_sc_latin_scripts(set);
    struct Sample { const char* script; const char* language; const char* text; };
    const Sample samples[] = {
        {"Latin, Romanian", "ro", "Știință și țară, ăâî"}, {"Latin, Turkish", "tr", "Işık, ğüş, İstanbul"}, {"Latin, Polish", "pl", "Zażółć gęślą jaźń"},
        {"Cyrillic, Ukrainian", "uk", "Українська: їжак, ґанок, Європа, ІЇ"}, {"Cyrillic, Russian", "ru", "Русский ёж"},
        {"Greek", "el", "Ελληνικά άέήίόύώ"}, {"Arabic", "ar", "العربية"}, {"Persian", "fa", "فارسی پچژگ"},
        {"Kurdish", "ckb", "کوردی ڕێگە ڵ ۆ"}, {"Hebrew", "he", "עברית"}, {"Chinese", "zh", "中文汉字"},
        {"Japanese", "ja", "日本語ひらがなカタカナ"}, {"Korean", "ko", "한국어"},
    };
    std::size_t missing = 0;
    for (const Sample& s : samples) {
        ui::TextStyle st;
        st.font_size = 24;
        st.language = s.language;
        const ui::TextBlock block = settled_layout(s.text, st, set);
        std::vector<char32_t> cps;
        jage::text::utf8_decode(s.text, cps);
        std::string lacks;
        for (std::size_t i = 0; i < cps.size(); ++i) {
            if (cps[i] == ' ' || cps[i] == ',' || cps[i] == ':') continue;
            const bool drawn = std::any_of(block.glyphs.begin(), block.glyphs.end(), [&](const ui::GlyphQuad& q) { return q.unit == static_cast<int>(i) && q.glyph != 0 && !q.pending; });
            char name[16];
            if (!drawn) { std::snprintf(name, sizeof name, " U+%04X", static_cast<unsigned>(cps[i])); lacks += name; }
        }
        if (!lacks.empty()) { std::printf("    %s lacks%s\n", s.script, lacks.c_str()); ++missing; }
    }
    JAGE_CHECK(missing == 0);
    // right to left, and a Kurdish letter without presentation forms joins through the font's init, medi and fina forms
    ui::TextStyle st;
    st.font_size = 24;
    st.language = "ckb";
    const ui::TextBlock rtl = settled_layout("ێێێ", st, set);
    const ui::TextBlock alone = settled_layout("ێ", st, set);
    std::array<std::vector<std::uint16_t>, 4> ids{};
    std::array<float, 3> xs{1e9f, 1e9f, 1e9f};
    for (const ui::GlyphQuad& q : rtl.glyphs) if (q.unit >= 0 && q.unit < 3) { ids[static_cast<std::size_t>(q.unit)].push_back(q.glyph); xs[static_cast<std::size_t>(q.unit)] = std::min(xs[static_cast<std::size_t>(q.unit)], q.pen_x); }
    for (const ui::GlyphQuad& q : alone.glyphs) ids[3].push_back(q.glyph);
    for (std::vector<std::uint16_t>& v : ids) std::sort(v.begin(), v.end());
    std::printf("    glyphs of the initial, medial, final and isolated form: %zu %zu %zu %zu\n", ids[0].size(), ids[1].size(), ids[2].size(), ids[3].size());
    JAGE_CHECK(rtl.right_to_left && !ids[0].empty() && !ids[3].empty());
    JAGE_CHECK(ids[0] != ids[1] && ids[1] != ids[2] && ids[0] != ids[2] && ids[0] != ids[3] && ids[2] != ids[3]);
    JAGE_CHECK(xs[0] > xs[1] && xs[1] > xs[2]);
}

// a font of the tree (engine/ui/fonts) is in the font library once a build ran, not only once a configure did: the build rule places it
JAGE_TEST(text_layout, a_chrome_font_of_the_tree_reaches_the_font_library_by_a_build) {
    const std::string library = ui::engine_font_directory();
    for (const char* name : {"Roboto-Regular.ttf", "NotoNaskhArabic-Regular.ttf", "LICENSE-Roboto.txt", "OFL-NotoNaskhArabic.txt"}) {
        std::vector<std::uint8_t> placed, tree;
        JAGE_CHECK(p::read_file(p::join(library, name), placed) && p::read_file(p::join(JAGE_UI_CHROME_FONTS, name), tree));
        JAGE_CHECK(!tree.empty() && placed == tree);
    }
}

// line-height: font-metrics advances by ascender - descender + lineGap (OpenType: hhea, or OS/2's typo metrics under USE_TYPO_METRICS), the
// default line spacing the OS/2 chapter names, and rounds the block up to a pixel so no line is cut
JAGE_TEST(text_layout, a_line_of_font_metrics_is_the_faces_spacing_rounded_up) {
    auto fonts = load_fonts();
    ui::TextStyle st;
    st.font_size = 16;
    st.font_family = "Roboto";
    st.line_height = -1;
    ui::TextBlock b = settled_layout("Hello World", st, *fonts);
    JAGE_CHECK(std::abs(ui::line_height_of(st, *fonts) - 21.1f) < 0.01f && b.lines.size() == 1 && b.height == 22);  // (2146 + 555) / 2048 * 16 = 21.1
    st.max_width = 60;
    b = settled_layout("Hello World again", st, *fonts);
    JAGE_CHECK(b.lines.size() == 3 && std::abs(b.lines[2].y - 42.2f) < 0.02f && b.height == 64);  // 3 x 21.1 = 63.3
    // at 1.5 points a pixel it rounds up in pixels: 63.3 / 1.5 = 42.2, so 43 of them, 64.5 points
    st.pixel_grid = 1 / 1.5f;
    JAGE_CHECK(settled_layout("Hello World again", st, *fonts).height == 64.5f);
}

// Text naming no face centres its face's ascender to descender box in the line, so the capitals' ink stays inside the line box:
// the default set's Noto Sans SC and Roboto's outlines with the vertical metrics of DejaVu Sans and IM FELL English.
JAGE_TEST(text_layout, text_without_a_family_keeps_its_ink_inside_the_line_box) {
    std::vector<std::uint8_t> roboto;
    JAGE_CHECK(p::read_file(std::string(JAGE_UI_FIXTURES) + "/../../../assets/tests/fixtures/font/Roboto-Regular.ttf", roboto) && roboto.size() > 12);
    auto with_metrics = [&](std::array<int, 7> m) {
        std::vector<std::uint8_t> b = roboto;
        auto put = [&](std::size_t o, int v) { b[o] = static_cast<std::uint8_t>((v >> 8) & 0xFF); b[o + 1] = static_cast<std::uint8_t>(v & 0xFF); };
        const std::size_t tables = static_cast<std::size_t>(b[4]) << 8 | b[5];
        for (std::size_t e = 12; e < 12 + tables * 16 && e + 16 <= b.size(); e += 16) {
            const std::size_t o = static_cast<std::size_t>(b[e + 8]) << 24 | static_cast<std::size_t>(b[e + 9]) << 16 | static_cast<std::size_t>(b[e + 10]) << 8 | b[e + 11];
            if (std::memcmp(b.data() + e, "hhea", 4) == 0) { put(o + 4, m[0]); put(o + 6, m[1]); put(o + 8, 0); }
            if (std::memcmp(b.data() + e, "OS/2", 4) == 0) { put(o + 62, 0x40); put(o + 68, m[2]); put(o + 70, m[3]); put(o + 72, m[4]); put(o + 74, m[5]); put(o + 76, m[6]); }
        }
        return b;
    };
    std::string error;
    const std::string_view latin[] = {"latin"};
    auto defaults = std::make_shared<ui::FontSet>(), dejavu = std::make_shared<ui::FontSet>(), fell = std::make_shared<ui::FontSet>();
    JAGE_CHECK(ui::load_default_fonts(*defaults, error));
    JAGE_CHECK(ui::load_font_face(*dejavu, "DejaVuMetrics", with_metrics({1901, -483, 1556, -492, 410, 1901, 483}), latin, 32, error));
    JAGE_CHECK(ui::load_font_face(*fell, "FellMetrics", with_metrics({1854, -744, 1519, -637, 442, 1854, 744}), latin, 32, error));
    const std::pair<const char*, ui::FontSet*> sets[] = {{"default set", defaults.get()}, {"DejaVu Sans metrics", dejavu.get()}, {"IM FELL metrics", fell.get()}};
    for (const auto& [name, set] : sets) {
        ui::TextStyle st;
        st.font_size = 20;
        const ui::TextBlock b = settled_layout("HELLO", st, *set);
        JAGE_CHECK(b.lines.size() == 1 && !b.glyphs.empty());
        if (b.lines.empty()) continue;
        const ui::TextLine& l = b.lines[0];
        std::printf("    %s: baseline %.2f px in a line %.2f to %.2f px\n", name, static_cast<double>(l.baseline), static_cast<double>(l.y), static_cast<double>(l.y + l.height));
        JAGE_CHECK(l.baseline - 0.75f * st.font_size >= l.y && l.baseline <= l.y + l.height);
    }
}

JAGE_TEST(text_layout, synthesised_bold_takes_its_stem_and_advance_from_noto_sans) {
    struct Metrics { float stem, advance; };
    const auto read = [](const char* name) -> Metrics {
        std::vector<std::uint8_t> bytes;
        std::string error;
        jage::assets::Font font;
        jage::assets::GlyphOutline outline;
        if (!p::read_file(p::join(ui::engine_font_directory(), name), bytes) || !font.load(bytes, error) || !font.units_per_em()) {
            std::printf("    %s: %s\n", name, error.c_str());
            JAGE_CHECK(false);
            return {};
        }
        const auto glyph = font.glyph_index('l');
        if (!glyph || !font.outline(glyph, outline) || outline.contours.size() != 1 || outline.contours[0].size() != 4) {
            JAGE_CHECK(false);
            return {};
        }
        const auto& points = outline.contours[0];
        const auto [left, right] = std::minmax_element(points.begin(), points.end(), [](const auto& a, const auto& b) { return a.x < b.x; });
        const float em = static_cast<float>(font.units_per_em());
        return {(right->x - left->x) / em, font.advance(glyph) / em};
    };
    const Metrics normal = read("NotoSans-Regular.ttf"), heavy = read("NotoSans-Bold.ttf");
    const float edge = (heavy.stem - normal.stem) / 2, extra = heavy.advance - normal.advance;
    auto fonts = load_fonts();
    ui::TextStyle st;
    st.font_size = 32;
    st.font_family = "Roboto";
    const ui::TextBlock regular = settled_layout("ll", st, *fonts);
    st.bold = true;
    const ui::TextBlock bold = settled_layout("ll", st, *fonts);
    JAGE_CHECK(regular.glyphs.size() == 2 && bold.glyphs.size() == 2 && regular.glyphs[0].embolden == 0);
    if (bold.glyphs.size() != 2 || regular.glyphs.size() != 2) return;
    const float stride = regular.glyphs[1].pen_x - regular.glyphs[0].pen_x, bold_stride = bold.glyphs[1].pen_x - bold.glyphs[0].pen_x;
    std::printf("    Noto Sans l: edge %.4f em, extra advance %.4f em. At 32 px got %.4f and %.4f px\n",
                static_cast<double>(edge), static_cast<double>(extra), static_cast<double>(bold.glyphs[0].embolden), static_cast<double>(bold_stride - stride));
    for (const auto& g : bold.glyphs) JAGE_CHECK(std::abs(g.embolden - st.font_size * edge) < 1e-4f);
    JAGE_CHECK(std::abs(bold_stride - stride - st.font_size * extra) < 1e-4f);

    jage::assets::FontAtlas atlas;
    atlas.pixel_size = st.font_size;
    atlas.glyphs = {{'l', 1, 0, 0, 4, 8, 0, 8, 8}, {'m', 2, 4, 0, 4, 8, 0, 8, 0}};
    ui::FontSet fixed;
    (void)fixed.add("Fixed", std::move(atlas));
    st.font_family = "Fixed";
    const ui::TextBlock marked = settled_layout("lml", st, fixed);
    JAGE_CHECK(marked.glyphs.size() == 3 && std::abs(marked.glyphs[2].pen_x - marked.glyphs[0].pen_x - 8 - st.font_size * extra) < 1e-4f);
}

JAGE_TEST(text_layout, kerning_applies_between_the_pair_so_the_second_glyph_moves) {
    auto fonts = load_fonts();
    ui::TextStyle st;
    st.font_size = 32;  // the atlas size: one layout pixel per atlas pixel
    st.font_family = "Roboto";
    const ui::TextBlock b = settled_layout("AVA", st, *fonts);
    JAGE_CHECK(b.glyphs.size() == 3);
    const ui::FontFace& f = fonts->face(0);
    auto origin = [&](const ui::GlyphQuad& q, char32_t cp) { return q.x - f.glyph_for_code_point(cp).glyph->bearing_x; };
    const float adv_a = f.glyph_for_code_point('A').glyph->advance, adv_v = f.glyph_for_code_point('V').glyph->advance;
    const float kern_av = fonts->kerning(0, 'A', 'V'), kern_va = fonts->kerning(0, 'V', 'A');
    JAGE_CHECK(kern_av < 0 && kern_va < 0);
    // V sits kern(A, V) closer to the A, and the second A is kerned against V only (the pair before it does not shift it again)
    JAGE_CHECK(std::fabs(origin(b.glyphs[1], 'V') - (origin(b.glyphs[0], 'A') + adv_a + kern_av)) < 0.001f);
    JAGE_CHECK(std::fabs(origin(b.glyphs[2], 'A') - (origin(b.glyphs[1], 'V') + adv_v + kern_va)) < 0.001f);
}

namespace {
std::size_t laid_units(const ui::TextBlock& b) { std::size_t n = 0; for (const ui::UnitPen& p : b.pens) n += p.laid ? 1u : 0u; return n; }
// The caret's rectangle a paint drew: the solid quad of the field's colour.
bool caret_quad(const ui::DrawList& list, std::uint32_t colour, ui::Rect& out) {
    float x0 = 1e9f, x1 = -1e9f, y0 = 1e9f, y1 = -1e9f;
    bool found = false;
    for (const ui::CanvasVertex& v : list.vertices())
        if (v.mode == static_cast<std::uint32_t>(ui::DrawMode::Solid) && v.color == colour) { found = true; x0 = std::min(x0, v.x); x1 = std::max(x1, v.x); y0 = std::min(y0, v.y); y1 = std::max(y1, v.y); }
    out = ui::Rect{x0, y0, x1 - x0, y1 - y0};
    return found;
}
}  // namespace

namespace {
struct FieldScene {
    ui::Painter painter{load_fonts()};
    ui::Document doc;
    ui::DrawList list;
    ui::Element& field = doc.root().add(ui::make_element("TextField"));

    explicit FieldScene(bool wrap = true) {
        field.set_attribute("multiline", "true");
        JAGE_CHECK(doc.add_stylesheet("TextField { width: 80px; height: 60px; padding: 0px 10px; margin: 0; border-width: 0; "
                                      "border-color: #ff0000; border-radius: 0; color: #00ff00; font-family: Roboto; font-size: 16px; line-height: 20px; }"));
        if (wrap) JAGE_CHECK(doc.add_stylesheet("TextField { white-space: normal; }"));
        doc.set_size(300, 160);
        doc.set_measure(painter.measure());
        doc.set_caret_locator(painter.caret_locator());
        doc.update();
        doc.focus(&field);
        doc.update();
    }
    void paint() {
        doc.update();
        painter.fonts().settle();
        painter.paint(doc, list);
    }
    ui::Rect caret() {
        paint();
        ui::Rect rect;
        JAGE_CHECK(caret_quad(list, ui::Color::rgba(0, 1, 0).packed(), rect));
        return rect;
    }
    void click(float x, float y, int clicks = 1) {
        ui::PointerEvent e{x, y, ui::PointerButton::Left};
        e.clicks = clicks;
        doc.pointer_down(e);
        doc.pointer_up(e);
    }
};
}

JAGE_TEST(text_layout, a_multiline_field_wraps_words_and_long_runs_at_its_content_edges_without_inserting_breaks) {
    FieldScene f;
    const std::string text = "Hello World\nMMMMMMMM";
    f.doc.text_input(text);
    f.paint();
    JAGE_CHECK(f.field.text() == text && f.field.box().content_height == 80 && f.field.box().content_width <= 60);
    f.field.set_caret(0);
    f.doc.key_down({ui::Key::End});
    JAGE_CHECK(f.field.caret() == 6);
    f.field.set_caret(12);
    f.doc.key_down({ui::Key::End});
    JAGE_CHECK(f.field.caret() == 16);
}

JAGE_TEST(text_layout, the_two_sides_of_a_soft_break_share_a_text_index_and_have_distinct_carets) {
    FieldScene f;
    f.doc.text_input("Hello World again");
    f.field.set_caret(0);
    f.doc.key_down({ui::Key::End});
    const ui::Rect end = f.caret();
    JAGE_CHECK(f.field.caret() == 6 && end.x > 40 && end.y == 0);
    f.doc.key_down({ui::Key::Right});
    const ui::Rect start = f.caret();
    JAGE_CHECK(f.field.caret() == 6 && start.x == 10 && start.y == 20);
    f.doc.key_down({ui::Key::Left});
    JAGE_CHECK(f.field.caret() == 6 && f.caret().y == 0);
    f.click(68, 10);
    JAGE_CHECK(f.field.caret() == 6 && f.caret().x == end.x);
    f.click(10, 30);
    JAGE_CHECK(f.field.caret() == 6 && f.caret().y == 20);
    f.doc.key_down({ui::Key::Right});
    JAGE_CHECK(f.field.caret() == 7);
}

JAGE_TEST(text_layout, arrow_home_end_and_page_keys_follow_drawn_lines_across_a_hard_break) {
    FieldScene f;
    f.doc.text_input("Hello World again\nHello World again");
    f.field.set_caret(0);
    f.doc.key_down({ui::Key::Down});
    JAGE_CHECK(f.field.caret() == 6);
    f.doc.key_down({ui::Key::End, true});
    JAGE_CHECK(f.field.caret() == 12 && f.field.selection_anchor() == 6);
    f.doc.key_down({ui::Key::Home});
    JAGE_CHECK(f.field.caret() == 6);
    f.doc.key_down({ui::Key::PageDown});
    JAGE_CHECK(f.field.caret() == 24 && f.caret().y == 40);
    f.doc.key_down({ui::Key::PageUp});
    f.doc.key_down({ui::Key::Up});
    JAGE_CHECK(f.field.caret() == 0 && f.caret().y == 0);
    f.field.set_caret(14);
    f.doc.key_down({ui::Key::End});
    f.doc.key_down({ui::Key::Right});
    JAGE_CHECK(f.field.caret() == 18);
}

JAGE_TEST(text_layout, clicks_and_drags_select_words_and_colour_each_drawn_line) {
    FieldScene f;
    f.doc.text_input("Hello World again");
    f.paint();
    f.doc.pointer_down({10, 10, ui::PointerButton::Left});
    f.doc.pointer_move({68, 30, ui::PointerButton::Left});
    f.doc.pointer_up({68, 30, ui::PointerButton::Left});
    JAGE_CHECK(f.field.selection_anchor() == 0 && f.field.caret() == 12);
    f.paint();
    ui::Rect selection;
    JAGE_CHECK(caret_quad(f.list, ui::Color::rgba(1, 0, 0, 0.35f).packed(), selection));
    JAGE_CHECK(selection.x == 10 && selection.y == 0 && selection.height == 40 && selection.width <= 60);
    f.click(24, 30, 2);
    JAGE_CHECK(f.field.selection_anchor() == 6 && f.field.caret() == 11);
    f.click(24, 30, 3);
    JAGE_CHECK(f.field.selection_anchor() == 6 && f.field.caret() == 12 && f.caret().y == 20);
}

JAGE_TEST(text_layout, pasting_two_thousand_characters_scrolls_only_down_to_the_caret) {
    FieldScene f;
    f.doc.on_clipboard_read = [](std::string& text) { text.assign(2000, 'M'); return true; };
    f.doc.key_down({ui::Key::V, false, true});
    const ui::Rect caret = f.caret();
    const auto& box = f.field.box();
    JAGE_CHECK(f.field.caret() == 2000 && box.scroll_x == 0 && box.scroll_y > 0 && box.scroll_y == box.content_height - 60);
    JAGE_CHECK(caret.y == 40 && caret.height == 20 && caret.x >= 10 && caret.x + caret.width <= 70);
    f.doc.pointer_wheel({20, 20, ui::PointerButton::None, -30, 20});
    f.paint();
    JAGE_CHECK(box.scroll_x == 0 && box.scroll_y == box.content_height - 80);
    f.click(10, 10);
    JAGE_CHECK(f.field.caret() == 1984);
}

JAGE_TEST(text_layout, changing_width_and_pixel_grid_reflows_a_selection_without_moving_its_endpoints) {
    FieldScene f;
    f.doc.text_input("MMMMMMMMMMMM");
    f.field.set_selection(11, 3);
    JAGE_CHECK(f.caret().y == 40 && f.field.box().content_height == 60);
    f.field.set_inline_style("width: 50px");
    JAGE_CHECK(f.caret().y == 40 && f.field.box().scroll_y > 0);
    const float narrow = f.field.box().content_height;
    f.doc.set_pixel_grid(1.5f);
    const ui::Rect scaled = f.caret();
    JAGE_CHECK(scaled.y == 40 && std::fabs(scaled.width * 1.5f - 2) < 0.001f);
    JAGE_CHECK(f.field.caret() == 11 && f.field.selection_anchor() == 3);
    f.field.set_inline_style("width: 120px");
    JAGE_CHECK(f.caret().y == 20 && f.field.box().scroll_y == 0 && f.field.box().content_height < narrow);
    JAGE_CHECK(f.field.caret() == 11 && f.field.selection_anchor() == 3);
}

JAGE_TEST(text_layout, a_field_without_a_wrap_rule_scrolls_sideways_and_switches_back_when_the_rule_is_removed) {
    FieldScene f(false);
    f.doc.text_input("MMMMMMMMMMMM");
    f.paint();
    JAGE_CHECK(f.field.box().scroll_x > 0 && f.field.box().content_height == 20);
    f.field.set_inline_style("white-space: normal");
    f.paint();
    JAGE_CHECK(f.field.box().scroll_x == 0 && f.field.box().content_height == 60);
    f.field.set_inline_style("");
    f.field.set_caret(12);
    f.paint();
    JAGE_CHECK(f.field.box().scroll_x > 0 && f.field.box().content_height == 20);
}

JAGE_TEST(text_layout, a_soft_break_keeps_combining_marks_and_joined_emoji_with_their_base) {
    FieldScene f;
    std::string error;
    JAGE_CHECK(ui::load_default_fonts(f.painter.fonts(), error));
    f.field.set_inline_style("width: 24px");
    f.doc.update();
    f.doc.text_input("e\u0301\U0001F469\u200D\U0001F4BBx");
    f.paint();
    f.field.set_caret(0);
    f.doc.key_down({ui::Key::End});
    JAGE_CHECK(f.field.caret() == 2);
    f.doc.key_down({ui::Key::Right});
    f.doc.key_down({ui::Key::End});
    JAGE_CHECK(f.field.caret() == 5 && f.caret().y == 20);
}

JAGE_TEST(text_layout, an_unchanged_twenty_thousand_character_field_reuses_its_lines) {
    FieldScene f;
    f.field.set_inline_style("width: 260px");
    f.doc.update();
    f.field.set_text(std::string(20000, 'M'));
    f.field.set_caret(0);
    const auto begin = std::chrono::steady_clock::now();
    f.doc.key_down({ui::Key::End});
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begin).count();
    std::printf("    20000 characters, one field layout and End: %.3f ms\n", ms);
    JAGE_CHECK(f.field.caret() > 0 && f.field.caret() < 20);
    f.paint();
    jage::core::reset();
    for (int i = 0; i < 5; ++i) f.paint();
    const jage::core::Capture capture = jage::core::capture();
    for (const auto& z : capture.zones) JAGE_CHECK(z.name != "text.wrap" && z.name != "text.shape" && z.name != "text.layout");
}

// The caret stands at the pen the next character starts from (manual 13, "Caret").
JAGE_TEST(text_layout, the_caret_stands_at_the_pen_the_next_character_starts_from) {
    auto fonts = load_fonts();
    ui::TextStyle st;
    st.font_size = 16;
    st.font_family = "Roboto";
    const ui::TextBlock b = settled_layout("ab c", st, *fonts);
    JAGE_CHECK(b.glyphs.size() == 3 && laid_units(b) == 4);  // the space: a pen, no quad
    if (b.glyphs.size() != 3) return;
    JAGE_CHECK(b.caret_x(1, 0) == b.glyphs[1].pen_x && b.caret_x(3, 0) == b.glyphs[2].pen_x && b.caret_x(3, 0) > b.caret_x(2, 0) && !b.caret(1, 0).rtl);
    const ui::TextBlock trailing = settled_layout("ab ", st, *fonts);
    JAGE_CHECK(trailing.caret_x(3, 0) > trailing.caret_x(2, 0));  // a trailing space's advance counts
    ui::TextStyle centred = st;
    centred.max_width = 200;
    centred.align = ui::TextAlign::Center;
    const ui::TextBlock c = settled_layout("ab", centred, *fonts);
    JAGE_CHECK(c.lines[0].x > 50 && c.caret_x(0, 0) == c.lines[0].x);
    ui::TextStyle wrapped = st;
    wrapped.max_width = 60;
    const ui::TextBlock w = settled_layout("Hello World again", wrapped, *fonts);
    JAGE_CHECK(w.lines.size() == 3);
    if (w.lines.size() == 3) {
        const int u = w.lines[1].first_unit;
        JAGE_CHECK(w.line_of(u) == 1 && w.caret_x(u, 1) == w.lines[1].x && w.line_of(u - 1) == 0);
    }
    const ui::TextBlock empty = settled_layout("", st, *fonts);
    JAGE_CHECK(empty.lines.size() == 1 && empty.caret_x(0, 0) == empty.lines[0].x && !empty.caret(0, 0).rtl);
}

// No caret inside a grapheme cluster; a ligature's advance divided equally; a click uses the same places.
JAGE_TEST(text_layout, a_caret_never_stands_inside_a_grapheme_cluster_and_a_ligature_is_divided_equally) {
    auto fonts = load_fonts();
    ui::TextStyle st;
    st.font_size = 32;
    st.font_family = "Roboto";
    const ui::TextBlock acute = settled_layout("e\xCC\x81x", st, *fonts);  // e, combining acute, x
    const float e0 = acute.caret_x(0, 0), e1 = acute.caret_x(2, 0);
    JAGE_CHECK(acute.caret_x(1, 0) == e1 && acute.unit_at(e0 + (e1 - e0) * 0.6f, 0) == 2 && acute.unit_at(e0 + (e1 - e0) * 0.4f, 0) == 0);
    const ui::TextBlock fi = settled_layout("fi", st, *fonts);
    std::printf("    Roboto's fi: %zu glyph(s)\n", fi.glyphs.size());
    JAGE_CHECK(fi.glyphs.size() == 1);  // Roboto carries the fi ligature: the division is proven, never passed by
    if (fi.glyphs.size() == 1) {
        const float from = fi.caret_x(0, 0), to = fi.caret_x(2, 0), middle = fi.caret_x(1, 0);
        std::printf("    the ligature from %.3f to %.3f, the caret between f and i at %.3f\n", static_cast<double>(from), static_cast<double>(to), static_cast<double>(middle));
        JAGE_CHECK(middle == from + (to - from) / 2 && fi.unit_at(middle + 0.1f, 0) == 1);
    }
}

// A lam-alef ligature is divided equally, the lam at the right; no unit gets a pen of no width.
JAGE_TEST(text_layout, a_lam_alef_ligature_is_divided_equally_with_the_lam_at_the_right) {
    auto fonts = load_fonts();
    ui::TextStyle st;
    st.font_size = 32;
    st.font_family = "NotoNaskhArabic";
    const ui::TextBlock la = settled_layout("\xD9\x84\xD8\xA7", st, *fonts);  // lam, alef
    JAGE_CHECK(la.pens.size() == 2 && la.glyphs.size() == 1 && la.right_to_left);
    if (la.pens.size() != 2) return;
    const ui::UnitPen& lam = la.pens[0];
    const ui::UnitPen& alef = la.pens[1];
    std::printf("    %zu glyph(s), %.3f wide; lam %.3f to %.3f (laid %d), alef %.3f to %.3f (laid %d); the caret between them %.3f\n", la.glyphs.size(), static_cast<double>(la.width), static_cast<double>(lam.left), static_cast<double>(lam.right), lam.laid ? 1 : 0,
                static_cast<double>(alef.left), static_cast<double>(alef.right), alef.laid ? 1 : 0, static_cast<double>(la.caret_x(1, 0)));
    JAGE_CHECK(lam.laid && alef.laid && lam.rtl && alef.rtl && lam.grapheme && alef.grapheme);
    JAGE_CHECK(lam.right - lam.left > 1 && alef.right - alef.left > 1 && std::fabs((lam.right - lam.left) - (alef.right - alef.left)) < 1e-3f);
    JAGE_CHECK(lam.right == la.width && alef.left == 0 && lam.left == alef.right && la.caret_x(1, 0) == lam.left);
}

// In a right-to-left run the caret after a character stands at its left end.
JAGE_TEST(text_layout, a_right_to_left_caret_stands_at_the_left_end_of_the_character_before_it) {
    auto fonts = load_fonts();
    ui::TextStyle st;
    st.font_size = 20;
    st.font_family = "NotoNaskhArabic";
    const ui::TextBlock ar = settled_layout("\xD9\x85\xD8\xB1\xD8\xAD\xD8\xA8\xD8\xA7", st, *fonts);  // marhaba: five letters
    bool falls = true;
    for (int u = 0; u < 5; ++u) falls = falls && ar.caret_x(u, 0) > ar.caret_x(u + 1, 0) && ar.caret(u + 1, 0).rtl;
    std::printf("    Arabic: caret before the first letter %.2f (block %.2f wide), after it %.2f, after the last %.2f\n", static_cast<double>(ar.caret_x(0, 0)), static_cast<double>(ar.width),
                static_cast<double>(ar.caret_x(1, 0)), static_cast<double>(ar.caret_x(5, 0)));
    JAGE_CHECK(ar.right_to_left && falls && ar.caret(0, 0).rtl && ar.caret_x(0, 0) == ar.width && ar.caret_x(5, 0) == 0 && ar.caret_x(1, 0) == ar.pens[0].left);
    const ui::Rect rtl = ui::caret_rect(ar.caret_x(1, 0) + 0.3f, 0, 20, 0, true);
    JAGE_CHECK(rtl.x + rtl.width == std::round(ar.caret_x(1, 0) + 0.3f) && rtl.width == 1);
    st.font_family = "Roboto";
    const ui::TextBlock mixed = settled_layout("abc \xD7\xA9\xD7\x9C\xD7\x95\xD7\x9D def", st, *fonts);  // abc shalom def
    const ui::CaretPlace after_space = mixed.caret(4, 0), after_shin = mixed.caret(5, 0), after_mem = mixed.caret(8, 0), after_second_space = mixed.caret(9, 0);
    std::printf("    mixed: after the space %.2f, after the shin %.2f (rtl %d), after the final mem %.2f (rtl %d), after the next space %.2f\n", static_cast<double>(after_space.x), static_cast<double>(after_shin.x),
                after_shin.rtl ? 1 : 0, static_cast<double>(after_mem.x), after_mem.rtl ? 1 : 0, static_cast<double>(after_second_space.x));
    JAGE_CHECK(!after_space.rtl && after_shin.rtl && after_mem.rtl && after_mem.x == after_space.x && after_shin.x > after_mem.x && !after_second_space.rtl && after_second_space.x > after_shin.x);
}

// The caret lands on device pixels at scale 1 and 1.5 and a click uses the same pens.
JAGE_TEST(text_layout, the_caret_lands_on_device_pixels_at_scale_1_and_1_5_and_a_click_uses_the_same_pens) {
    JAGE_CHECK(ui::caret_rect(10.49f, 0, 20, 0).x == 10 && ui::caret_rect(10.51f, 0, 20, 0).x == 11 && ui::caret_rect(10.51f, 0, 20, 0).width == 1);
    const ui::Rect at_1_5 = ui::caret_rect(10.2f, 0, 20, 1.5f);
    JAGE_CHECK(at_1_5.x * 1.5f == std::round(10.2f * 1.5f) && at_1_5.width * 1.5f == 2);
    auto fonts = load_fonts();
    for (const float scale : {1.0f, 1.5f}) {
        ui::Painter painter(fonts);
        ui::Document doc;
        JAGE_CHECK(doc.load_markup(R"(<UI><TextField name="f" text="ab c" style="font-family: Roboto; font-size: 16px; margin-left: 10.3px; width: 200px; height: 24px; padding: 0px; border-width: 0px; color: #12ab34"/><TextField name="r" text="ab" style="font-family: Roboto; font-size: 16px; width: 100px; height: 24px; padding: 0px; border-width: 0px; text-align: right; color: #34ab12"/></UI>)"));
        doc.set_measure(painter.measure());
        doc.set_caret_locator(painter.caret_locator());
        doc.set_pixel_grid(scale);
        doc.set_size(300, 100);
        doc.update();
        ui::Element* field = doc.find("f");
        ui::Element* right = doc.find("r");
        JAGE_CHECK(field != nullptr && right != nullptr);
        if (field == nullptr || right == nullptr) return;
        doc.focus(field);
        field->set_caret(1);
        doc.update();
        fonts->settle();
        ui::DrawList list;
        painter.paint(doc, list);
        ui::Rect caret;
        JAGE_CHECK(caret_quad(list, ui::Color::rgba(0x12 / 255.0f, 0xab / 255.0f, 0x34 / 255.0f, 1).packed(), caret));
        const ui::TextBlock b = settled_layout("ab c", painter.text_style_of(*field, 200), *fonts);
        const float pen = field->box().world.x + b.caret_x(1, 0);
        std::printf("    scale %.1f: pen %.4f, caret from %.4f wide %.4f (device %.3f, %.3f)\n", static_cast<double>(scale), static_cast<double>(pen), static_cast<double>(caret.x), static_cast<double>(caret.width),
                    static_cast<double>(caret.x * scale), static_cast<double>(caret.width * scale));
        JAGE_CHECK(std::fabs(caret.x * scale - std::round(pen * scale)) < 1e-3f && std::fabs(caret.width * scale - std::max(1.0f, std::round(scale))) < 1e-3f);
        // a click two thirds into the space puts the caret after it
        const float from = b.caret_x(2, 0), to = b.caret_x(3, 0), at = field->box().world.x + from + 2 * (to - from) / 3;
        doc.pointer_down(ui::PointerEvent{at, field->box().world.y + 10, ui::PointerButton::Left});
        doc.pointer_up(ui::PointerEvent{at, field->box().world.y + 10, ui::PointerButton::Left});
        JAGE_CHECK(field->caret() == 3);
        // the right-aligned field's caret at its end stays inside its box
        doc.focus(right);
        right->set_caret(2);
        doc.update();
        painter.paint(doc, list);
        ui::Rect end;
        JAGE_CHECK(caret_quad(list, ui::Color::rgba(0x34 / 255.0f, 0xab / 255.0f, 0x12 / 255.0f, 1).packed(), end));
        const ui::Rect box = right->box().world;
        JAGE_CHECK(end.x >= box.x && end.x + end.width <= box.x + box.width + 1e-3f && end.width > 0);
    }
}

JAGE_TEST(text_layout, a_placeholder_draws_only_in_an_empty_field_and_never_takes_the_caret) {
    auto fonts = load_fonts();
    ui::Painter painter(fonts);
    ui::Document doc;
    JAGE_CHECK(doc.load_markup(R"(<UI><TextField name="f" placeholder="Name" style="font-family: Roboto; width: 200px; color: #123456; --fg-dim: #6789ab"/></UI>)"));
    doc.set_measure(painter.measure());
    doc.set_caret_locator(painter.caret_locator());
    doc.set_size(320, 480);
    ui::DrawList list;
    const auto glyphs = [](const ui::DrawList& drawing, std::uint32_t color) {
        std::vector<std::pair<float, float>> uv;
        for (const auto& v : drawing.vertices())
            if (v.mode == static_cast<std::uint32_t>(ui::DrawMode::Text) && v.color == color) uv.emplace_back(v.u, v.v);
        return uv;
    };
    const auto check = [&](const ui::Element& field, std::string_view text, bool hint) {
        doc.update();
        fonts->settle();
        painter.paint(doc, list);
        const auto style = painter.text_style_of(field, 200);
        ui::DrawList expected;
        expected.text(settled_layout(text, style, *fonts), *fonts, 0, 0, ui::Color::rgba(1, 1, 1), style.font_size);
        const auto wanted = glyphs(expected, 0xffffffffu);
        const auto dim = glyphs(list, 0xffab8967u), normal = glyphs(list, 0xff563412u);
        JAGE_CHECK(!wanted.empty() && (hint ? dim : normal) == wanted && (hint ? normal : dim).empty());
    };
    ui::Element& field = *doc.find("f");
    check(field, "Name", true);
    doc.focus(&field);
    field.set_attribute("password", "true");
    check(field, "Name", true);
    JAGE_CHECK(field.text().empty() && field.display_text().empty() && field.box().content_width == 0);
    JAGE_CHECK(painter.caret_locator()(field, 40, 0) == 0);
    field.set_attribute("password", "false");
    doc.text_input("Jo");
    check(field, "Jo", false);
    field.set_text("");
    field.set_attribute("placeholder", "Search");
    check(field, "Search", true);
    JAGE_CHECK(doc.load_markup(R"(<UI><NumberField name="n" value="7" unit="mm" placeholder="Width" style="font-family: Roboto; width: 200px; color: #123456; --fg-dim: #6789ab"/></UI>)"));
    doc.update();
    ui::Element& number = *doc.find("n");
    doc.focus(&number);
    doc.key_down({ui::Key::End});
    doc.key_down({ui::Key::Backspace});
    check(number, "Width", true);
    JAGE_CHECK(number.text().empty() && number.value() == 7);
    doc.text_input("2");
    check(number, "2 mm", false);
}

// An empty right-to-left field has its caret at its right end.
JAGE_TEST(text_layout, an_empty_right_to_left_field_has_its_caret_at_the_right_end) {
    auto fonts = load_fonts();
    ui::TextStyle st;
    st.font_size = 16;
    st.font_family = "Roboto";
    st.direction = ui::TextDirection::Rtl;
    const ui::TextBlock empty = ui::layout_text("", st, *fonts);
    const ui::CaretPlace at = empty.caret(0, 0);
    st.direction = ui::TextDirection::Auto;
    // an empty paragraph after a right-to-left one has its own base direction: no strong character, left to right
    const ui::TextBlock lines = settled_layout("\xD8\xA8\n\nab", st, *fonts);
    const ui::CaretPlace second = lines.lines.size() == 3 ? lines.caret(lines.lines[1].first_unit, 1) : ui::CaretPlace{true, true};
    std::printf("    empty rtl block: right_to_left %d, caret rtl %d; after an Arabic paragraph, %zu lines, the empty line's caret rtl %d\n", empty.right_to_left ? 1 : 0, at.rtl ? 1 : 0, lines.lines.size(), second.rtl ? 1 : 0);
    JAGE_CHECK(empty.right_to_left && at.rtl);
    JAGE_CHECK(lines.right_to_left && lines.lines.size() == 3 && !second.rtl);
    ui::Painter painter(fonts);
    ui::Document doc;
    JAGE_CHECK(doc.load_markup(R"(<UI><TextField name="f" text="" placeholder="اسم" style="font-family: Roboto; font-size: 16px; margin-left: 10px; width: 200px; height: 24px; padding: 0px; border-width: 0px; direction: rtl; color: #12ab34"/></UI>)"));
    doc.set_measure(painter.measure());
    doc.set_caret_locator(painter.caret_locator());
    doc.set_size(300, 100);
    doc.update();
    ui::Element* field = doc.find("f");
    JAGE_CHECK(field != nullptr);
    if (field == nullptr) return;
    doc.focus(field);
    doc.update();
    ui::DrawList list;
    painter.paint(doc, list);
    ui::Rect caret;
    JAGE_CHECK(caret_quad(list, ui::Color::rgba(0x12 / 255.0f, 0xab / 255.0f, 0x34 / 255.0f, 1).packed(), caret));
    const ui::Rect box = field->box().world;
    std::printf("    the empty field %.1f to %.1f: its caret %.1f to %.1f\n", static_cast<double>(box.x), static_cast<double>(box.x + box.width), static_cast<double>(caret.x), static_cast<double>(caret.x + caret.width));
    JAGE_CHECK(std::fabs(caret.x + caret.width - (box.x + box.width)) < 1e-3f && caret.width > 0);
    bool ink = false;
    for (const auto& v : list.vertices()) {
        if (v.mode != static_cast<std::uint32_t>(ui::DrawMode::Text)) continue;
        ink = true;
        JAGE_CHECK(v.x > box.x + box.width / 2);
    }
    JAGE_CHECK(ink);
}

// Unwrapped text still aligns in its box: centred text sits in the middle, not at the left edge.
JAGE_TEST(text_layout, unwrapped_text_centres_in_its_box) {
    auto fonts = load_fonts();
    ui::Painter painter(fonts);
    ui::Document doc;
    JAGE_CHECK(doc.load_markup(R"(<UI><Label text="Set sail" style="font-family: Roboto; width: 300px; white-space: nowrap; text-align: center; color: #ffffff"/></UI>)"));
    doc.set_measure(painter.measure());
    doc.set_size(320, 100);
    JAGE_CHECK(doc.update());
    ui::DrawList list;
    painter.fonts().settle();  // a fixed clock settles before every paint
    painter.paint(doc, list);
    float lo = 1e9f, hi = -1e9f;
    for (const ui::CanvasVertex& v : list.vertices()) if ((v.color >> 24) != 0 && v.p0 > 0 && v.u > 0) { lo = std::min(lo, v.x); hi = std::max(hi, v.x); }
    JAGE_CHECK(lo > 80 && hi < 220 && std::fabs((lo + hi) / 2 - 150) < 6);
}

// Under a scale transform a glyph's edge offset scales with its distance field: a synthesised bold and an outline keep their weight.
JAGE_TEST(canvas, a_scaled_glyph_grows_its_edge_by_the_scale) {
    auto fonts = load_fonts();
    ui::TextStyle st;
    st.font_size = 20;
    st.font_family = "Roboto";
    st.bold = true;
    const ui::TextBlock block = settled_layout("l", st, *fonts);
    ui::DrawList plain, scaled;
    scaled.push_transform(0, 3, 3, 0, 0);
    for (ui::DrawList* d : {&plain, &scaled}) d->text(block, *fonts, 0, 0, ui::Color::rgba(1, 1, 1, 1), st.font_size, 0, ui::Color::rgba(0, 0, 0, 0), false, ui::Color::rgba(0, 0, 0, 0), 0, 0, 1);
    JAGE_CHECK(!plain.vertices().empty() && plain.vertices().size() == scaled.vertices().size());
    if (plain.vertices().empty() || plain.vertices().size() != scaled.vertices().size()) return;
    const ui::CanvasVertex &a = plain.vertices()[0], &b = scaled.vertices()[0];
    std::printf("    edge offset %.4f, under scale 3 %.4f; distance scale %.4f, %.4f\n", static_cast<double>(a.p1), static_cast<double>(b.p1), static_cast<double>(a.p0), static_cast<double>(b.p0));
    JAGE_CHECK(a.p1 > 0 && std::fabs(b.p1 - 3 * a.p1) < 1e-4f && std::fabs(b.p0 - 3 * a.p0) < 1e-4f);
}

JAGE_TEST(canvas, a_text_outline_keeps_its_width_and_opacity_separate_from_the_face) {
    auto fonts = load_fonts();
    ui::TextStyle st;
    st.font_size = 16;
    st.font_family = "Roboto";
    // a fixed clock: the layout waits for the settle, then every glyph has its quad
    JAGE_CHECK(ui::layout_text("Hale", st, *fonts).pending_glyphs == 4);
    fonts->settle();
    const ui::TextBlock b = ui::layout_text("Hale", st, *fonts);
    JAGE_CHECK(b.pending_glyphs == 0);
    ui::DrawList list;
    list.push_transform(0, 2, 2, 0, 0);
    list.push_opacity(0.5f);
    list.text(b, *fonts, 0, 0, ui::Color::rgba(1, 1, 1, 1), 16, 0.75f, ui::Color::rgba(0.5f, 0, 1, 0.5f));
    const std::size_t n = b.glyphs.size() * 4;
    JAGE_CHECK(list.vertices().size() == n);
    if (list.vertices().empty()) return;
    const ui::CanvasVertex& v = list.vertices()[0];
    JAGE_CHECK(v.p1 == 0 && v.p2 == 2 && v.p3 == 1.5f);
    JAGE_CHECK(v.r0 == 0.125f && v.r1 == 0 && v.r2 == 0.25f && v.r3 == 0.25f);
    ui::DrawList plain;
    plain.text(b, *fonts, 0, 0, ui::Color::rgba(1, 1, 1, 1), 16, 0.0f, ui::Color::rgba(0, 0, 0, 1), false, ui::Color::rgba(0, 0, 0, 1), 0, 0);
    JAGE_CHECK(plain.vertices().size() == n && plain.vertices()[0].p1 == 0.0f && plain.vertices()[0].p2 == 0.0f);  // no outline: the face as it is
}

JAGE_TEST(render, a_text_outline_covers_only_the_distance_band_outside_the_face) {
    if (!jage::test::require_native_backend("text outline coverage")) return;
    jage::rhi::DeviceDesc dd;
    dd.name = "ui-tests";
    auto dev = jage::rhi::create_device(dd);
    JAGE_CHECK(dev != nullptr);
    if (!dev) return;
    // Four texels per sample keep the centre of each strip independent of texture filtering.
    constexpr std::array<std::uint8_t, 8> samples{0, 32, 80, 96, 112, 128, 144, 255};
    jage::assets::FontAtlas atlas;
    atlas.width = 32; atlas.height = 16;
    atlas.pixel_size = 16; atlas.radius = 4;
    atlas.ascender = 12; atlas.descender = -4;
    atlas.glyphs = {{'I', 1, 0, 0, 32, 16, 0, 12, 32}};
    for (unsigned y = 0; y < atlas.height; ++y)
        for (const auto value : samples) atlas.pixels.insert(atlas.pixels.end(), 4, value);
    auto fonts = std::make_shared<ui::FontSet>();
    (void)fonts->add("Strip", std::move(atlas));
    ui::Painter painter(fonts);
    const auto coverage = [](float d) {
        const float u = std::clamp(0.5f + d / 1.5f, 0.0f, 1.0f);
        return u * u * (3 - 2 * u);
    };
    for (float width : {0.25f, 1.0f, 5.0f}) {
        ui::Document doc;
        const std::string css = "font-family: Strip; font-size: 16px; font-weight: bold; color: #ff0000; padding: 0; margin: 0; text-outline: " + std::to_string(width) + "px #00ff0080";
        JAGE_CHECK(doc.load_markup("<UI><Label text=\"I\" style=\"" + css + "\"/></UI>"));
        std::vector<std::uint8_t> pixels;
        std::string error;
        JAGE_CHECK(ui::render_document_to_image(*dev, doc, painter, 48, 24, pixels, error, ui::Color::transparent()));
        if (pixels.size() != 48 * 24 * 4) { JAGE_CHECK(false); return; }
        float worst = 0;
        for (std::size_t k = 0; k < samples.size(); ++k) {
            const float distance = (2.0f * static_cast<float>(samples[k]) / 255.0f - 1) * 4;
            const float grow = 16.0f * (151 - 88) / 2000;
            const float face = coverage(distance + grow);
            const float ring = coverage(distance + std::min(grow + width, 4 - 0.75f)) - face;
            const auto* pixel = &pixels[(12 * 48 + 4 * k + 2) * 4];
            const float red = 255 * face, green = 128 * ring;
            worst = std::max({worst, std::abs(pixel[0] - red), std::abs(pixel[1] - green), std::abs(pixel[3] - (red + green))});
        }
        std::printf("    outline %.2f px: largest coverage error %.3f levels\n", static_cast<double>(width), static_cast<double>(worst));
        JAGE_CHECK(worst <= 1.0f);
    }
    dev->wait_idle();
}

// A line box without text has no height (CSS 2.2, 9.4.2), so an empty label is its padding alone; a field keeps a line for its caret
JAGE_TEST(text_layout, an_empty_label_has_no_line_and_an_empty_field_keeps_one) {
    auto fonts = load_fonts();
    ui::Painter painter(fonts);
    ui::Document doc;
    JAGE_CHECK(doc.load_markup(R"(<UI><Label name="hint" text="" style="font-family: Roboto; font-size: 19px; padding: 4px 0; margin: 0"/><TextField name="field" text="" style="font-family: Roboto; padding: 0; margin: 0; border-width: 0"/></UI>)"));
    doc.set_measure(painter.measure());
    doc.set_size(400, 200);
    JAGE_CHECK(doc.update());
    JAGE_CHECK(doc.find("hint")->box().rect.height == 8 && doc.find("field")->box().rect.height > 10);
}

// CSS Text 3, 4.1.1: a collapsible space after another collapsible space has zero advance width, so three spaces take one's room
JAGE_TEST(text_layout, a_label_lays_a_run_of_spaces_out_as_one_space) {
    auto fonts = load_fonts();
    ui::TextStyle st;
    st.font_size = 14;
    st.font_family = "Roboto";
    const float single = settled_layout("Alt+click chart: spawn Ctrl+F10: key", st, *fonts).width;
    st.collapse_spaces = true;
    JAGE_CHECK(settled_layout("Alt+click chart: spawn   Ctrl+F10: key", st, *fonts).width == single);
    st.collapse_spaces = false;
    JAGE_CHECK(settled_layout("Alt+click chart: spawn   Ctrl+F10: key", st, *fonts).width > single + 4);
    ui::Painter painter(fonts);
    ui::Document doc;
    const std::string width = std::to_string(static_cast<int>(std::ceil(single)) + 1);
    JAGE_CHECK(doc.load_markup("<UI><Label name=\"note\" text=\"F10 panel   F9 free camera&#10;Alt+click chart: spawn   Ctrl+F10: key\" style=\"font-family: Roboto; font-size: 14px; padding: 0; margin: 0; width: " + width + "px\"/>"
                               "<Label name=\"pre\" text=\"a   b\" style=\"font-family: Roboto; font-size: 14px; white-space: pre\"/><TextField name=\"field\" text=\"a   b\"/></UI>"));
    doc.set_measure(painter.measure());
    doc.set_size(800, 400);
    JAGE_CHECK(doc.update());
    const float line = ui::line_height_of(painter.text_style_of(*doc.find("note"), 0), *fonts);
    JAGE_CHECK(std::fabs(doc.find("note")->box().rect.height - 2 * line) < 0.01f);  // two lines, the line feed kept
    JAGE_CHECK(painter.text_style_of(*doc.find("note"), 0).collapse_spaces && !painter.text_style_of(*doc.find("pre"), 0).collapse_spaces && !painter.text_style_of(*doc.find("field"), 0).collapse_spaces);
}

namespace {
// the glyph quads of one colour by the line under `top` they stand on: each line's ink from left to right
std::map<int, std::pair<float, float>> drawn_lines(const ui::DrawList& list, const ui::Color& colour, float top, float line) {
    std::map<int, std::pair<float, float>> out;
    const auto& v = list.vertices();
    for (std::size_t i = 0; i + 3 < v.size(); ++i) {
        if (v[i].mode != static_cast<std::uint32_t>(ui::DrawMode::Text) || v[i].color != colour.packed()) continue;
        const int row = static_cast<int>(std::floor(((v[i].y + v[i + 2].y) / 2 - top) / line));
        const auto at = out.try_emplace(row, v[i].x, v[i + 2].x).first;
        at->second = {std::min(at->second.first, v[i].x), std::max(at->second.second, v[i + 2].x)};
        i += 3;
    }
    return out;
}
float whole_line(std::string_view text, ui::FontSet& fonts) {
    ui::TextStyle st;
    st.font_size = 16;
    st.font_family = "Roboto";
    return settled_layout(text, st, fonts).width;
}
const char* const kWrapped = "margin: 0; padding: 0; border-width: 0; white-space: normal; font-family: Roboto; font-size: 16px; line-height: 24px; ";
}

JAGE_TEST(text_layout, a_wrapped_text_is_drawn_in_the_lines_its_box_was_measured_for) {
    auto fonts = load_fonts();
    const std::string text = "alpha beta gamma delta";
    const float whole = whole_line(text, *fonts);
    // a pixel of a point and a half, and a point of a pixel and a half
    for (const float grid : {1 / 1.5f, 1.5f}) {
        ui::Painter painter(fonts);
        ui::Document doc;
        // the last word misses the line by half a pixel; the box starts on a fraction, so the grid widens it by more than that
        const std::string at = "position: absolute; left: " + std::to_string(0.6f / grid) + "px; width: " + std::to_string(whole - 0.5f / grid) + "px; " + kWrapped;
        const auto label = [&](const char* name, const std::string& shown, int top, const char* style) {
            return "<Label name=\"" + std::string(name) + "\" text=\"" + shown + "\" style=\"" + at + "top: " + std::to_string(top) + "px; " + style + "\"/>";
        };
        JAGE_CHECK(doc.load_markup("<UI>" + label("left", text, 0, "color: #ff0000") + label("right", text, 96, "color: #00ff00; text-align: right") +
                                   label("right_word", "delta", 192, "color: #0000ff; text-align: right; white-space: nowrap") +
                                   label("centre", text, 288, "color: #ffff00; text-align: center") +
                                   label("centre_word", "delta", 384, "color: #ff00ff; text-align: center; white-space: nowrap") + "</UI>"));
        doc.set_measure(painter.measure());
        doc.set_pixel_grid(grid);
        doc.set_size(800, 600);
        doc.update();
        fonts->settle();
        ui::DrawList list;
        painter.paint(doc, list);
        const auto lines = [&](const char* name, const ui::Color& colour) { return drawn_lines(list, colour, doc.find(name)->box().world.y, 24); };
        const auto left = lines("left", ui::Color::rgba(1, 0, 0)), right = lines("right", ui::Color::rgba(0, 1, 0)), centre = lines("centre", ui::Color::rgba(1, 1, 0));
        const auto right_word = lines("right_word", ui::Color::rgba(0, 0, 1)), centre_word = lines("centre_word", ui::Color::rgba(1, 0, 1));
        for (const char* name : {"left", "right", "centre"}) {
            const ui::Rect box = doc.find(name)->box().world;
            std::printf("    grid %.4f %s: line %.4f, box %.4f x %.4f, drawn lines %zu\n", static_cast<double>(grid), name, static_cast<double>(whole), static_cast<double>(box.width), static_cast<double>(box.height),
                        name[0] == 'l' ? left.size() : name[0] == 'r' ? right.size() : centre.size());
            JAGE_CHECK(box.width > whole && box.height == 48);
        }
        JAGE_CHECK(left.size() == 2 && right.size() == 2 && centre.size() == 2 && right_word.size() == 1 && centre_word.size() == 1);
        // right and centre stay relative to the box: the second line stands where the same word stands alone
        const auto same = [](const std::map<int, std::pair<float, float>>& wrapped, const std::map<int, std::pair<float, float>>& alone) {
            return wrapped.contains(1) && alone.contains(0) && std::fabs(wrapped.at(1).first - alone.at(0).first) < 0.001f && std::fabs(wrapped.at(1).second - alone.at(0).second) < 0.001f;
        };
        JAGE_CHECK(same(right, right_word));
        JAGE_CHECK(same(centre, centre_word));
    }
}

JAGE_TEST(text_layout, no_width_and_no_grid_draws_a_wrapped_text_in_other_lines_than_its_box_holds) {
    auto fonts = load_fonts();
    const std::string text = "alpha beta gamma delta";
    const auto label = [&](const char* name, const char* style) { return "<Label name=\"" + std::string(name) + "\" text=\"" + text + "\" style=\"" + kWrapped + style + "\"/>"; };
    const std::pair<const char*, ui::Color> texts[] = {{"stretched", ui::Color::rgba(1, 0, 0)}, {"own", ui::Color::rgba(0, 1, 0)}, {"row", ui::Color::rgba(0, 0, 1)},
                                                       {"right", ui::Color::rgba(1, 1, 0)}, {"centre", ui::Color::rgba(1, 0, 1)}, {"field", ui::Color::rgba(0, 1, 1)}};
    for (const float grid : {1 / 1.5f, 1.25f, 1.5f}) {
        ui::Painter painter(fonts);
        ui::Document doc;
        // a stretched label, one as wide as its text, one shrunk in a row, two aligned ones and a field
        JAGE_CHECK(doc.load_markup("<UI><VisualElement name=\"column\" style=\"position: absolute; left: " + std::to_string(0.6f / grid) + "px; top: 0\">" + label("stretched", "color: #ff0000") +
                                   "<VisualElement style=\"align-items: flex-start\">" + label("own", "color: #00ff00; padding: 12px") + "</VisualElement>" +
                                   "<VisualElement style=\"flex-direction: row; align-items: flex-start\">" + label("row", "color: #0000ff; padding: 12px") + "<VisualElement style=\"width: 12px; height: 12px; flex-shrink: 0\"/></VisualElement>" +
                                   label("right", "color: #ffff00; text-align: right") + label("centre", "color: #ff00ff; text-align: center") +
                                   "<TextField name=\"field\" multiline=\"true\" text=\"" + text + "\" style=\"" + kWrapped + "color: #00ffff\"/></VisualElement></UI>"));
        doc.set_measure(painter.measure());
        doc.set_pixel_grid(grid);
        doc.set_size(800, 1200);
        ui::Element& column = *doc.find("column");
        ui::DrawList list;
        int off = 0;
        for (int tenths = 400; tenths <= 1900; ++tenths) {
            column.set_inline_property("width", std::to_string(static_cast<double>(tenths) / 10) + "px");
            doc.update();
            fonts->settle();
            painter.paint(doc, list);
            for (const auto& [name, colour] : texts) {
                const ui::Element& e = *doc.find(name);
                const float held = e.box().world.height - e.style().vertical_padding_border();
                const std::size_t lines = drawn_lines(list, colour, e.box().world.y + e.style().padding[0], 24).size();
                if (std::fabs(held - 24 * static_cast<float>(lines)) < 0.01f) continue;
                if (++off <= 5) std::printf("    grid %.4f width %.1f %s: box holds %.3f, %zu lines drawn\n", static_cast<double>(grid), tenths / 10.0, name, static_cast<double>(held / 24), lines);
            }
        }
        if (off != 0) std::printf("    grid %.4f: %d boxes off\n", static_cast<double>(grid), off);
        JAGE_CHECK(off == 0);
    }
}

JAGE_TEST(text_layout, a_width_a_float_step_under_a_line_still_holds_it) {
    auto fonts = load_fonts();
    const std::string text = "alpha beta gamma delta";
    ui::TextStyle st;
    st.font_size = 16;
    st.font_family = "Roboto";
    const float whole = whole_line(text, *fonts);
    st.max_width = whole - 0.0005f;
    JAGE_CHECK(settled_layout(text, st, *fonts).lines.size() == 1);
    st.max_width = whole - 0.01f;
    JAGE_CHECK(settled_layout(text, st, *fonts).lines.size() == 2);
}

JAGE_TEST(text_layout, the_caret_and_the_selection_stand_on_the_lines_a_field_was_laid_out_in) {
    auto fonts = load_fonts();
    const std::string text = "alpha beta gamma delta";
    const float whole = whole_line(text, *fonts), grid = 1 / 1.5f;
    for (const char* align : {"left", "center", "right"}) {
        ui::Painter painter(fonts);
        ui::Document doc;
        ui::Element& field = doc.root().add(ui::make_element("TextField"));
        field.set_attribute("multiline", "true");
        field.set_inline_style("position: absolute; left: " + std::to_string(0.6f / grid) + "px; top: 0; width: " + std::to_string(whole - 0.5f / grid) + "px; height: 96px; " + kWrapped +
                               "color: #00ff00; border-color: #ff0000; border-radius: 0; text-align: " + align);
        doc.set_size(800, 200);
        doc.set_measure(painter.measure());
        doc.set_caret_locator(painter.caret_locator());
        doc.set_pixel_grid(grid);
        doc.update();
        doc.focus(&field);
        doc.text_input(text);
        ui::DrawList list;
        const auto paint = [&] {
            doc.update();
            fonts->settle();
            painter.paint(doc, list);
        };
        paint();
        field.set_selection(22, 17);
        paint();
        ui::Rect caret, selection;
        JAGE_CHECK(caret_quad(list, ui::Color::rgba(0, 1, 0).packed(), caret) && caret_quad(list, ui::Color::rgba(1, 0, 0, 0.35f).packed(), selection));
        std::printf("    %s: caret %.3f %.3f, selection %.3f %.3f wide %.3f\n", align, static_cast<double>(caret.x), static_cast<double>(caret.y), static_cast<double>(selection.x), static_cast<double>(selection.y), static_cast<double>(selection.width));
        // "delta" is the second line: the selection covers its ink there and the caret ends it
        const auto lines = drawn_lines(list, ui::Color::rgba(0, 1, 0), 0, 24);
        JAGE_CHECK(lines.size() == 2 && selection.y == 24 && caret.y == 24 && selection.height == 24);
        JAGE_CHECK(lines.contains(1) && std::fabs(lines.at(1).first - selection.x) < 4 && std::fabs(lines.at(1).second - (selection.x + selection.width)) < 4);
        // Home finds the start of the drawn line, and a click on the drawn line finds its ends
        doc.key_down({ui::Key::Home});
        JAGE_CHECK(field.caret() == 17);
        const auto click = [&](float x) {
            doc.update(1.0f);  // a second apart: no double click
            doc.pointer_down({x, 36, ui::PointerButton::Left});
            doc.pointer_up({x, 36, ui::PointerButton::Left});
            return field.caret();
        };
        JAGE_CHECK(click(selection.x + selection.width - 0.1f) == 22);
        JAGE_CHECK(click(selection.x + 0.1f) == 17);
        // either side of the middle of the drawn "d"
        field.set_selection(18, 17);
        paint();
        JAGE_CHECK(caret_quad(list, ui::Color::rgba(1, 0, 0, 0.35f).packed(), selection));
        const float middle = selection.x + selection.width / 2;
        JAGE_CHECK(click(middle - 0.2f) == 17);
        JAGE_CHECK(click(middle + 0.2f) == 18);
    }
}

JAGE_TEST(profile, style_layout_shaping_and_paint_record_zones) {
    jage::core::reset();
    auto fonts = load_fonts();
    ui::Painter painter(fonts);
    ui::Document doc;
    JAGE_CHECK(doc.load_markup("<UI><Label name=\"l\" text=\"Zones: style, layout, shaping and paint\" style=\"font-family: Roboto\"/></UI>"));
    doc.set_measure(painter.measure());
    doc.set_size(320, 240);
    JAGE_CHECK(doc.update());
    ui::DrawList list;
    painter.fonts().settle();  // a fixed clock settles before every paint
    painter.paint(doc, list);
    bool style = false, layout = false, shape = false, paint = false;
    const jage::core::Capture capture = jage::core::capture();
    for (const jage::core::Zone& z : capture.zones) {
        style = style || (z.name == "ui.style" && z.subsystem == "ui");
        layout = layout || (z.name == "ui.layout" && z.subsystem == "ui");
        shape = shape || (z.name == "text.shape" && z.subsystem == "text");
        paint = paint || (z.name == "ui.paint" && z.subsystem == "ui");
    }
    JAGE_CHECK(style && layout && shape && paint);
}

namespace {
// an image source that is a texture another owner keeps (a camera's render texture): a size, never pixels
struct ExternalImages final : ui::ImageProvider {
    bool resolve(std::string_view source, ui::TextureRef& out, ui::ImagePixels* pixels) override {
        if (source != "camera-view") return false;
        out = ui::TextureRef{0x5157, 8, 8};
        if (pixels != nullptr) { pixels->width = 8; pixels->height = 8; }
        return true;
    }
};
}  // namespace

// an Image of a GPU texture the canvas does not own draws that texture (the duel view of the coast game drew nothing before)
JAGE_TEST(render, an_image_of_an_external_texture_draws_it) {
    jage::rhi::DeviceDesc dd;
    dd.name = "ui-tests";
    std::unique_ptr<jage::rhi::Device> dev = jage::rhi::create_device(dd);
    if (!jage::test::require_graphics_device(dev != nullptr && dev->capabilities().backend != jage::rhi::Backend::Null, "UI rendering")) return;
    jage::rhi::TextureDesc td;
    td.width = 8;
    td.height = 8;
    td.format = jage::rhi::Format::RGBA8Unorm;
    td.usage = jage::rhi::TextureUsage::Sampled | jage::rhi::TextureUsage::Bindless | jage::rhi::TextureUsage::CopyDest;
    td.name = "external";
    std::vector<std::uint8_t> green(8 * 8 * 4, 0);
    for (std::size_t i = 0; i < green.size(); i += 4) { green[i + 1] = 255; green[i + 3] = 255; }
    const jage::rhi::TextureHandle external = dev->create_texture(td, green);
    ui::Painter painter(load_fonts());
    painter.set_image_provider(std::make_shared<ExternalImages>());
    ui::Document doc;
    JAGE_CHECK(doc.load_markup("<UI><Image src=\"camera-view\" style=\"width: 32px; height: 32px\"/></UI>"));
    std::vector<std::uint8_t> pixels;
    std::string error;
    const bool ok = ui::render_document_to_image(*dev, doc, painter, 32, 32, pixels, error, ui::Color::rgba(0, 0, 0, 1), [&](ui::CanvasRenderer& r) { r.set_external_image(0x5157, external); });
    JAGE_CHECK(ok && pixels.size() == 32u * 32u * 4u);
    if (ok && pixels.size() == 32u * 32u * 4u) JAGE_CHECK(pixels[(16 * 32 + 16) * 4 + 1] > 200 && pixels[(16 * 32 + 16) * 4] < 40);  // green, not the clear colour
    dev->destroy(external);
}

JAGE_TEST(render, a_painted_mask_keeps_its_linear_colour_on_the_canvas) {
    namespace r = jage::rhi;
    auto dev = jage::test::try_create_native_device("ui-painted-mask", true);
    if (!jage::test::require_graphics_device(dev, "UI rendering")) return;
    ui::Painter painter(load_fonts());
    painter.set_image_provider(std::make_shared<ExternalImages>());
    ui::Document doc;
    JAGE_CHECK(doc.load_markup(R"(<UI><Image src="camera-view" style="width: 8px; height: 8px"/></UI>)"));
    r::TextureDesc td;
    td.width = td.height = 8;
    td.format = r::Format::R8Unorm;
    td.premultiplied = true;
    td.usage = r::TextureUsage::Sampled | r::TextureUsage::Bindless | r::TextureUsage::CopyDest;
    td.upload_state = r::ResourceState::ShaderRead;
    const auto mask = dev->create_texture(td, std::vector<std::uint8_t>(64, 64));
    std::vector<std::uint8_t> pixels;
    std::string error;
    JAGE_CHECK(ui::render_document_to_image(*dev, doc, painter, 8, 8, pixels, error, ui::Color::rgba(0, 0, 0, 1),
                                            [&](ui::CanvasRenderer& canvas) { canvas.set_external_image(0x5157, mask); }));
    constexpr std::size_t center = (4 * 8 + 4) * 4;
    if (pixels.size() > center) std::printf("    painted R8 linear 64, display %u\n", static_cast<unsigned>(pixels[center]));
    JAGE_CHECK(pixels.size() == 8 * 8 * 4 && std::abs(pixels[center] - 137) <= 1 && pixels[center + 1] == 0 && pixels[center + 2] == 0 && pixels[center + 3] == 255);
    dev->destroy(mask);
}

namespace {
constexpr std::uint64_t kSettledKey = 0x5E77;
constexpr std::uint32_t kSettledSize = 2048;  // 16 MiB: a copy long enough that a read not ordered after it shows
struct SettledImages final : ui::ImageProvider {
    bool resolve(std::string_view source, ui::TextureRef& out, ui::ImagePixels* pixels) override {
        if (source != "settled") return false;
        out = ui::TextureRef{kSettledKey, kSettledSize, kSettledSize};
        if (pixels != nullptr) { pixels->width = kSettledSize; pixels->height = kSettledSize; }
        return true;
    }
};
}  // namespace

// An image settled in a list of its own (render_document_to_image) and drawn by the next submit shows its pixels on every repeat.
JAGE_TEST(render, a_settled_image_drawn_by_the_next_submit_shows_its_pixels_every_time) {
    namespace r = jage::rhi;
    std::unique_ptr<r::Device> dev = jage::test::create_native_device("ui-tests", true, "UI rendering");
    if (dev == nullptr) return;
    const std::uint64_t messages = r::validation_count_in_process().messages;
    ui::Painter painter(load_fonts());
    painter.set_image_provider(std::make_shared<SettledImages>());
    std::size_t shown = 0;
    for (std::size_t i = 0; i < kOrderRepeats; ++i) {
        const auto red = static_cast<std::uint8_t>(i % 2 == 0 ? 255 : 0), blue = static_cast<std::uint8_t>(i % 2 == 0 ? 0 : 255);
        std::vector<std::uint8_t> img(std::size_t{kSettledSize} * kSettledSize * 4, 255);
        for (std::size_t t = 0; t < img.size(); t += 4) { img[t] = red; img[t + 1] = 0; img[t + 2] = blue; }
        ui::Document doc;
        JAGE_CHECK(doc.load_markup("<UI><Image src=\"settled\" style=\"width: 32px; height: 32px\"/></UI>"));
        std::vector<std::uint8_t> pixels;
        std::string error;
        const bool ok = ui::render_document_to_image(*dev, doc, painter, 32, 32, pixels, error, ui::Color::rgba(0, 0, 0, 1), [&](ui::CanvasRenderer& c) { c.register_image(kSettledKey, kSettledSize, kSettledSize, img); });
        const std::size_t at = (16 * 32 + 16) * 4;
        if (ok && pixels.size() == 32u * 32u * 4u && (red != 0 ? pixels[at] > 200 && pixels[at + 2] < 40 : pixels[at + 2] > 200 && pixels[at] < 40)) ++shown;
    }
    dev->wait_idle();
    const std::uint64_t layer = r::validation_count_in_process().messages - messages;
    std::printf("    %s: the settled image shown %zu of %zu times; validation messages %llu\n", std::string(r::backend_name(dev->capabilities().backend)).c_str(), shown, kOrderRepeats,
                static_cast<unsigned long long>(layer));
    JAGE_CHECK(shown == kOrderRepeats && layer == 0);
}

// A rectangle copied into a texture at the head of a list and sampled by that list's draw shows the new texels on every repeat.
JAGE_TEST(render, a_rectangle_copied_and_sampled_in_one_frame_shows_the_copy_every_time) {
    namespace r = jage::rhi;
    std::unique_ptr<r::Device> dev = jage::test::create_native_device("ui-tests", true, "UI rendering");
    if (dev == nullptr) return;
    const std::uint64_t messages = r::validation_count_in_process().messages;
    constexpr std::uint32_t kTex = 16, kOut = 32;
    r::TextureDesc td;
    td.width = td.height = kTex;
    td.usage = r::TextureUsage::Sampled | r::TextureUsage::Bindless | r::TextureUsage::CopyDest;
    td.upload_state = r::ResourceState::ShaderRead;
    td.name = "rectangle-sampled";
    std::vector<std::uint8_t> green(std::size_t{kTex} * kTex * 4, 0);
    for (std::size_t i = 0; i < green.size(); i += 4) { green[i + 1] = 255; green[i + 3] = 255; }
    const r::TextureHandle external = dev->create_texture(td, green);
    ui::Painter painter(load_fonts());
    painter.set_image_provider(std::make_shared<ExternalImages>());
    ui::Document doc;
    JAGE_CHECK(doc.load_markup("<UI><Image src=\"camera-view\" style=\"width: 32px; height: 32px\"/></UI>"));
    doc.set_measure(painter.measure());
    doc.set_size(static_cast<float>(kOut), static_cast<float>(kOut));
    (void)doc.update();
    ui::DrawList list;
    painter.paint(doc, list);
    ui::CanvasRenderer canvas(*dev);
    canvas.register_fonts(painter.fonts());
    canvas.set_external_image(0x5157, external);
    r::FrameUploads uploads(*dev, 1u << 20);
    r::TextureDesc cd;
    cd.width = cd.height = kOut;
    cd.usage = r::TextureUsage::RenderTarget | r::TextureUsage::CopySource;
    cd.name = "rectangle-target";
    const r::TextureHandle color = dev->create_texture(cd);
    const std::uint32_t row = kOut * 4, pitch = r::texture_copy_pitch(row);
    r::BufferDesc rb;
    rb.size = std::uint64_t{pitch} * kOut;
    rb.memory = r::MemoryKind::Readback;
    rb.usage = r::BufferUsage::CopyDest;
    rb.name = "rectangle-readback";
    const r::BufferHandle readback = dev->create_buffer(rb);
    r::CommandList* cl = dev->create_command_list(r::QueueType::Graphics, "rectangle-sampled");
    r::ResourceState state = r::ResourceState::Common;
    std::size_t shown = 0, kept = 0;
    for (std::size_t i = 0; i < kOrderRepeats; ++i) {
        // the left half red or blue in turn, the right half stays green
        const auto red = static_cast<std::uint8_t>(i % 2 == 0 ? 255 : 0), blue = static_cast<std::uint8_t>(i % 2 == 0 ? 0 : 255);
        std::vector<std::uint8_t> rows(std::size_t{kTex / 2} * kTex * 4, 255);
        for (std::size_t t = 0; t < rows.size(); t += 4) { rows[t] = red; rows[t + 1] = 0; rows[t + 2] = blue; }
        (void)uploads.copy(external, r::TextureRegion{0, 0, 0, 0, 0, kTex / 2, kTex, 1}, std::move(rows), r::ResourceState::ShaderRead, r::ResourceState::ShaderRead);
        dev->begin_frame();
        canvas.begin_frame();
        cl->begin();
        (void)uploads.record(*cl, r::FrameUploads::Mode::Unbounded);
        const r::TextureBarrier to_rt[] = {{color, state, r::ResourceState::RenderTarget}};
        cl->barrier(to_rt, {});
        r::RenderPassDesc rp;
        rp.name = "rectangle";
        rp.color_count = 1;
        rp.colors[0].texture = color;
        cl->begin_render_pass(rp);
        canvas.render(list, *cl, kOut, kOut, kOut, kOut);
        cl->end_render_pass();
        const r::TextureBarrier to_copy[] = {{color, r::ResourceState::RenderTarget, r::ResourceState::CopySource}};
        cl->barrier(to_copy, {});
        cl->copy_texture_to_buffer(color, r::TextureRegion{}, readback, 0, pitch);
        cl->end();
        r::CommandList* lists[] = {cl};
        dev->wait(r::QueueType::Graphics, dev->submit(r::QueueType::Graphics, lists));
        state = r::ResourceState::CopySource;
        const auto* px = static_cast<const std::uint8_t*>(dev->map(readback));
        if (px != nullptr) {
            const std::uint8_t* left = px + std::size_t{kOut / 2} * pitch + std::size_t{kOut / 4} * 4;
            const std::uint8_t* right = px + std::size_t{kOut / 2} * pitch + std::size_t{3 * kOut / 4} * 4;
            if ((red != 0 ? left[0] > 200 && left[2] < 40 : left[2] > 200 && left[0] < 40) && left[1] < 40) ++shown;
            if (right[1] > 200 && right[0] < 40 && right[2] < 40) ++kept;
        }
        dev->unmap(readback);
        dev->end_frame();
    }
    dev->wait_idle();
    const std::uint64_t layer = r::validation_count_in_process().messages - messages;
    std::printf("    %s: the copied half shown in its own frame %zu of %zu times, the other half kept %zu times; gpu errors %llu, validation messages %llu\n",
                std::string(r::backend_name(dev->capabilities().backend)).c_str(), shown, kOrderRepeats, kept, static_cast<unsigned long long>(dev->gpu_errors()), static_cast<unsigned long long>(layer));
    JAGE_CHECK(shown == kOrderRepeats && kept == kOrderRepeats && dev->gpu_errors() == 0 && layer == 0);
    dev->destroy_command_list(cl);
    dev->destroy(readback);
    dev->destroy(color);
    dev->destroy(external);
}

// A rectangle copied in bands into a texture drawn in every frame between them: each band leaves it shader readable (the layers at 0
// are the assert on D3D12 and Vulkan), the rest is drawn unchanged every frame, the rectangle whole after its last band.
JAGE_TEST(render, a_texture_drawn_between_the_bands_of_a_rectangle_copy_stays_readable) {
    namespace r = jage::rhi;
    std::unique_ptr<r::Device> dev = jage::test::create_native_device("ui-tests", true, "UI rendering");
    if (dev == nullptr) return;
    const std::uint64_t messages = r::validation_count_in_process().messages;
    constexpr std::uint32_t kTex = 16, kOut = 32;
    r::TextureDesc td;
    td.width = td.height = kTex;
    td.usage = r::TextureUsage::Sampled | r::TextureUsage::Bindless | r::TextureUsage::CopyDest;
    td.upload_state = r::ResourceState::ShaderRead;
    td.name = "banded-page";
    std::vector<std::uint8_t> green(std::size_t{kTex} * kTex * 4, 0);
    for (std::size_t i = 0; i < green.size(); i += 4) { green[i + 1] = 255; green[i + 3] = 255; }
    const r::TextureHandle page = dev->create_texture(td, green);
    ui::Painter painter(load_fonts());
    painter.set_image_provider(std::make_shared<ExternalImages>());
    ui::Document doc;
    JAGE_CHECK(doc.load_markup("<UI><Image src=\"camera-view\" style=\"width: 32px; height: 32px\"/></UI>"));
    doc.set_measure(painter.measure());
    doc.set_size(static_cast<float>(kOut), static_cast<float>(kOut));
    (void)doc.update();
    ui::DrawList list;
    painter.paint(doc, list);
    ui::CanvasRenderer canvas(*dev);
    canvas.register_fonts(painter.fonts());
    canvas.set_external_image(0x5157, page);
    // two rows of the rectangle a frame: eight bands
    r::FrameUploads uploads(*dev, 2ull * (kTex / 2 * 4));  // the bound counts the rows' bytes
    std::vector<std::uint8_t> rows(std::size_t{kTex / 2} * kTex * 4, 255);
    for (std::size_t t = 0; t < rows.size(); t += 4) { rows[t + 1] = 0; rows[t + 2] = 0; }
    const r::FrameUploads::Ticket ticket = uploads.copy(page, r::TextureRegion{0, 0, 0, 0, 0, kTex / 2, kTex, 1}, std::move(rows), r::ResourceState::ShaderRead, r::ResourceState::ShaderRead);
    r::TextureDesc cd;
    cd.width = cd.height = kOut;
    cd.usage = r::TextureUsage::RenderTarget | r::TextureUsage::CopySource;
    cd.name = "banded-target";
    const r::TextureHandle color = dev->create_texture(cd);
    const std::uint32_t row = kOut * 4, pitch = r::texture_copy_pitch(row);
    r::BufferDesc rb;
    rb.size = std::uint64_t{pitch} * kOut;
    rb.memory = r::MemoryKind::Readback;
    rb.usage = r::BufferUsage::CopyDest;
    rb.name = "banded-readback";
    const r::BufferHandle readback = dev->create_buffer(rb);
    r::CommandList* cl = dev->create_command_list(r::QueueType::Graphics, "banded-draw");
    r::ResourceState state = r::ResourceState::Common;
    std::size_t frames = 0, kept = 0;
    bool whole = false;
    while (frames < 20 && !uploads.ready(ticket)) {
        dev->begin_frame();
        canvas.begin_frame();
        cl->begin();
        (void)uploads.record(*cl, r::FrameUploads::Mode::Bounded);
        const r::TextureBarrier to_rt[] = {{color, state, r::ResourceState::RenderTarget}};
        cl->barrier(to_rt, {});
        r::RenderPassDesc rp;
        rp.name = "banded-draw";
        rp.color_count = 1;
        rp.colors[0].texture = color;
        cl->begin_render_pass(rp);
        canvas.render(list, *cl, kOut, kOut, kOut, kOut);
        cl->end_render_pass();
        const r::TextureBarrier to_copy[] = {{color, r::ResourceState::RenderTarget, r::ResourceState::CopySource}};
        cl->barrier(to_copy, {});
        cl->copy_texture_to_buffer(color, r::TextureRegion{}, readback, 0, pitch);
        cl->end();
        r::CommandList* lists[] = {cl};
        dev->wait(r::QueueType::Graphics, dev->submit(r::QueueType::Graphics, lists));
        state = r::ResourceState::CopySource;
        ++frames;
        if (const auto* px = static_cast<const std::uint8_t*>(dev->map(readback)); px != nullptr) {
            const std::uint8_t* right = px + std::size_t{kOut / 2} * pitch + std::size_t{3 * kOut / 4} * 4;
            if (right[1] > 200 && right[0] < 40 && right[2] < 40) ++kept;
            const std::uint8_t* bottom_left = px + std::size_t{kOut - 2} * pitch + std::size_t{kOut / 4} * 4;
            whole = bottom_left[0] > 200 && bottom_left[1] < 40;
        }
        dev->unmap(readback);
        dev->end_frame();
    }
    dev->wait_idle();
    const std::uint64_t layer = r::validation_count_in_process().messages - messages;
    std::printf("    %s: the rectangle in %zu frames, drawn in each; the rest kept %zu times, the rectangle whole at the end %s; gpu errors %llu, validation messages %llu\n",
                std::string(r::backend_name(dev->capabilities().backend)).c_str(), frames, kept, whole ? "yes" : "no", static_cast<unsigned long long>(dev->gpu_errors()), static_cast<unsigned long long>(layer));
    JAGE_CHECK(frames == 8 && kept == frames && whole && dev->gpu_errors() == 0 && layer == 0);
    dev->destroy_command_list(cl);
    dev->destroy(readback);
    dev->destroy(color);
    dev->destroy(page);
}

namespace {
constexpr std::uint64_t kHaloKey = 0x4A10;
constexpr std::uint32_t kHaloW = 96, kHaloH = 40;
// translucent black, alpha 195 at the centre falling towards every edge, so a scaled slice shows in the profile
std::vector<std::uint8_t> halo_pixels() {
    std::vector<std::uint8_t> px(static_cast<std::size_t>(kHaloW) * kHaloH * 4, 0);
    for (std::uint32_t y = 0; y < kHaloH; ++y)
        for (std::uint32_t x = 0; x < kHaloW; ++x) {
            const int dy = std::abs(static_cast<int>(2 * y) - 39) / 2, dx = std::abs(static_cast<int>(2 * x) - 95) / 2;
            px[(static_cast<std::size_t>(y) * kHaloW + x) * 4 + 3] = static_cast<std::uint8_t>((195 - 6 * dy) * (255 - 2 * dx) / 255);
        }
    return px;
}
struct HaloImages final : ui::ImageProvider {
    bool resolve(std::string_view source, ui::TextureRef& out, ui::ImagePixels* pixels) override {
        if (source != "halo") return false;
        out = ui::TextureRef{kHaloKey, kHaloW, kHaloH};
        if (pixels != nullptr) { pixels->width = kHaloW; pixels->height = kHaloH; pixels->rgba = halo_pixels(); }
        return true;
    }
};
// a layout position on one axis of a sliced image to the image's texel position: near and far slices at k image pixels a layout pixel
float slice_texel(float p, float extent, float near, float far, float texels, float k) {
    if (p < near * k) return p / k;
    if (p > extent - far * k) return texels - (extent - p) / k;
    return near + (p - near * k) * (texels - near - far) / (extent - (near + far) * k);
}
// the alpha the halo image gives at texel position (tx, ty), bilinear with clamped edges
float halo_alpha(const std::vector<std::uint8_t>& img, float tx, float ty) {
    const float sx = std::clamp(tx - 0.5f, 0.0f, static_cast<float>(kHaloW - 1)), sy = std::clamp(ty - 0.5f, 0.0f, static_cast<float>(kHaloH - 1));
    const auto x0 = static_cast<std::uint32_t>(sx), y0 = static_cast<std::uint32_t>(sy);
    const std::uint32_t x1 = std::min(x0 + 1, kHaloW - 1), y1 = std::min(y0 + 1, kHaloH - 1);
    const float fx = sx - static_cast<float>(x0), fy = sy - static_cast<float>(y0);
    auto at = [&](std::uint32_t x, std::uint32_t y) { return static_cast<float>(img[(static_cast<std::size_t>(y) * kHaloW + x) * 4 + 3]); };
    return (at(x0, y0) * (1 - fx) + at(x1, y0) * fx) * (1 - fy) + (at(x0, y1) * (1 - fx) + at(x1, y1) * fx) * fy;
}
struct SlicedHalo { std::uint32_t canvas_w, canvas_h, left, top, width, height; int largest_alpha, largest_difference; std::vector<std::uint8_t> pixels; };
// the halo sliced top 18, right 22, bottom 18, left 22 on an element of `width` x `height` at (left, top), over a transparent clear
SlicedHalo draw_sliced_halo(jage::rhi::Device& dev, std::uint32_t canvas_w, std::uint32_t canvas_h, std::uint32_t left, std::uint32_t top, std::uint32_t width, std::uint32_t height) {
    SlicedHalo out{canvas_w, canvas_h, left, top, width, height, 0, 0, {}};
    ui::Painter painter(load_fonts());
    painter.set_image_provider(std::make_shared<HaloImages>());
    ui::Document doc;
    JAGE_CHECK(doc.load_markup("<UI><VisualElement style=\"margin-left: " + std::to_string(left) + "px; margin-top: " + std::to_string(top) + "px; width: " + std::to_string(width) + "px; height: " +
                               std::to_string(height) + "px; background-image: url('halo'); background-slice: 18 22 18 22\"/></UI>"));
    const std::vector<std::uint8_t> img = halo_pixels();
    std::string error;
    JAGE_CHECK(ui::render_document_to_image(dev, doc, painter, canvas_w, canvas_h, out.pixels, error, ui::Color::transparent(), [&](ui::CanvasRenderer& r) { r.register_image(kHaloKey, kHaloW, kHaloH, img); }));
    if (out.pixels.size() != static_cast<std::size_t>(canvas_w) * canvas_h * 4) { JAGE_CHECK(false); return out; }
    // the slices meet without overlap: each axis shrinks its own pair when opposite insets exceed the box, keeping the other axis whole
    const float w = static_cast<float>(width), h = static_cast<float>(height);
    const float kx = std::min(1.0f, w / 44.0f), ky = std::min(1.0f, h / 36.0f);
    for (std::uint32_t y = 0; y < canvas_h; ++y)
        for (std::uint32_t x = 0; x < canvas_w; ++x) {
            const int got = out.pixels[(static_cast<std::size_t>(y) * canvas_w + x) * 4 + 3];
            out.largest_alpha = std::max(out.largest_alpha, got);
            float want = 0;
            if (x >= left && x < left + width && y >= top && y < top + height) {
                const float px = static_cast<float>(x - left) + 0.5f, py = static_cast<float>(y - top) + 0.5f;
                want = halo_alpha(img, slice_texel(px, w, 22, 22, kHaloW, kx), slice_texel(py, h, 18, 18, kHaloH, ky));
            }
            out.largest_difference = std::max(out.largest_difference, std::abs(got - static_cast<int>(want + 0.5f)));
        }
    return out;
}
int halo_alpha_at(const SlicedHalo& s, std::uint32_t x, std::uint32_t y) { return s.pixels.empty() ? -1 : s.pixels[(static_cast<std::size_t>(y) * s.canvas_w + x) * 4 + 3]; }
}  // namespace

// A sliced image whose slices exceed its element: the slices shrink to meet, so a translucent image is covered once and keeps its profile
JAGE_TEST(render, sliced_image_slices_that_exceed_the_element_shrink_to_meet) {
    jage::rhi::DeviceDesc dd;
    dd.name = "ui-tests";
    std::unique_ptr<jage::rhi::Device> dev = jage::rhi::create_device(dd);
    if (!jage::test::require_graphics_device(dev != nullptr && dev->capabilities().backend != jage::rhi::Backend::Null, "UI rendering")) return;
    // 1. 26 px high for 18 + 18: the top and bottom slices meet at row 13
    const SlicedHalo tall = draw_sliced_halo(*dev, 128, 40, 4, 7, 120, 26);
    std::printf("    26 px high: largest alpha %d (image 195), largest difference %d, centre column rows 6 7 19 32 33: %d %d %d %d %d\n", tall.largest_alpha, tall.largest_difference, halo_alpha_at(tall, 64, 6),
                halo_alpha_at(tall, 64, 7), halo_alpha_at(tall, 64, 19), halo_alpha_at(tall, 64, 32), halo_alpha_at(tall, 64, 33));
    JAGE_CHECK(tall.largest_alpha <= 195 && tall.largest_difference <= 3);
    JAGE_CHECK(halo_alpha_at(tall, 64, 6) == 0 && halo_alpha_at(tall, 64, 7) > 0 && halo_alpha_at(tall, 64, 32) > 0 && halo_alpha_at(tall, 64, 33) == 0);
    // 2. 30 px wide for 22 + 22: the left and right slices meet at column 15
    const SlicedHalo narrow = draw_sliced_halo(*dev, 40, 48, 5, 4, 30, 40);
    std::printf("    30 px wide: largest alpha %d, largest difference %d, middle row columns 4 5 34 35: %d %d %d %d\n", narrow.largest_alpha, narrow.largest_difference, halo_alpha_at(narrow, 4, 24),
                halo_alpha_at(narrow, 5, 24), halo_alpha_at(narrow, 34, 24), halo_alpha_at(narrow, 35, 24));
    JAGE_CHECK(narrow.largest_alpha <= 195 && narrow.largest_difference <= 3);
    JAGE_CHECK(halo_alpha_at(narrow, 4, 24) == 0 && halo_alpha_at(narrow, 5, 24) > 0 && halo_alpha_at(narrow, 34, 24) > 0 && halo_alpha_at(narrow, 35, 24) == 0);
    // 3. 30 x 26, both pairs over: each axis shrinks by its own factor, so both pairs meet with no middle
    const SlicedHalo both = draw_sliced_halo(*dev, 40, 34, 5, 4, 30, 26);
    std::printf("    30 x 26: largest alpha %d, largest difference %d, row 17 columns 4 5 34 35: %d %d %d %d, column 20 rows 3 4 29 30: %d %d %d %d\n", both.largest_alpha, both.largest_difference,
                halo_alpha_at(both, 4, 17), halo_alpha_at(both, 5, 17), halo_alpha_at(both, 34, 17), halo_alpha_at(both, 35, 17), halo_alpha_at(both, 20, 3), halo_alpha_at(both, 20, 4), halo_alpha_at(both, 20, 29),
                halo_alpha_at(both, 20, 30));
    JAGE_CHECK(both.largest_alpha <= 195 && both.largest_difference <= 3);
    JAGE_CHECK(halo_alpha_at(both, 4, 17) == 0 && halo_alpha_at(both, 5, 17) > 0 && halo_alpha_at(both, 34, 17) > 0 && halo_alpha_at(both, 35, 17) == 0);
    JAGE_CHECK(halo_alpha_at(both, 20, 3) == 0 && halo_alpha_at(both, 20, 4) > 0 && halo_alpha_at(both, 20, 29) > 0 && halo_alpha_at(both, 20, 30) == 0);
    // 4. larger than its slices: drawn at full size as before
    const SlicedHalo large = draw_sliced_halo(*dev, 128, 68, 4, 4, 120, 60);
    const std::uint32_t at[6][2] = {{6, 6}, {14, 34}, {64, 13}, {64, 34}, {119, 58}, {64, 61}};
    const int before[6] = {60, 138, 135, 195, 73, 93};  // unscaled slices
    int moved = 0;
    std::printf("    120 x 60:");
    for (int i = 0; i < 6; ++i) {
        const int a = halo_alpha_at(large, at[i][0], at[i][1]);
        std::printf(" %d", a);
        moved = std::max(moved, std::abs(a - before[i]));
    }
    std::printf(", largest difference %d\n", large.largest_difference);
    JAGE_CHECK(moved <= 1 && large.largest_difference <= 3);
    dev->wait_idle();
}

namespace {
constexpr std::uint64_t kSquareKey = 0x511CE1;
constexpr std::uint32_t kSquareSize = 32;
struct SquareImages final : ui::ImageProvider {
    bool resolve(std::string_view source, ui::TextureRef& out, ui::ImagePixels*) override {
        if (source != "square") return false;
        out = ui::TextureRef{kSquareKey, kSquareSize, kSquareSize};
        return true;
    }
};
}  // namespace

// A sliced background image is cut to the element's rounded corners as a plain one is, and both as the element's fill.
JAGE_TEST(render, a_sliced_background_image_follows_the_border_radius_like_a_plain_one) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("ui-tests", false, "background image radius reference image");
    if (dev == nullptr) return;
    constexpr std::uint32_t W = 168, H = 80;
    std::vector<std::uint8_t> red(static_cast<std::size_t>(kSquareSize) * kSquareSize * 4);
    for (std::size_t i = 0; i < red.size(); i += 4) { red[i] = 220; red[i + 1] = 40; red[i + 2] = 40; red[i + 3] = 255; }
    ui::Painter painter(load_fonts());
    painter.set_image_provider(std::make_shared<SquareImages>());
    ui::Document doc;
    JAGE_CHECK(doc.load_markup(
        "<UI>"
        "<VisualElement style=\"position: absolute; left: 0; top: 0; width: 80px; height: 80px; border-radius: 20px; background-image: url('square')\"/>"
        "<VisualElement style=\"position: absolute; left: 88px; top: 0; width: 80px; height: 80px; border-radius: 20px; background-image: url('square'); background-slice: 10 10 10 10\"/>"
        "</UI>"));
    std::vector<std::uint8_t> px;
    std::string error;
    JAGE_CHECK(ui::render_document_to_image(*dev, doc, painter, W, H, px, error, ui::Color::rgba(0, 0, 1, 1), [&](ui::CanvasRenderer& r) { r.register_image(kSquareKey, kSquareSize, kSquareSize, red); }));
    if (px.size() != static_cast<std::size_t>(W) * H * 4) { JAGE_CHECK(false); return; }
    const auto at = [&](std::uint32_t x, std::uint32_t y) { const std::uint8_t* p = px.data() + (static_cast<std::size_t>(y) * W + x) * 4; return std::array<int, 3>{p[0], p[1], p[2]}; };
    const std::uint32_t corners[4][2] = {{2, 2}, {77, 2}, {77, 77}, {2, 77}};
    int cut = 0, differ = 0;
    for (const auto& c : corners)
        for (const std::uint32_t dx : {0u, 88u}) { const auto p = at(c[0] + dx, c[1]); if (p[0] < 10 && p[2] > 245) ++cut; }
    for (std::uint32_t y = 0; y < H; ++y)
        for (std::uint32_t x = 0; x < 80; ++x)
            for (int k = 0; k < 3; ++k) differ = std::max(differ, std::abs(at(x, y)[static_cast<std::size_t>(k)] - at(x + 88, y)[static_cast<std::size_t>(k)]));
    const auto inside = at(10, 10), sliced_inside = at(98, 10), middle = at(128, 40);
    std::printf("    corners cut %d of 8, inside %d %d %d and %d %d %d, middle %d %d %d, largest difference of the halves %d\n", cut, inside[0], inside[1], inside[2], sliced_inside[0], sliced_inside[1], sliced_inside[2],
                middle[0], middle[1], middle[2], differ);
    JAGE_CHECK(cut == 8 && differ <= 1);
    JAGE_CHECK(inside[0] > 200 && inside[2] < 50 && sliced_inside[0] > 200 && sliced_inside[2] < 50 && middle[0] > 200 && middle[2] < 50);
    const jage::rhi::Backend backend = dev->capabilities().backend;
    const std::string ref_file = reference_file("background-radius", backend, false);
    const std::string_view suffix = jage::rhi::reference_suffix(backend);
    const bool shared = !suffix.empty() && !ref_file.ends_with(std::string(suffix) + ".rgba");
    std::vector<std::uint8_t> ref;
    const jage::test::ReferenceLoad loaded = jage::test::load_reference(ref_file, px, ref, !shared);
    JAGE_CHECK(static_cast<bool>(loaded) || loaded.outcome == jage::test::ReferenceOutcome::Written);
    if (loaded) {
        const std::size_t diff = jage::rhi::compare_reference(px, ref, 2);
        if (diff != 0) { std::printf("    background-radius: %zu bytes differ\n", diff); jage::test::keep_actual(ref_file, px); }
        JAGE_CHECK(diff == 0);
    }
    dev->wait_idle();
}

namespace {
constexpr std::uint64_t kSheetKey = 0x5348454554;
// A sheet of two sprites side by side: "gem" all magenta, "panel" with a red border of 4 texels around green; the provider cuts them.
struct SheetImages final : ui::ImageProvider {
    static std::vector<std::uint8_t> pixels() {
        std::vector<std::uint8_t> px(32u * 16u * 4u);
        for (std::uint32_t y = 0; y < 16; ++y)
            for (std::uint32_t x = 0; x < 32; ++x) {
                const bool gem = x < 16, edge = x < 20 || x >= 28 || y < 4 || y >= 12;
                std::uint8_t* t = px.data() + (static_cast<std::size_t>(y) * 32 + x) * 4;
                t[0] = gem || edge ? 255 : 0; t[1] = gem || edge ? 0 : 255; t[2] = gem ? 255 : 0; t[3] = 255;
            }
        return px;
    }
    bool resolve(std::string_view source, ui::TextureRef& out, ui::ImagePixels* p) override {
        if (source != "sheet" && source != "sprite:ui/sheet.png#panel") return false;
        out = ui::TextureRef{kSheetKey, 32, 16};
        if (p != nullptr) { p->width = 32; p->height = 16; p->rgba = pixels(); }
        return true;
    }
    bool sprite(std::string_view source, ui::SpriteImage& out) override {
        if (source != "sprite:ui/sheet.png#panel") return false;
        out.texture = "sheet";
        out.x = 16; out.y = 0; out.width = 16; out.height = 16;
        out.border[0] = out.border[1] = out.border[2] = out.border[3] = 4;
        return true;
    }
};
}  // namespace

// A sprite of a sheet as a background (D329 section 8.6): only its rect draws, nine-sliced by its border, so the border keeps 4
// pixels at any size and no texel of the neighbouring sprite shows; a style's background-slice replaces the border, 0 switches it off.
JAGE_TEST(render, a_sprite_nine_slices_from_its_sheet) {
    jage::rhi::DeviceDesc dd;
    dd.name = "ui-tests";
    std::unique_ptr<jage::rhi::Device> dev = jage::rhi::create_device(dd);
    if (!jage::test::require_graphics_device(dev != nullptr && dev->capabilities().backend != jage::rhi::Backend::Null, "UI sprite images")) return;
    const auto draw = [&](std::string_view extra, std::vector<std::uint8_t>& out) {
        ui::Painter painter(load_fonts());
        painter.set_image_provider(std::make_shared<SheetImages>());
        ui::Document doc;
        JAGE_CHECK(doc.load_markup("<UI><VisualElement style=\"width: 64px; height: 48px; background-image: url('sprite:ui/sheet.png#panel')" + std::string(extra) + "\"/></UI>"));
        std::string error;
        const std::vector<std::uint8_t> sheet = SheetImages::pixels();
        JAGE_CHECK(ui::render_document_to_image(*dev, doc, painter, 64, 48, out, error, ui::Color::transparent(), [&](ui::CanvasRenderer& r) { r.register_image(kSheetKey, 32, 16, sheet); }));
        return out.size() == 64u * 48u * 4u;
    };
    const auto at = [](const std::vector<std::uint8_t>& px, std::uint32_t x, std::uint32_t y) { const std::uint8_t* p = px.data() + (static_cast<std::size_t>(y) * 64 + x) * 4; return std::array<int, 3>{p[0], p[1], p[2]}; };
    const auto red = [](std::array<int, 3> c) { return c[0] > 230 && c[1] < 25 && c[2] < 25; };
    const auto green = [](std::array<int, 3> c) { return c[1] > 230 && c[0] < 25 && c[2] < 25; };
    std::vector<std::uint8_t> px;
    if (!draw("", px)) { JAGE_CHECK(false); return; }
    int magenta = 0;
    for (std::uint32_t y = 0; y < 48; ++y)
        for (std::uint32_t x = 0; x < 64; ++x) { const auto c = at(px, x, y); if (c[0] > 64 && c[2] > 64) ++magenta; }
    const auto corner = at(px, 1, 1), edge = at(px, 3, 24), inside = at(px, 8, 24), centre = at(px, 32, 24), far = at(px, 62, 46), top = at(px, 32, 2);
    std::printf("    sliced: corner %d %d %d, edge at x 3 %d %d %d, x 8 %d %d %d, centre %d %d %d, far corner %d %d %d, top %d %d %d, magenta pixels %d\n", corner[0], corner[1], corner[2], edge[0], edge[1],
                edge[2], inside[0], inside[1], inside[2], centre[0], centre[1], centre[2], far[0], far[1], far[2], top[0], top[1], top[2], magenta);
    JAGE_CHECK(magenta == 0);
    JAGE_CHECK(red(corner) && red(edge) && red(far) && red(top));
    JAGE_CHECK(green(inside) && green(centre));
    // a style's slices replace the sprite's border: 1 texel drawn 1 pixel wide, so x 3 is the stretched centre's red now
    std::vector<std::uint8_t> styled;
    if (!draw("; background-slice: 1 1 1 1", styled)) { JAGE_CHECK(false); return; }
    const auto thin = at(styled, 3, 24), middle = at(styled, 32, 24);
    std::printf("    background-slice 1: x 3 %d %d %d, centre %d %d %d\n", thin[0], thin[1], thin[2], middle[0], middle[1], middle[2]);
    JAGE_CHECK(red(thin) && green(middle));
    // background-slice 0 switches the border off: the rect stretches whole, so x 8 (texel 2 of 16) is the border's red
    std::vector<std::uint8_t> plain;
    if (!draw("; background-slice: 0", plain)) { JAGE_CHECK(false); return; }
    const auto stretched = at(plain, 8, 24), mid = at(plain, 32, 24);
    std::printf("    background-slice 0: x 8 %d %d %d, centre %d %d %d\n", stretched[0], stretched[1], stretched[2], mid[0], mid[1], mid[2]);
    JAGE_CHECK(red(stretched) && green(mid));
    dev->wait_idle();
}

namespace {
constexpr std::uint64_t kArrowKey = 0x25C0;
struct ArrowImages final : ui::ImageProvider {
    jage::assets::Image image;
    bool resolve(std::string_view source, ui::TextureRef& out, ui::ImagePixels* pixels) override {
        if (source != "back-arrow.png" || image.width == 0) return false;
        out = ui::TextureRef{kArrowKey, image.width, image.height};
        if (pixels != nullptr) { pixels->width = image.width; pixels->height = image.height; pixels->rgba = image.pixels; }
        return true;
    }
};
// What a box of `side` pixels shows at its pixel (x, y), premultiplied: the file's texels under the pixel by area when the box
// is smaller than the file, the bilinear value at the pixel's centre when it is larger.
std::array<float, 4> expected_pixel(const jage::assets::Image& img, std::uint32_t side, std::uint32_t x, std::uint32_t y) {
    const float k = static_cast<float>(img.width) / static_cast<float>(side);
    const int n = static_cast<int>(img.width);
    auto texel = [&](int tx, int ty, std::size_t c) { return static_cast<float>(img.pixels[(static_cast<std::size_t>(std::clamp(ty, 0, n - 1)) * img.width + static_cast<std::size_t>(std::clamp(tx, 0, n - 1))) * 4 + c]); };
    std::array<float, 4> out{0, 0, 0, 0};
    if (k > 1) {
        const float x0 = static_cast<float>(x) * k, y0 = static_cast<float>(y) * k;
        for (int ty = static_cast<int>(y0); static_cast<float>(ty) < y0 + k; ++ty)
            for (int tx = static_cast<int>(x0); static_cast<float>(tx) < x0 + k; ++tx) {
                const float w = (std::min(x0 + k, static_cast<float>(tx + 1)) - std::max(x0, static_cast<float>(tx))) * (std::min(y0 + k, static_cast<float>(ty + 1)) - std::max(y0, static_cast<float>(ty)));
                const float a = texel(tx, ty, 3);
                for (std::size_t c = 0; c < 3; ++c) out[c] += w * texel(tx, ty, c) * a / 255.0f;
                out[3] += w * a;
            }
        for (float& v : out) v /= k * k;
        return out;
    }
    const float u = (static_cast<float>(x) + 0.5f) * k - 0.5f, v = (static_cast<float>(y) + 0.5f) * k - 0.5f;
    const int tx = static_cast<int>(std::floor(u)), ty = static_cast<int>(std::floor(v));
    const float fx = u - static_cast<float>(tx), fy = v - static_cast<float>(ty);
    for (std::size_t c = 0; c < 4; ++c)
        out[c] = (texel(tx, ty, c) * (1 - fx) + texel(tx + 1, ty, c) * fx) * (1 - fy) + (texel(tx, ty + 1, c) * (1 - fx) + texel(tx + 1, ty + 1, c) * fx) * fy;
    for (std::size_t c = 0; c < 3; ++c) out[c] *= out[3] / 255.0f;
    return out;
}
}  // namespace

// The tablet game's back arrow (256 x 256, its dark outline three texels in) scale-to-fit at panel scale 1.5 in a 256 and a 32 box:
// both show every texel of the file, the small one (5.3 texels a pixel) through the image's mips.
JAGE_TEST(render, a_picture_scaled_to_fit_keeps_its_outermost_texels_at_panel_scale_one_and_a_half) {
    if (!jage::test::require_native_backend("UI picture edges")) return;
    jage::rhi::DeviceDesc dd;
    dd.name = "ui-tests";
    std::unique_ptr<jage::rhi::Device> dev = jage::rhi::create_device(dd);
    JAGE_CHECK(dev != nullptr);
    if (dev == nullptr) return;
    auto images = std::make_shared<ArrowImages>();
    JAGE_CHECK(jage::assets::load_image_rgba8(fixture("pictures/back-arrow.png"), images->image, "ui-tests"));
    const jage::assets::Image& img = images->image;
    if (img.width != 256 || img.height != 256) { JAGE_CHECK(false); return; }
    ui::Painter painter(std::make_shared<ui::FontSet>());
    painter.set_image_provider(images);
    ui::Document doc;
    JAGE_CHECK(doc.load_markup("<UI><VisualElement style=\"flex-direction: row; align-items: flex-start\">"
                               "<VisualElement style=\"width: 256px; height: 256px; background-image: url('back-arrow.png'); background-scale: scale-to-fit\"/>"
                               "<VisualElement style=\"margin-left: 8px; width: 32px; height: 32px; background-image: url('back-arrow.png'); background-scale: scale-to-fit\"/>"
                               "</VisualElement></UI>"));
    constexpr std::uint32_t kWidth = 444, kHeight = 384;
    std::vector<std::uint8_t> pixels;
    std::string error;
    JAGE_CHECK(ui::render_document_to_image(*dev, doc, painter, kWidth, kHeight, pixels, error, ui::Color::transparent(), [&](ui::CanvasRenderer& r) { r.register_image(kArrowKey, img.width, img.height, img.pixels); }, 1.5f));
    if (pixels.size() != static_cast<std::size_t>(kWidth) * kHeight * 4) { std::printf("    %s\n", error.c_str()); JAGE_CHECK(false); return; }
    struct Box { std::uint32_t left, side; };
    for (const Box box : {Box{0, 384}, Box{396, 48}}) {
        int off = 0, worst = 0;
        for (std::uint32_t y = 0; y < box.side; ++y)
            for (std::uint32_t x = 0; x < box.side; ++x) {
                const std::array<float, 4> want = expected_pixel(img, box.side, x, y);
                const std::uint8_t* got = pixels.data() + (static_cast<std::size_t>(y) * kWidth + box.left + x) * 4;
                int d = 0;
                for (std::size_t c = 0; c < 4; ++c) d = std::max(d, static_cast<int>(std::lround(std::fabs(static_cast<float>(got[c]) - want[c]))));
                worst = std::max(worst, d);
                off += d > 64 ? 1 : 0;
            }
        std::printf("    %u px box: %d pixels more than 64 levels from the file's texels under them, largest difference %d\n", box.side, off, worst);
        JAGE_CHECK(off == 0);
    }
    if (dev->capabilities().backend == jage::rhi::Backend::Metal) {
        const std::string ref_file = reference_file("picture-edges", jage::rhi::Backend::Metal, false);
        std::vector<std::uint8_t> ref;
        if (const jage::test::ReferenceLoad loaded = jage::test::load_reference(ref_file, pixels, ref, true); loaded) {
            const std::size_t diff = jage::rhi::compare_reference(pixels, ref, 2);
            if (diff != 0) { std::printf("    picture-edges: %zu bytes differ\n", diff); jage::test::keep_actual(ref_file, pixels); }
            JAGE_CHECK(diff == 0);
        } else JAGE_CHECK(loaded.outcome == jage::test::ReferenceOutcome::Written);
    }
    dev->wait_idle();
}

// Bug: the distance field's ramp was half a layout pixel wider than its own rate, so text grew softer with the panel scale (2.05 px
// edges at scale 1.5). An "l" drawn at eight sub-pixel offsets samples its edge: about 0.9 px.
JAGE_TEST(render, a_text_stems_edge_ramps_over_one_target_pixel_at_every_panel_scale) {
    if (!jage::test::require_native_backend("UI text edges")) return;
    jage::rhi::DeviceDesc dd;
    dd.name = "ui-tests";
    std::unique_ptr<jage::rhi::Device> dev = jage::rhi::create_device(dd);
    JAGE_CHECK(dev != nullptr);
    if (dev == nullptr) return;
    ui::Painter painter(load_fonts());
    constexpr int kPhases = 8;
    for (const float scale : {1.0f, 1.5f, 2.0f}) {
        const auto side = static_cast<std::uint32_t>(std::lround(64 * scale));
        std::vector<std::pair<float, float>> rising, falling;  // (target pixel less the phase's shift, ink)
        float first_mid = -1, last_mid = -1;
        for (int k = 0; k < kPhases; ++k) {
            const float shift = static_cast<float>(k) / kPhases;  // target pixels
            ui::Document doc;
            JAGE_CHECK(doc.load_markup("<UI><Label text=\"l\" style=\"font-family: Roboto; font-size: 48px; color: #000000; padding: 0; margin: 0; position: absolute; left: " + std::to_string(20 + shift / scale) + "px; top: 4px\"/></UI>"));
            std::vector<std::uint8_t> pixels;
            std::string error;
            JAGE_CHECK(ui::render_document_to_image(*dev, doc, painter, side, side, pixels, error, ui::Color::rgba(1, 1, 1, 1), nullptr, scale));
            if (pixels.size() != static_cast<std::size_t>(side) * side * 4) { std::printf("    %s\n", error.c_str()); JAGE_CHECK(false); return; }
            const std::size_t row = side / 2;
            std::vector<float> ink(side);
            for (std::uint32_t x = 0; x < side; ++x) ink[x] = (255.0f - static_cast<float>(pixels[(row * side + x) * 4])) / 255.0f;
            std::uint32_t in = 0;
            while (in < side && ink[in] < 0.5f) ++in;
            std::uint32_t out = in;
            while (out < side && ink[out] >= 0.5f) ++out;
            if (in == 0 || in >= side || out >= side) { JAGE_CHECK(false); return; }
            const float mid = static_cast<float>(in) - 1 + (0.5f - ink[in - 1]) / (ink[in] - ink[in - 1]) - shift;
            if (k == 0) first_mid = mid;
            last_mid = mid;
            for (std::uint32_t x = in - 3; x <= in + 2; ++x) rising.emplace_back(static_cast<float>(x) - shift, ink[x]);
            for (std::uint32_t x = out - 3; x <= out + 2; ++x) falling.emplace_back(static_cast<float>(x) - shift, 1.0f - ink[x]);
        }
        // the 10 and 90 % crossings of the profile all phases sample, in target pixels
        const auto ramp = [](std::vector<std::pair<float, float>> s) {
            std::sort(s.begin(), s.end());
            const auto at = [&](float level) {
                for (std::size_t i = 0; i + 1 < s.size(); ++i) if (s[i].second < level && s[i + 1].second >= level) return s[i].first + (level - s[i].second) / (s[i + 1].second - s[i].second) * (s[i + 1].first - s[i].first);
                return 1e9f;
            };
            return at(0.9f) - at(0.1f);
        };
        const float left = ramp(rising), right = ramp(falling);
        std::printf("    scale %.1f: edge 10 to 90 %% %.2f px left, %.2f px right; the 50 %% crossing moves %.2f px less its shift over the phases\n", static_cast<double>(scale), static_cast<double>(left), static_cast<double>(right), static_cast<double>(last_mid - first_mid));
        JAGE_CHECK(std::fabs(last_mid - first_mid) < 0.25f && left >= 0.75f && right >= 0.75f && left <= 1.0f && right <= 1.0f);
    }
    dev->wait_idle();
}

// Bug: a ramp taken from the field's own gradient collapsed on a stroke's centre line, where the two pixels of a quad read the same
// distance, so thin stems drew as a step: the two stems of one "H" took 1.4 and 2.0 px of ink side by side. They match within 0.1 px.
JAGE_TEST(render, the_two_stems_of_a_letter_take_the_same_ink_at_body_sizes) {
    if (!jage::test::require_native_backend("UI text stems")) return;
    jage::rhi::DeviceDesc dd;
    dd.name = "ui-tests";
    std::unique_ptr<jage::rhi::Device> dev = jage::rhi::create_device(dd);
    JAGE_CHECK(dev != nullptr);
    if (dev == nullptr) return;
    ui::Painter painter(load_fonts());
    constexpr std::uint32_t kSide = 48;
    float worst = 0;
    for (int size = 12; size <= 22; ++size) {
        ui::Document doc;
        JAGE_CHECK(doc.load_markup("<UI><Label text=\"H\" style=\"font-family: Roboto; font-size: " + std::to_string(size) + "px; color: #000000; padding: 0; margin: 0; position: absolute; left: 10.3px; top: 4px\"/></UI>"));
        std::vector<std::uint8_t> pixels;
        std::string error;
        JAGE_CHECK(ui::render_document_to_image(*dev, doc, painter, kSide, kSide, pixels, error, ui::Color::rgba(1, 1, 1, 1)));
        if (pixels.size() != std::size_t{kSide} * kSide * 4) { std::printf("    %s\n", error.c_str()); JAGE_CHECK(false); return; }
        const auto ink = [&](std::uint32_t x, std::uint32_t y) { return (255.0f - static_cast<float>(pixels[(std::size_t{y} * kSide + x) * 4])) / 255.0f; };
        std::uint32_t top = kSide, bottom = 0;
        for (std::uint32_t y = 0; y < kSide; ++y) for (std::uint32_t x = 0; x < kSide; ++x) if (ink(x, y) > 0.5f) { top = std::min(top, y); bottom = std::max(bottom, y); }
        if (top >= bottom) { JAGE_CHECK(false); return; }
        const std::uint32_t row = top + (bottom - top) / 5;  // above the bar
        float stems[2] = {0, 0};
        int stem = -1;
        bool inside = false;
        for (std::uint32_t x = 0; x < kSide; ++x) {
            const float v = ink(x, row);
            if (v > 0.02f && !inside) { inside = true; ++stem; }
            if (v <= 0.02f) inside = false;
            if (inside && stem >= 0 && stem < 2) stems[stem] += v;
        }
        const float diff = std::fabs(stems[0] - stems[1]);
        worst = std::max(worst, diff);
        std::printf("    %d px: stems %.2f and %.2f px of ink\n", size, static_cast<double>(stems[0]), static_cast<double>(stems[1]));
        JAGE_CHECK(stem == 1 && diff <= 0.1f);
    }
    std::printf("    largest difference %.2f px\n", static_cast<double>(worst));
    dev->wait_idle();
}

// Bug: system and default faces rasterised at 32 px/em (radius 4) magnified 2.6x to 3.5x on 56 pt titles at panel scale 1.5 and 2, rounding corners.
JAGE_TEST(render, default_and_system_faces_rasterise_at_forty_eight_px_with_sharp_title_corners) {
    if (!jage::test::require_native_backend("UI title corners")) return;
    jage::rhi::DeviceDesc dd;
    dd.name = "ui-tests";
    std::unique_ptr<jage::rhi::Device> dev = jage::rhi::create_device(dd);
    JAGE_CHECK(dev != nullptr);
    if (dev == nullptr) return;
    auto fonts = std::make_shared<ui::FontSet>();
    std::string error;
    JAGE_CHECK(ui::load_default_fonts(*fonts, error));
    for (std::size_t i = 0; i < fonts->count(); ++i) {
        const ui::FontFace& f = fonts->face(i);
        JAGE_CHECK(f.atlas.pixel_size == ui::kDefaultFaceSdfSize && f.atlas.radius == ui::kDefaultFaceSdfRadius);
    }
    const bool has_system = ui::add_system_font(*fonts);
    if (has_system) {
        const std::size_t sys = fonts->find_family(ui::kSystemFamily);
        JAGE_CHECK(sys != static_cast<std::size_t>(-1));
        if (sys != static_cast<std::size_t>(-1)) {
            JAGE_CHECK(fonts->face(sys).atlas.pixel_size == ui::kDefaultFaceSdfSize && fonts->face(sys).atlas.radius == ui::kDefaultFaceSdfRadius);
            const std::size_t sb = fonts->bold_of(sys);
            if (sb != static_cast<std::size_t>(-1)) JAGE_CHECK(fonts->face(sb).atlas.pixel_size == ui::kDefaultFaceSdfSize && fonts->face(sb).atlas.radius == ui::kDefaultFaceSdfRadius);
        }
    }
    const std::string font_dir = ui::engine_font_directory();
    const std::size_t ctrl_reg = fonts->add_file("NotoSans32", p::join(font_dir, "NotoSans-Regular.ttf"), 32.0f);
    const std::size_t ctrl_bold = fonts->add_file("NotoSans32", p::join(font_dir, "NotoSans-Bold.ttf"), 32.0f);
    fonts->set_bold_face(ctrl_reg, ctrl_bold);
    const std::string roboto = std::string(JAGE_UI_FIXTURES) + "/../../../assets/tests/fixtures/font/Roboto-Regular.ttf";
    (void)fonts->add_file("Roboto32", roboto, 32.0f);
    (void)fonts->add_file("Roboto48", roboto, ui::kDefaultFaceSdfSize);
    const auto measure_h_corner = [&](ui::Painter& painter, const std::string& css, float scale, float& radius_px) -> bool {
        const auto side = static_cast<std::uint32_t>(std::lround(96.0f * scale));
        ui::Document doc;
        if (!doc.load_markup("<UI><Label text=\"H\" style=\"" + css + "; font-size: 56px; color: #000000; padding: 0; margin: 0; position: absolute; left: 12px; top: 8px\"/></UI>")) return false;
        std::vector<std::uint8_t> pixels;
        std::string err;
        if (!ui::render_document_to_image(*dev, doc, painter, side, side, pixels, err, ui::Color::rgba(1, 1, 1, 1), nullptr, scale)) return false;
        if (pixels.size() != std::size_t{side} * side * 4) return false;
        const auto ink_at = [&](int x, int y) -> float {
            if (x < 0 || y < 0 || x >= static_cast<int>(side) || y >= static_cast<int>(side)) return 0.0f;
            return (255.0f - static_cast<float>(pixels[(std::size_t{static_cast<std::uint32_t>(y)} * side + static_cast<std::uint32_t>(x)) * 4])) / 255.0f;
        };
        const auto ink_f = [&](float fx, float fy) -> float {
            const int x0 = static_cast<int>(std::floor(fx)), y0 = static_cast<int>(std::floor(fy));
            const float tx = fx - static_cast<float>(x0), ty = fy - static_cast<float>(y0);
            const float a = ink_at(x0, y0) * (1.0f - tx) + ink_at(x0 + 1, y0) * tx;
            const float b = ink_at(x0, y0 + 1) * (1.0f - tx) + ink_at(x0 + 1, y0 + 1) * tx;
            return a * (1.0f - ty) + b * ty;
        };
        int x0 = static_cast<int>(side), x1 = 0, y0 = static_cast<int>(side), y1 = 0;
        for (int y = 0; y < static_cast<int>(side); ++y)
            for (int x = 0; x < static_cast<int>(side); ++x)
                if (ink_at(x, y) > 0.5f) { x0 = std::min(x0, x); x1 = std::max(x1, x); y0 = std::min(y0, y); y1 = std::max(y1, y); }
        if (x1 <= x0 + 8 || y1 <= y0 + 16) return false;
        const int row_top = y0 + (y1 - y0) / 5;
        const int row_bot = y1 - (y1 - y0) / 5;
        const auto edge_x = [&](int row, int start, int step) -> float {
            for (int x = start; x > 0 && x + 1 < static_cast<int>(side); x += step) {
                const float a = ink_at(x, row), b = ink_at(x + step, row);
                if (a < 0.5f && b >= 0.5f) return static_cast<float>(x) + static_cast<float>(step) * (0.5f - a) / (b - a);
            }
            return -1.0f;
        };
        const auto edge_y = [&](float col, int start, int step) -> float {
            for (int y = start; y > 0 && y + 1 < static_cast<int>(side); y += step) {
                const float a = ink_f(col, static_cast<float>(y)), b = ink_f(col, static_cast<float>(y + step));
                if (a < 0.5f && b >= 0.5f) return static_cast<float>(y) + static_cast<float>(step) * (0.5f - a) / (b - a);
            }
            return -1.0f;
        };
        const float lx_out = edge_x(row_top, std::max(1, x0 - 3), 1);
        float lx_in = -1.0f;
        for (int x = static_cast<int>(std::ceil(lx_out)) + 1; x < x1; ++x) {
            const float a = ink_at(x, row_top), b = ink_at(x + 1, row_top);
            if (a >= 0.5f && b < 0.5f) { lx_in = static_cast<float>(x) + (a - 0.5f) / (a - b); break; }
        }
        const float rx_out = edge_x(row_top, std::min(static_cast<int>(side) - 2, x1 + 3), -1);
        float rx_in = -1.0f;
        for (int x = static_cast<int>(std::floor(rx_out)) - 1; x > x0; --x) {
            const float a = ink_at(x, row_top), b = ink_at(x - 1, row_top);
            if (a >= 0.5f && b < 0.5f) { rx_in = static_cast<float>(x) - (a - 0.5f) / (a - b); break; }
        }
        if (lx_out < 0 || lx_in < 0 || rx_out < 0 || rx_in < 0) return false;
        const float l_mid = 0.5f * (lx_out + lx_in), r_mid = 0.5f * (rx_out + rx_in);
        const float ly_top = edge_y(l_mid, std::max(1, y0 - 3), 1);
        const float ly_bot = edge_y(l_mid, std::min(static_cast<int>(side) - 2, y1 + 3), -1);
        const float ry_top = edge_y(r_mid, std::max(1, y0 - 3), 1);
        const float ry_bot = edge_y(r_mid, std::min(static_cast<int>(side) - 2, y1 + 3), -1);
        const float lx_bot_out = edge_x(row_bot, std::max(1, x0 - 3), 1);
        const float rx_bot_out = edge_x(row_bot, std::min(static_cast<int>(side) - 2, x1 + 3), -1);
        if (ly_top < 0 || ly_bot < 0 || ry_top < 0 || ry_bot < 0 || lx_bot_out < 0 || rx_bot_out < 0) return false;
        constexpr float kInvSqrt2 = 0.70710678f;
        constexpr float kSqrt2Plus1 = 2.41421356f;
        struct Corner { float cx, cy, sx, sy; };
        const Corner corners[4] = {{lx_out, ly_top, 1.0f, 1.0f}, {rx_out, ry_top, -1.0f, 1.0f},
                                   {lx_bot_out, ly_bot, 1.0f, -1.0f}, {rx_bot_out, ry_bot, -1.0f, -1.0f}};
        float sum_r = 0.0f;
        for (const Corner& c : corners) {
            float prev = ink_f(c.cx, c.cy), t50 = 0.0f;
            bool found = prev >= 0.5f;
            for (int s = 1; !found && s <= 240; ++s) {
                const float t = static_cast<float>(s) * 0.05f;
                const float v = ink_f(c.cx + c.sx * t * kInvSqrt2, c.cy + c.sy * t * kInvSqrt2);
                if (v >= 0.5f) { t50 = t - 0.05f + 0.05f * (0.5f - prev) / (v - prev); found = true; }
                prev = v;
            }
            if (!found) return false;
            sum_r += t50 * kSqrt2Plus1;
        }
        radius_px = sum_r * 0.25f;
        return true;
    };
    ui::Painter painter(fonts);
    for (const float scale : {1.5f, 2.0f}) {
        float r_reg = 0, r_bold = 0, r_reg32 = 0, r_bold32 = 0;
        float rob_reg = 0, rob_bold = 0, rob_reg32 = 0, rob_bold32 = 0;
        JAGE_CHECK(measure_h_corner(painter, "font-family: NotoSans", scale, r_reg));
        JAGE_CHECK(measure_h_corner(painter, "font-family: NotoSans; font-weight: 700", scale, r_bold));
        JAGE_CHECK(measure_h_corner(painter, "font-family: NotoSans32", scale, r_reg32));
        JAGE_CHECK(measure_h_corner(painter, "font-family: NotoSans32; font-weight: 700", scale, r_bold32));
        JAGE_CHECK(measure_h_corner(painter, "font-family: Roboto48", scale, rob_reg));
        JAGE_CHECK(measure_h_corner(painter, "font-family: Roboto48; font-weight: 700", scale, rob_bold));
        JAGE_CHECK(measure_h_corner(painter, "font-family: Roboto32", scale, rob_reg32));
        JAGE_CHECK(measure_h_corner(painter, "font-family: Roboto32; font-weight: 700", scale, rob_bold32));
        std::printf("    NotoSans scale %.1f: regular R=%.2f px (32 px/em %.2f), bold R=%.2f px (32 px/em %.2f)\n",
                    static_cast<double>(scale), static_cast<double>(r_reg), static_cast<double>(r_reg32),
                    static_cast<double>(r_bold), static_cast<double>(r_bold32));
        std::printf("    Roboto   scale %.1f: regular R=%.2f px (32 px/em %.2f), synth bold R=%.2f px (32 px/em %.2f)\n",
                    static_cast<double>(scale), static_cast<double>(rob_reg), static_cast<double>(rob_reg32),
                    static_cast<double>(rob_bold), static_cast<double>(rob_bold32));
        const float max_reg = scale < 1.75f ? 1.85f : 2.35f;
        const float max_bold = scale < 1.75f ? 2.00f : 2.55f;
        JAGE_CHECK(r_reg <= max_reg && r_bold <= max_bold);
        JAGE_CHECK(r_reg < r_reg32 - 0.20f && r_bold < r_bold32 - 0.20f);
        JAGE_CHECK(rob_reg < rob_reg32 - 0.20f && rob_bold < rob_bold32 - 0.20f);
        if (has_system) {
            float sr = 0, sbr = 0;
            if (measure_h_corner(painter, "font-family: system", scale, sr) &&
                measure_h_corner(painter, "font-family: system; font-weight: 700", scale, sbr)) {
                std::printf("    system   scale %.1f: regular R=%.2f px, bold R=%.2f px\n",
                            static_cast<double>(scale), static_cast<double>(sr), static_cast<double>(sbr));
            }
        }
    }
    dev->wait_idle();
}

namespace {
namespace rhi = jage::rhi;
constexpr std::uint32_t kPanelW = 64, kPanelH = 32;
constexpr std::uint64_t kSolidKey = 0x1A7E, kTargetKey = 0x7A26;
// a translucent RGBA8 image ("solid") and the linear target drawn back as an image ("panel-target")
struct PanelImages final : ui::ImageProvider {
    bool resolve(std::string_view source, ui::TextureRef& out, ui::ImagePixels* pixels) override {
        if (source == "panel-target") { out = ui::TextureRef{kTargetKey, kPanelW, kPanelH}; if (pixels != nullptr) { pixels->width = kPanelW; pixels->height = kPanelH; } return true; }
        if (source != "solid") return false;
        out = ui::TextureRef{kSolidKey, 8, 8};
        if (pixels != nullptr) { pixels->width = 8; pixels->height = 8; pixels->rgba = solid(); }
        return true;
    }
    static std::vector<std::uint8_t> solid() {
        std::vector<std::uint8_t> px(8 * 8 * 4);
        for (std::size_t i = 0; i < px.size(); i += 4) { px[i] = 200; px[i + 1] = 100; px[i + 2] = 50; px[i + 3] = 160; }
        return px;
    }
};
// the panel's content: a half-transparent fill, a translucent image and a text, over the wood colour or over nothing
std::string panel_markup(bool wood) {
    return std::string("<UI><VisualElement style=\"width: 64px; height: 32px; flex-direction: row") + (wood ? "; background-color: rgb(70, 58, 50)" : "") +
           "\"><VisualElement style=\"width: 16px; height: 32px; background-color: rgba(230, 200, 40, 0.5)\"/><Image src=\"solid\" style=\"width: 16px; height: 32px\"/>"
           "<Label text=\"Mw\" style=\"width: 24px; height: 32px; font-size: 26px; color: rgb(250, 240, 220)\"/></VisualElement></UI>";
}
float half_to_float(std::uint16_t h) {
    const std::uint32_t sign = (h >> 15) & 1u, exponent = (h >> 10) & 31u, mantissa = h & 1023u;
    float v = exponent == 0 ? std::ldexp(static_cast<float>(mantissa), -24) : std::ldexp(static_cast<float>(mantissa | 1024u), static_cast<int>(exponent) - 25);
    return sign != 0 ? -v : v;
}
float srgb_to_linear(float c) { return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f); }
// the readback of a render texture (jage render --camera): linear to sRGB, rounded to 8 bits
std::uint8_t encode(float linear) {
    const float c = linear <= 0.0031308f ? 12.92f * linear : 1.055f * std::pow(linear, 1.0f / 2.4f) - 0.055f;
    return static_cast<std::uint8_t>(std::clamp(c, 0.0f, 1.0f) * 255.0f + 0.5f);
}
struct LinearTarget {
    rhi::Device& dev;
    rhi::TextureHandle texture;
    std::uint32_t w, h;
    explicit LinearTarget(rhi::Device& d, std::uint32_t width = kPanelW, std::uint32_t height = kPanelH) : dev(d), w(width), h(height) {
        rhi::TextureDesc td;
        td.width = width; td.height = height;
        td.format = rhi::Format::RGBA16Float;
        td.usage = rhi::TextureUsage::RenderTarget | rhi::TextureUsage::Sampled | rhi::TextureUsage::Bindless | rhi::TextureUsage::CopySource | rhi::TextureUsage::CopyDest;
        td.name = "ui-test-linear";
        td.premultiplied = true;  // as a render texture
        texture = dev.create_texture(td);
    }
    ~LinearTarget() { dev.destroy(texture); }
    LinearTarget(const LinearTarget&) = delete;
    LinearTarget& operator=(const LinearTarget&) = delete;
    // records into one submitted list; `body` gets the target in ShaderRead and leaves it so
    template <class F> void record(F&& body, const float* fill = nullptr) {
        dev.begin_frame();
        rhi::CommandList* cl = dev.create_command_list(rhi::QueueType::Graphics, "ui-test-linear");
        cl->begin();
        if (fill != nullptr) {
            const rhi::TextureBarrier to_rt[] = {{texture, state, rhi::ResourceState::RenderTarget}};
            cl->barrier(to_rt, {});
            rhi::RenderPassDesc rp;
            rp.name = "ui-test-fill";
            rp.color_count = 1;
            rp.colors[0].texture = texture;
            rp.colors[0].load = rhi::LoadOp::Clear;
            for (int i = 0; i < 4; ++i) rp.colors[0].clear[i] = fill[i];
            cl->begin_render_pass(rp);
            cl->end_render_pass();
            const rhi::TextureBarrier back[] = {{texture, rhi::ResourceState::RenderTarget, rhi::ResourceState::ShaderRead}};
            cl->barrier(back, {});
        } else if (state != rhi::ResourceState::ShaderRead) {
            const rhi::TextureBarrier to_read[] = {{texture, state, rhi::ResourceState::ShaderRead}};
            cl->barrier(to_read, {});
        }
        state = rhi::ResourceState::ShaderRead;
        body(*cl);
        cl->end();
        rhi::CommandList* lists[] = {cl};
        dev.wait(rhi::QueueType::Graphics, dev.submit(rhi::QueueType::Graphics, lists));
        dev.end_frame();
        dev.destroy_command_list(cl);
    }
    // the stored linear colour, RGBA floats
    std::vector<float> read() {
        rhi::BufferDesc rb;
        const std::uint32_t row = w * 8, pitch = rhi::texture_copy_pitch(row);
        rb.size = static_cast<std::uint64_t>(pitch) * h;
        rb.memory = rhi::MemoryKind::Readback;
        rb.usage = rhi::BufferUsage::CopyDest;
        rb.name = "ui-test-readback";
        const rhi::BufferHandle readback = dev.create_buffer(rb);
        record([&](rhi::CommandList& cl) {
            const rhi::TextureBarrier to_copy[] = {{texture, rhi::ResourceState::ShaderRead, rhi::ResourceState::CopySource}};
            cl.barrier(to_copy, {});
            cl.copy_texture_to_buffer(texture, rhi::TextureRegion{}, readback, 0, pitch);
            const rhi::TextureBarrier back[] = {{texture, rhi::ResourceState::CopySource, rhi::ResourceState::ShaderRead}};
            cl.barrier(back, {});
        });
        std::vector<float> out(static_cast<std::size_t>(w) * h * 4);
        if (const auto* p = static_cast<const std::uint8_t*>(dev.map(readback)); p != nullptr) {
            for (std::uint32_t y = 0; y < h; ++y)
                for (std::uint32_t x = 0; x < w * 4; ++x) {
                    std::uint16_t bits = 0;
                    std::memcpy(&bits, p + static_cast<std::size_t>(y) * pitch + x * 2u, 2);
                    out[static_cast<std::size_t>(y) * w * 4 + x] = half_to_float(bits);
                }
        }
        dev.unmap(readback);
        dev.destroy(readback);
        return out;
    }
    rhi::ResourceState state = rhi::ResourceState::Common;
};
// the largest channel difference over every pixel, and where
int largest_difference(const std::vector<std::uint8_t>& a, const std::vector<std::uint8_t>& b, std::size_t& at) {
    int worst = 0;
    at = 0;
    for (std::size_t i = 0; i < a.size() && i < b.size(); ++i) {
        if ((i & 3) == 3) continue;
        const int d = std::abs(static_cast<int>(a[i]) - static_cast<int>(b[i]));
        if (d > worst) { worst = d; at = i / 4; }
    }
    return worst;
}
std::vector<std::uint8_t> encoded(const std::vector<float>& linear) {
    std::vector<std::uint8_t> out(linear.size());
    for (std::size_t i = 0; i < linear.size(); ++i) out[i] = (i & 3) == 3 ? static_cast<std::uint8_t>(std::clamp(linear[i], 0.0f, 1.0f) * 255.0f + 0.5f) : encode(linear[i]);
    return out;
}
}  // namespace

// A panel drawn into a render texture (linear RGBA16Float) reads back, and composites, as it draws on the screen: one encoding, the same blend
JAGE_TEST(render, a_panel_in_a_linear_render_texture_matches_the_screen) {
    rhi::DeviceDesc dd;
    dd.name = "ui-tests";
    std::unique_ptr<rhi::Device> dev = rhi::create_device(dd);
    if (!jage::test::require_graphics_device(dev != nullptr && dev->capabilities().backend != rhi::Backend::Null, "UI rendering")) return;
    {
        auto images = std::make_shared<PanelImages>();
        ui::Painter painter(load_fonts());
        painter.set_image_provider(images);
        const std::vector<std::uint8_t> solid = PanelImages::solid();
        const ui::UploadHook upload = [&](ui::CanvasRenderer& r) { r.register_image(kSolidKey, 8, 8, solid); };
        std::string error;
        // the screen's path: the whole panel over the wood, in display encoding
        ui::Document screen_doc;
        JAGE_CHECK(screen_doc.load_markup(panel_markup(true)));
        std::vector<std::uint8_t> screen;
        JAGE_CHECK(ui::render_document_to_image(*dev, screen_doc, painter, kPanelW, kPanelH, screen, error, ui::Color::rgba(0, 0, 0, 1), upload));
        JAGE_CHECK(screen.size() == static_cast<std::size_t>(kPanelW) * kPanelH * 4);
        if (screen.size() != static_cast<std::size_t>(kPanelW) * kPanelH * 4) return;
        const std::size_t wood = (4 * kPanelW + 60) * 4;  // above the label's capitals
        JAGE_CHECK(screen[wood] == 70 && screen[wood + 1] == 58 && screen[wood + 2] == 50);  // the direct path stores the style's bytes
        ui::CanvasRenderer canvas(*dev, rhi::Format::RGBA16Float);
        JAGE_CHECK(canvas.valid());
        canvas.register_fonts(painter.fonts());
        canvas.register_image(kSolidKey, 8, 8, solid);
        auto draw = [&](bool wood_bg, LinearTarget& target, const ui::Color* clear, const float* fill) {
            ui::Document doc;
            JAGE_CHECK(doc.load_markup(panel_markup(wood_bg)));
            doc.set_measure(painter.measure());
            doc.set_size(static_cast<float>(kPanelW), static_cast<float>(kPanelH));
            (void)doc.update();
            ui::DrawList list;
            painter.paint(doc, list);
            canvas.sync_fonts();
            canvas.begin_frame();
            bool ok = false;
            target.record([&](rhi::CommandList& cl) { ok = canvas.render_linear(list, cl, target.texture, rhi::ResourceState::ShaderRead, kPanelW, kPanelH, clear); }, fill);
            JAGE_CHECK(ok);
        };
        std::size_t at = 0;
        // 1. the whole panel with an opaque clear: the stored colour is the wood decoded once, the readback the screen's bytes
        {
            LinearTarget target(*dev);
            const ui::Color black = ui::Color::rgba(0, 0, 0, 1);
            draw(true, target, &black, nullptr);
            const std::vector<float> stored = target.read();
            const std::vector<std::uint8_t> back = encoded(stored);
            const std::size_t w = (4 * kPanelW + 60) * 4;  // above the label's capitals
            std::printf("    wood: stored %.4f %.4f %.4f, read back %d %d %d\n", static_cast<double>(stored[w]), static_cast<double>(stored[w + 1]), static_cast<double>(stored[w + 2]), back[w], back[w + 1], back[w + 2]);
            JAGE_CHECK(std::abs(stored[w] - srgb_to_linear(70 / 255.0f)) < 1e-3f && std::abs(stored[w + 1] - srgb_to_linear(58 / 255.0f)) < 1e-3f && std::abs(stored[w + 2] - srgb_to_linear(50 / 255.0f)) < 1e-3f);
            const int worst = largest_difference(back, screen, at);
            std::printf("    opaque clear: largest difference %d at %zu,%zu\n", worst, at % kPanelW, at / kPanelW);
            JAGE_CHECK(worst <= 1);
        }
        // 2. over what the target holds (no clear): the wood the target was filled with, linear
        {
            LinearTarget target(*dev);
            const float fill[4] = {srgb_to_linear(70 / 255.0f), srgb_to_linear(58 / 255.0f), srgb_to_linear(50 / 255.0f), 1};
            draw(false, target, nullptr, fill);
            const int worst = largest_difference(encoded(target.read()), screen, at);
            std::printf("    over the target's colour: largest difference %d at %zu,%zu\n", worst, at % kPanelW, at / kPanelW);
            JAGE_CHECK(worst <= 1);
        }
        // 3. over a transparent clear, then drawn as an image of a screen panel over the wood: premultiplied, encoded once at sampling
        {
            LinearTarget target(*dev);
            const ui::Color none = ui::Color::transparent();
            draw(false, target, &none, nullptr);
            const std::vector<float> stored = target.read();
            const std::size_t fill_px = (16 * kPanelW + 8) * 4;
            std::printf("    half-transparent fill: stored %.4f %.4f %.4f alpha %.4f\n", static_cast<double>(stored[fill_px]), static_cast<double>(stored[fill_px + 1]), static_cast<double>(stored[fill_px + 2]), static_cast<double>(stored[fill_px + 3]));
            JAGE_CHECK(std::abs(stored[fill_px] - srgb_to_linear(230 / 255.0f) * stored[fill_px + 3]) < 2e-3f && std::abs(stored[fill_px + 3] - 0.5f) < 3e-3f);  // the fill's linear colour times its alpha
            ui::Document over;
            JAGE_CHECK(over.load_markup("<UI><VisualElement style=\"width: 64px; height: 32px; background-color: rgb(70, 58, 50)\"><Image src=\"panel-target\" style=\"width: 64px; height: 32px\"/></VisualElement></UI>"));
            std::vector<std::uint8_t> composited;
            JAGE_CHECK(ui::render_document_to_image(*dev, over, painter, kPanelW, kPanelH, composited, error, ui::Color::rgba(0, 0, 0, 1), [&](ui::CanvasRenderer& r) { r.set_external_image(kTargetKey, target.texture); }));
            const int worst = largest_difference(composited, screen, at);
            std::printf("    composited as an image: largest difference %d at %zu,%zu\n", worst, at % kPanelW, at / kPanelW);
            JAGE_CHECK(worst <= 1);
        }
        // 4. the clear colour means what it means on the screen: grey 0.5 reads back as the screen's 128
        {
            LinearTarget target(*dev);
            const ui::Color grey = ui::Color::rgba(0.5f, 0.5f, 0.5f, 1);
            ui::Document empty;
            JAGE_CHECK(empty.load_markup("<UI/>"));
            std::vector<std::uint8_t> on_screen;
            JAGE_CHECK(ui::render_document_to_image(*dev, empty, painter, kPanelW, kPanelH, on_screen, error, grey));
            draw(false, target, &grey, nullptr);
            const std::vector<std::uint8_t> back = encoded(target.read());
            const std::size_t free_px = (2 * kPanelW + 62) * 4;  // right of the panel's content
            std::printf("    clear grey 0.5: render texture %d, screen %d\n", back[free_px], on_screen.empty() ? -1 : on_screen[free_px]);
            bool same = on_screen.size() == back.size();
            for (std::size_t c = 0; same && c < 3; ++c) same = std::abs(static_cast<int>(back[free_px + c]) - static_cast<int>(on_screen[free_px + c])) <= 1;  // 0.5 sits on a rounding edge
            JAGE_CHECK(same);
        }
    }
    dev->wait_idle();
}

// Panels on textures of two sizes keep one scratch target per size, made once; a size no panel draws at for a few frames is released
JAGE_TEST(render, linear_targets_of_two_sizes_keep_one_scratch_each) {
    rhi::DeviceDesc dd;
    dd.name = "ui-tests";
    std::unique_ptr<rhi::Device> dev = rhi::create_device(dd);
    if (!jage::test::require_graphics_device(dev != nullptr && dev->capabilities().backend != rhi::Backend::Null, "UI rendering")) return;
    {
        ui::CanvasRenderer canvas(*dev, rhi::Format::RGBA16Float);
        LinearTarget big(*dev), small(*dev, kPanelW / 2, kPanelH / 2);
        ui::DrawList list;
        list.rect(ui::Rect{0, 0, 8, 8}, ui::Color::rgba(1, 0, 0, 1));
        const ui::Color none = ui::Color::transparent();
        std::size_t most = 0;
        for (int frame = 0; frame < 4; ++frame) {
            canvas.begin_frame();
            for (LinearTarget* t : {&big, &small, &big}) t->record([&](rhi::CommandList& cl) { (void)canvas.render_linear(list, cl, t->texture, rhi::ResourceState::ShaderRead, 8, 8, frame == 3 ? nullptr : &none); });
            most = std::max(most, canvas.pooled_textures());
        }
        std::printf("    pooled: at most %zu, %zu after the last frame\n", most, canvas.pooled_textures());
        JAGE_CHECK(most == 4 && canvas.pooled_textures() == 4);  // two scratches, and the two copies of the last frame
        for (int frame = 0; frame < 5; ++frame) {
            canvas.begin_frame();
            big.record([&](rhi::CommandList& cl) { (void)canvas.render_linear(list, cl, big.texture, rhi::ResourceState::ShaderRead, 8, 8, &none); });
        }
        JAGE_CHECK(canvas.pooled_textures() == 1);
    }
    dev->wait_idle();
}

// The panel's render texture sampled at half and at double its size, bilinear, matches the screen's panel filtered the same way:
// premultiplied texels filter without a dark rim where the panel meets its transparent clear
JAGE_TEST(render, a_panel_render_texture_scaled_filters_without_a_dark_rim) {
    rhi::DeviceDesc dd;
    dd.name = "ui-tests";
    std::unique_ptr<rhi::Device> dev = rhi::create_device(dd);
    if (!jage::test::require_graphics_device(dev != nullptr && dev->capabilities().backend != rhi::Backend::Null, "UI rendering")) return;
    {
        auto images = std::make_shared<PanelImages>();
        ui::Painter painter(load_fonts());
        painter.set_image_provider(images);
        std::string error;
        // an opaque and a half-transparent fill 15 px wide: their right edges fall between the texels a half-size sample mixes
        const std::string markup = "<UI><VisualElement style=\"width: 64px; height: 32px; flex-direction: row\"><VisualElement style=\"width: 15px; height: 32px; background-color: rgb(230, 200, 40)\"/>"
                                   "<VisualElement style=\"width: 17px; height: 32px\"/><VisualElement style=\"width: 15px; height: 32px; background-color: rgba(40, 120, 230, 0.5)\"/></VisualElement></UI>";
        // the screen's panel over a transparent clear: premultiplied display-encoded bytes
        ui::Document screen_doc;
        JAGE_CHECK(screen_doc.load_markup(markup));
        std::vector<std::uint8_t> panel;
        JAGE_CHECK(ui::render_document_to_image(*dev, screen_doc, painter, kPanelW, kPanelH, panel, error, ui::Color::transparent()));
        ui::CanvasRenderer canvas(*dev, rhi::Format::RGBA16Float);
        canvas.register_fonts(painter.fonts());
        LinearTarget target(*dev);
        {
            ui::Document doc;
            JAGE_CHECK(doc.load_markup(markup));
            doc.set_measure(painter.measure());
            doc.set_size(static_cast<float>(kPanelW), static_cast<float>(kPanelH));
            (void)doc.update();
            ui::DrawList list;
            painter.paint(doc, list);
            canvas.begin_frame();
            const ui::Color none = ui::Color::transparent();
            bool ok = false;
            target.record([&](rhi::CommandList& cl) { ok = canvas.render_linear(list, cl, target.texture, rhi::ResourceState::ShaderRead, kPanelW, kPanelH, &none); });
            JAGE_CHECK(ok);
        }
        const float wood[3] = {70, 58, 50};
        for (const std::uint32_t w : {kPanelW / 2, kPanelW * 2}) {
            const std::uint32_t h = w / 2;
            ui::Document over;
            JAGE_CHECK(over.load_markup("<UI><VisualElement style=\"width: " + std::to_string(w) + "px; height: " + std::to_string(h) + "px; background-color: rgb(70, 58, 50)\"><Image src=\"panel-target\" style=\"width: " +
                                        std::to_string(w) + "px; height: " + std::to_string(h) + "px\"/></VisualElement></UI>"));
            std::vector<std::uint8_t> drawn;
            JAGE_CHECK(ui::render_document_to_image(*dev, over, painter, w, h, drawn, error, ui::Color::rgba(0, 0, 0, 1), [&](ui::CanvasRenderer& r) { r.set_external_image(kTargetKey, target.texture); }));
            if (drawn.size() != static_cast<std::size_t>(w) * h * 4 || panel.size() != static_cast<std::size_t>(kPanelW) * kPanelH * 4) { JAGE_CHECK(false); continue; }
            // the screen's panel filtered the same way (bilinear, premultiplied), laid over the wood in display encoding
            const std::uint32_t y = h / 2;
            const float sy = (static_cast<float>(y) + 0.5f) * static_cast<float>(kPanelH) / static_cast<float>(h) - 0.5f;
            const auto row = static_cast<std::uint32_t>(std::clamp(sy, 0.0f, static_cast<float>(kPanelH - 1)));
            int worst = 0;
            std::uint32_t worst_x = 0;
            for (std::uint32_t x = 0; x < w; ++x) {
                const float sx = std::clamp((static_cast<float>(x) + 0.5f) * static_cast<float>(kPanelW) / static_cast<float>(w) - 0.5f, 0.0f, static_cast<float>(kPanelW - 1));
                const auto x0 = static_cast<std::uint32_t>(sx);
                const std::uint32_t x1 = std::min(x0 + 1, kPanelW - 1);
                const float t = sx - static_cast<float>(x0);
                float f[4];
                for (int c = 0; c < 4; ++c) f[c] = (static_cast<float>(panel[(row * kPanelW + x0) * 4 + static_cast<std::uint32_t>(c)]) * (1 - t) + static_cast<float>(panel[(row * kPanelW + x1) * 4 + static_cast<std::uint32_t>(c)]) * t) / 255.0f;
                for (int c = 0; c < 3; ++c) {
                    const float want = (f[c] + wood[c] / 255.0f * (1 - f[3])) * 255.0f;
                    const int d = std::abs(static_cast<int>(drawn[(y * w + x) * 4 + static_cast<std::uint32_t>(c)]) - static_cast<int>(std::lround(want)));
                    if (d > worst) { worst = d; worst_x = x; }
                }
            }
            const std::uint32_t edge = w < kPanelW ? 7 : 29;  // the opaque fill's right edge: texels 14 and 15 mixed
            const std::size_t e = (static_cast<std::size_t>(y) * w + edge) * 4;
            std::printf("    %u px wide: edge texel %u reads %d %d %d, largest difference %d at x %u\n", w, edge, drawn[e], drawn[e + 1], drawn[e + 2], worst, worst_x);
            JAGE_CHECK(worst <= 2);
        }
    }
    dev->wait_idle();
}

namespace {
constexpr std::uint64_t kCameraKey = 0xCA3E, kInnerKey = 0x1AE2;
// a camera's render texture and an inner panel's render texture, 16 x 32 each
struct NestedImages final : ui::ImageProvider {
    bool resolve(std::string_view source, ui::TextureRef& out, ui::ImagePixels* pixels) override {
        if (source != "nested-camera" && source != "nested-inner") return false;
        out = ui::TextureRef{source == "nested-camera" ? kCameraKey : kInnerKey, 16, 32};
        if (pixels != nullptr) { pixels->width = 16; pixels->height = 32; }
        return true;
    }
};
}  // namespace

// A render texture drawn as an image inside a panel that goes to a render texture: a camera's colour decoded once, a panel's alpha applied once
JAGE_TEST(render, a_render_texture_inside_a_panel_drawn_into_a_render_texture_keeps_its_colour) {
    rhi::DeviceDesc dd;
    dd.name = "ui-tests";
    std::unique_ptr<rhi::Device> dev = rhi::create_device(dd);
    if (!jage::test::require_graphics_device(dev != nullptr && dev->capabilities().backend != rhi::Backend::Null, "UI rendering")) return;
    {
        ui::Painter painter(load_fonts());
        painter.set_image_provider(std::make_shared<NestedImages>());
        ui::CanvasRenderer canvas(*dev, rhi::Format::RGBA16Float);
        JAGE_CHECK(canvas.valid());
        canvas.register_fonts(painter.fonts());
        auto draw = [&](const std::string& markup, LinearTarget& target, const ui::Color& clear) {
            ui::Document doc;
            JAGE_CHECK(doc.load_markup(markup));
            doc.set_measure(painter.measure());
            doc.set_size(static_cast<float>(target.w), static_cast<float>(target.h));
            (void)doc.update();
            ui::DrawList list;
            painter.paint(doc, list);
            canvas.sync_fonts();
            canvas.begin_frame();
            bool ok = false;
            target.record([&](rhi::CommandList& cl) { ok = canvas.render_linear(list, cl, target.texture, rhi::ResourceState::ShaderRead, target.w, target.h, &clear); });
            JAGE_CHECK(ok);
        };
        LinearTarget camera(*dev, 16, 32), inner(*dev, 16, 32), hud(*dev, 48, 32);
        const float lit[4] = {srgb_to_linear(200 / 255.0f), srgb_to_linear(100 / 255.0f), srgb_to_linear(50 / 255.0f), 1};
        camera.record([](rhi::CommandList&) {}, lit);
        draw("<UI><VisualElement style=\"width: 16px; height: 32px; background-color: rgba(230, 200, 40, 0.5)\"/></UI>", inner, ui::Color::transparent());
        const std::vector<float> b = inner.read();
        std::printf("    inner panel: stored %.4f %.4f %.4f alpha %.4f\n", static_cast<double>(b[0]), static_cast<double>(b[1]), static_cast<double>(b[2]), static_cast<double>(b[3]));
        const float a8 = 128 / 255.0f;  // the style's alpha 0.5 in 8 bits
        JAGE_CHECK(std::abs(b[0] - srgb_to_linear(230 / 255.0f) * a8) < 2e-3f && std::abs(b[1] - srgb_to_linear(200 / 255.0f) * a8) < 2e-3f && std::abs(b[2] - srgb_to_linear(40 / 255.0f) * a8) < 2e-3f &&
                   std::abs(b[3] - a8) < 2e-3f);
        canvas.set_external_image(kCameraKey, camera.texture);
        canvas.set_external_image(kInnerKey, inner.texture);
        const std::string hud_markup = "<UI><VisualElement style=\"width: 48px; height: 32px; flex-direction: row\"><Image src=\"nested-camera\" style=\"width: 16px; height: 32px\"/>"
                                       "<Image src=\"nested-inner\" style=\"width: 16px; height: 32px\"/><VisualElement style=\"width: 16px; height: 32px\"/></VisualElement></UI>";
        // the largest channel difference over one 16 px cell, rgb straight (divided by alpha) when `straight`
        auto worst_in_cell = [](const std::vector<float>& stored, std::uint32_t cell, const int (&want)[3], bool straight) {
            int worst = 0;
            for (std::uint32_t y = 0; y < 32; ++y)
                for (std::uint32_t x = cell * 16; x < cell * 16 + 16; ++x) {
                    const std::size_t i = (static_cast<std::size_t>(y) * 48 + x) * 4;
                    for (std::size_t c = 0; c < 3; ++c) {
                        const float v = straight ? (stored[i + 3] > 0 ? stored[i + c] / stored[i + 3] : 0.0f) : stored[i + c];
                        worst = std::max(worst, std::abs(static_cast<int>(encode(v)) - want[c]));
                    }
                }
            return worst;
        };
        auto alpha_range = [](const std::vector<float>& stored, std::uint32_t cell, float& lo, float& hi) {
            lo = 2;
            hi = -1;
            for (std::uint32_t y = 0; y < 32; ++y)
                for (std::uint32_t x = cell * 16; x < cell * 16 + 16; ++x) {
                    const float a = stored[(static_cast<std::size_t>(y) * 48 + x) * 4 + 3];
                    lo = std::min(lo, a);
                    hi = std::max(hi, a);
                }
        };
        const std::size_t centre[3] = {(16 * 48 + 8) * 4, (16 * 48 + 24) * 4, (16 * 48 + 40) * 4};
        // 1. over the wood: the camera's colour, the screen's half-transparent blend, the wood
        {
            draw(hud_markup, hud, ui::Color::rgba(70 / 255.0f, 58 / 255.0f, 50 / 255.0f, 1));
            const std::vector<float> stored = hud.read();
            const std::vector<std::uint8_t> back = encoded(stored);
            std::printf("    over the wood: camera %d %d %d, inner %d %d %d, empty %d %d %d\n", back[centre[0]], back[centre[0] + 1], back[centre[0] + 2], back[centre[1]], back[centre[1] + 1],
                        back[centre[1] + 2], back[centre[2]], back[centre[2] + 1], back[centre[2] + 2]);
            const int camera_want[3] = {200, 100, 50}, inner_want[3] = {150, 129, 45}, wood_want[3] = {70, 58, 50};
            const int worst[3] = {worst_in_cell(stored, 0, camera_want, false), worst_in_cell(stored, 1, inner_want, false), worst_in_cell(stored, 2, wood_want, false)};
            std::printf("    over the wood: largest difference %d %d %d\n", worst[0], worst[1], worst[2]);
            JAGE_CHECK(worst[0] <= 1 && worst[1] <= 1 && worst[2] <= 1);
            for (std::uint32_t cell = 0; cell < 3; ++cell) {
                float lo = 0, hi = 0;
                alpha_range(stored, cell, lo, hi);
                JAGE_CHECK(std::abs(lo - 1.0f) < 1e-3f && std::abs(hi - 1.0f) < 1e-3f);
            }
        }
        // 2. over a transparent clear: the camera opaque, the inner panel straight with its own alpha, nothing in the empty cell
        {
            draw(hud_markup, hud, ui::Color::transparent());
            const std::vector<float> stored = hud.read();
            const std::size_t c1 = centre[1];
            std::printf("    over nothing: inner stored alpha %.4f, straight %d %d %d\n", static_cast<double>(stored[c1 + 3]), encode(stored[c1] / stored[c1 + 3]), encode(stored[c1 + 1] / stored[c1 + 3]),
                        encode(stored[c1 + 2] / stored[c1 + 3]));
            const int camera_want[3] = {200, 100, 50}, inner_want[3] = {230, 200, 40};
            const int worst[2] = {worst_in_cell(stored, 0, camera_want, false), worst_in_cell(stored, 1, inner_want, true)};
            std::printf("    over nothing: largest difference %d %d\n", worst[0], worst[1]);
            JAGE_CHECK(worst[0] <= 1 && worst[1] <= 1);
            float lo = 0, hi = 0;
            alpha_range(stored, 0, lo, hi);
            JAGE_CHECK(std::abs(lo - 1.0f) < 1e-3f && std::abs(hi - 1.0f) < 1e-3f);
            alpha_range(stored, 1, lo, hi);
            JAGE_CHECK(std::abs(lo - a8) < 2e-3f && std::abs(hi - a8) < 2e-3f);
            bool empty = true;
            for (std::uint32_t y = 0; y < 32; ++y)
                for (std::uint32_t x = 32; x < 48; ++x)
                    for (std::size_t c = 0; c < 4; ++c) empty = empty && stored[(static_cast<std::size_t>(y) * 48 + x) * 4 + c] == 0.0f;
            JAGE_CHECK(empty);
        }
    }
    dev->wait_idle();
}

// A corner of unequal widths (left 2 px, bottom 10 px, radius 20) with a half-transparent left side: the bottom owns its half of
// the joint and the left side blends once
JAGE_TEST(render, a_corner_of_unequal_widths_keeps_each_side_on_its_half_and_blends_a_translucent_side_once) {
    jage::rhi::DeviceDesc dd;
    dd.name = "ui-tests";
    std::unique_ptr<jage::rhi::Device> dev = jage::rhi::create_device(dd);
    if (!jage::test::require_graphics_device(dev != nullptr && dev->capabilities().backend != jage::rhi::Backend::Null, "UI rendering")) return;
    {
        ui::Painter painter(load_fonts());
        ui::Document doc;
        JAGE_CHECK(doc.load_markup("<UI><VisualElement style=\"position: absolute; left: 8px; top: 4px; width: 80px; height: 40px; border-radius: 20px; border-width: 2px 2px 10px 2px; "
                                   "border-top-color: rgb(40, 60, 200); border-right-color: rgb(40, 60, 200); border-bottom-color: rgb(200, 40, 30); border-left-color: rgba(60, 200, 90, 0.5)\"/></UI>"));
        std::vector<std::uint8_t> px;
        std::string error;
        constexpr std::uint32_t W = 96, H = 48;
        JAGE_CHECK(ui::render_document_to_image(*dev, doc, painter, W, H, px, error, ui::Color::rgba(0, 0, 0, 1)));
        if (px.size() != static_cast<std::size_t>(W) * H * 4) { JAGE_CHECK(false); return; }
        auto near_to = [&](int x, int y, int r, int g, int b, int within) {
            const std::size_t i = (static_cast<std::size_t>(y) * W + static_cast<std::size_t>(x)) * 4;
            std::printf("    (%d, %d): %d %d %d, want %d %d %d\n", x, y, px[i], px[i + 1], px[i + 2], r, g, b);
            return std::abs(px[i] - r) <= within && std::abs(px[i + 1] - g) <= within && std::abs(px[i + 2] - b) <= within;
        };
        for (const auto& [x, y] : {std::pair<int, int>{13, 35}, {14, 35}, {14, 36}, {15, 35}}) JAGE_CHECK(near_to(x, y, 200, 40, 30, 2));  // the joint's bottom half
        JAGE_CHECK(near_to(9, 24, 30, 100, 45, 6));  // the left side once over the black: twice is 45 150 67
    }
    dev->wait_idle();
}

// Per-side border widths and colours with a radius: a plate's 1 px gold rim on top and the sides and its 3 px dark foot (the coast game's .tp-nav)
JAGE_TEST(render, a_rounded_border_draws_each_side_at_its_width_and_colour) {
    jage::rhi::DeviceDesc dd;
    dd.name = "ui-tests";
    std::unique_ptr<jage::rhi::Device> dev = jage::rhi::create_device(dd);
    if (!jage::test::require_graphics_device(dev != nullptr && dev->capabilities().backend != jage::rhi::Backend::Null, "UI rendering")) return;
    {
        ui::Painter painter(load_fonts());
        ui::Document doc;
        const std::string plate = "position: absolute; width: 32px; height: 20px; background-color: rgb(84, 56, 30); border-radius: 6px; ";
        JAGE_CHECK(doc.load_markup("<UI>"
                                   "<VisualElement style=\"" + plate + "left: 4px; top: 4px; border-width: 1px 1px 3px 1px; border-top-color: rgb(222, 178, 64); border-right-color: rgb(222, 178, 64); border-bottom-color: rgb(16, 9, 5); border-left-color: rgb(222, 178, 64)\"/>"
                                   "<VisualElement style=\"" + plate + "left: 44px; top: 4px; border-width: 1px 1px 3px 1px; border-color: rgb(222, 178, 64) rgb(222, 178, 64) rgb(16, 9, 5)\"/>"
                                   "<VisualElement style=\"" + plate + "left: 4px; top: 30px; border-width: 1px 1px 3px 1px; border-color: rgb(222, 178, 64)\"/>"
                                   "<VisualElement style=\"" + plate + "left: 44px; top: 30px; border-width: 2px; border-color: rgb(222, 178, 64)\"/>"
                                   "</UI>"));
        std::vector<std::uint8_t> px;
        std::string error;
        constexpr std::uint32_t W = 80, H = 56;
        JAGE_CHECK(ui::render_document_to_image(*dev, doc, painter, W, H, px, error, ui::Color::rgba(0, 0, 0, 1)));
        JAGE_CHECK(px.size() == static_cast<std::size_t>(W) * H * 4);
        if (px.size() != static_cast<std::size_t>(W) * H * 4) return;
        auto at = [&](int x, int y) { const std::size_t i = (static_cast<std::size_t>(y) * W + static_cast<std::size_t>(x)) * 4; return std::array<int, 3>{px[i], px[i + 1], px[i + 2]}; };
        // the nearest of the plate's colours and the clear colour: a 1 px side's antialiased pixel still reads as that side
        auto nearest = [&](int x, int y) {
            const auto c = at(x, y);
            const int ref[4][3] = {{222, 178, 64}, {16, 9, 5}, {84, 56, 30}, {0, 0, 0}};
            int best = 0, best_d = 1 << 30;
            for (int k = 0; k < 4; ++k) { const int d = (c[0] - ref[k][0]) * (c[0] - ref[k][0]) + (c[1] - ref[k][1]) * (c[1] - ref[k][1]) + (c[2] - ref[k][2]) * (c[2] - ref[k][2]); if (d < best_d) { best_d = d; best = k; } }
            return best;
        };
        auto gold = [&](int x, int y) { return nearest(x, y) == 0; };
        auto dark = [&](int x, int y) { return nearest(x, y) == 1; };
        auto face = [&](int x, int y) { return nearest(x, y) == 2; };
        auto show = [&](const char* what, int x, int y) { const auto c = at(x, y); std::printf("    %s (%d, %d): %d %d %d\n", what, x, y, c[0], c[1], c[2]); };
        // the two plates of the per-side colours: the longhands and the three-value shorthand
        for (const int ox : {0, 40}) {
            show("top", 20 + ox, 4); show("below the top", 20 + ox, 5); show("left", 4 + ox, 14); show("right", 35 + ox, 14);
            show("bottom", 20 + ox, 21); show("above the bottom", 20 + ox, 20); show("bottom-left corner", 9 + ox, 22);
            JAGE_CHECK(gold(20 + ox, 4) && face(20 + ox, 5));                        // 1 px on top
            JAGE_CHECK(gold(4 + ox, 14) && face(5 + ox, 14));                        // 1 px on the left
            JAGE_CHECK(gold(35 + ox, 14) && face(34 + ox, 14));                      // 1 px on the right
            JAGE_CHECK(dark(20 + ox, 23) && dark(20 + ox, 22) && dark(20 + ox, 21) && face(20 + ox, 20));  // 3 px dark at the bottom
            JAGE_CHECK(dark(9 + ox, 22) && dark(30 + ox, 22));                       // the foot runs into the corners
            show("top-left arc", 5 + ox, 6); show("top-left arc", 6 + ox, 5); show("top-right arc", 33 + ox, 5); show("top-right arc", 34 + ox, 6);
            show("bottom-left arc", 6 + ox, 20); show("bottom-right arc", 33 + ox, 20);
            JAGE_CHECK(gold(5 + ox, 6) && gold(6 + ox, 5) && gold(33 + ox, 5) && gold(34 + ox, 6));  // on the arcs of the top corners
            JAGE_CHECK(dark(6 + ox, 20) && dark(33 + ox, 20));                       // and of the bottom corners
            JAGE_CHECK(nearest(4 + ox, 23) == 3);                                    // the rounded corner leaves the clear colour
        }
        // one colour, widths 1 1 3 1: the widths are kept per side
        show("one colour: below the top", 20, 31);
        JAGE_CHECK(gold(20, 30) && face(20, 31) && gold(4, 40) && face(5, 40) && gold(20, 47) && gold(20, 49) && face(20, 46));
        // uniform 2 px: unchanged
        JAGE_CHECK(gold(60, 30) && gold(60, 31) && face(60, 32) && gold(44, 40) && gold(45, 40) && face(46, 40) && gold(60, 49) && gold(60, 48) && face(60, 47));
    }
    dev->wait_idle();
}

// ---- pixel fonts ---------------------------------------------------------------------------------------------------------

namespace {
using Bytes = std::vector<std::uint8_t>;
void put16(Bytes& b, unsigned v) { b.push_back(static_cast<std::uint8_t>(v >> 8)); b.push_back(static_cast<std::uint8_t>(v)); }
void put32(Bytes& b, std::uint32_t v) { put16(b, v >> 16); put16(b, v & 0xFFFF); }

using Rows = std::vector<std::string>;
const Rows kGlyphO = {".###.", "#...#", "#...#", "#...#", "#...#", "#...#", ".###."};
const Rows kGlyphI = {"###", ".#.", ".#.", ".#.", ".#.", ".#.", "###"};

// The glyphs of the voxel game's HUD line "HP 120 / ÄÖÜ ß" on the 5 x 7 grid, capitals only; the space has no cells
const std::vector<std::pair<char32_t, Rows>> kHudGlyphs = {
    {U' ', {}},
    {U'/', {"....#", "....#", "...#.", "..#..", ".#...", "#....", "#...."}},
    {U'0', {".###.", "#...#", "#..##", "#.#.#", "##..#", "#...#", ".###."}},
    {U'1', {"..#..", ".##..", "..#..", "..#..", "..#..", "..#..", ".###."}},
    {U'2', {".###.", "#...#", "....#", "...#.", "..#..", ".#...", "#####"}},
    {U'H', {"#...#", "#...#", "#...#", "#####", "#...#", "#...#", "#...#"}},
    {U'P', {"####.", "#...#", "#...#", "####.", "#....", "#....", "#...."}},
    {U'\u00C4', {".#.#.", ".....", ".###.", "#...#", "#####", "#...#", "#...#"}},
    {U'\u00D6', {".#.#.", ".....", ".###.", "#...#", "#...#", "#...#", ".###."}},
    {U'\u00DC', {".#.#.", ".....", "#...#", "#...#", "#...#", "#...#", ".###."}},
    {U'\u00DF', {".###.", "#...#", "#..#.", "#.##.", "#...#", "#...#", "#.##."}},
};

const Rows& hud_glyph(char32_t c) {
    static const Rows none;
    if (c == U'O') return kGlyphO;
    if (c == U'I') return kGlyphI;
    for (const auto& g : kHudGlyphs) if (g.first == c) return g.second;
    return none;
}

// One square contour for every lit cell of a glyph given top row first, on a 100 unit grid
Bytes cell_glyph(const Rows& rows) {
    std::vector<std::array<int, 4>> squares;
    for (std::size_t r = 0; r < rows.size(); ++r)
        for (std::size_t c = 0; c < rows[r].size(); ++c)
            if (rows[r][c] == '#') { const int top = static_cast<int>(rows.size() - r) * 100; squares.push_back({static_cast<int>(c) * 100, top - 100, static_cast<int>(c) * 100 + 100, top}); }
    int x1 = 0, y1 = 0;
    for (const auto& q : squares) { x1 = std::max(x1, q[2]); y1 = std::max(y1, q[3]); }
    Bytes g;
    put16(g, static_cast<unsigned>(squares.size())); put16(g, 0); put16(g, 0); put16(g, static_cast<unsigned>(x1)); put16(g, static_cast<unsigned>(y1));
    for (std::size_t i = 0; i < squares.size(); ++i) put16(g, static_cast<unsigned>(i * 4 + 3));
    put16(g, 0);
    for (std::size_t i = 0; i < squares.size() * 4; ++i) g.push_back(1);
    int px = 0, py = 0;
    for (const auto& q : squares) for (const int x : {q[0], q[2], q[2], q[0]}) { put16(g, static_cast<unsigned>((x - px) & 0xFFFF)); px = x; }
    for (const auto& q : squares) for (const int y : {q[1], q[1], q[3], q[3]}) { put16(g, static_cast<unsigned>((y - py) & 0xFFFF)); py = y; }
    while (g.size() % 4 != 0) g.push_back(0);
    return g;
}

// A font of O, I and the HUD line's glyphs, drawn on cells of 1/7 em with an advance of six cells
Bytes build_pixel_font() {
    std::vector<std::pair<char32_t, Rows>> glyphs = kHudGlyphs;
    glyphs.emplace_back(U'I', kGlyphI);
    glyphs.emplace_back(U'O', kGlyphO);
    std::sort(glyphs.begin(), glyphs.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    const unsigned n = static_cast<unsigned>(glyphs.size() + 1);
    Bytes head(54, 0), hhea(36, 0), maxp, hmtx, cmap, loca, glyf;
    head[1] = 1; head[18] = 0x02; head[19] = 0xBC; head[51] = 1;  // 700 units to the em, long loca
    hhea[4] = 0x02; hhea[5] = 0xBC; hhea[35] = static_cast<std::uint8_t>(n);
    put32(maxp, 0x00005000); put16(maxp, n);
    for (unsigned i = 0; i < n; ++i) { put16(hmtx, 600); put16(hmtx, 0); }
    put16(cmap, 0); put16(cmap, 1); put16(cmap, 3); put16(cmap, 10); put32(cmap, 12);
    put16(cmap, 12); put16(cmap, 0); put32(cmap, 16 + 12 * static_cast<std::uint32_t>(glyphs.size())); put32(cmap, 0); put32(cmap, static_cast<std::uint32_t>(glyphs.size()));
    put32(loca, 0); put32(loca, 0);
    for (std::size_t i = 0; i < glyphs.size(); ++i) {
        put32(cmap, glyphs[i].first); put32(cmap, glyphs[i].first); put32(cmap, static_cast<std::uint32_t>(i + 1));
        const Bytes g = cell_glyph(glyphs[i].second);
        glyf.insert(glyf.end(), g.begin(), g.end());
        put32(loca, static_cast<std::uint32_t>(glyf.size()));
    }
    const std::vector<std::pair<std::string, Bytes>> tables = {{"cmap", cmap}, {"glyf", glyf}, {"head", head}, {"hhea", hhea}, {"hmtx", hmtx}, {"loca", loca}, {"maxp", maxp}};
    Bytes out;
    put32(out, 0x00010000); put16(out, static_cast<unsigned>(tables.size())); put16(out, 0); put16(out, 0); put16(out, 0);
    std::size_t offset = 12 + tables.size() * 16;
    for (const auto& [name, data] : tables) {
        out.insert(out.end(), name.begin(), name.end());
        put32(out, 0); put32(out, static_cast<std::uint32_t>(offset)); put32(out, static_cast<std::uint32_t>(data.size()));
        offset += (data.size() + 3) & ~static_cast<std::size_t>(3);
    }
    for (const auto& t : tables) { out.insert(out.end(), t.second.begin(), t.second.end()); while (out.size() % 4 != 0) out.push_back(0); }
    return out;
}

std::shared_ptr<ui::FontSet> pixel_fonts(bool with_roboto = false) {
    auto set = with_roboto ? load_fonts() : std::make_shared<ui::FontSet>();
    auto font = std::make_shared<jage::assets::Font>();
    std::string error;
    const Bytes bytes = build_pixel_font();
    if (font->load(bytes, error)) (void)set->add_font("Pix", font, 32);
    else std::printf("    pixel font: %s\n", error.c_str());
    return set;
}

struct Rgba { std::uint8_t r = 0, g = 0, b = 0, a = 0; bool operator==(const Rgba& o) const noexcept { return r == o.r && g == o.g && b == o.b && a == o.a; } bool operator<(const Rgba& o) const noexcept { return std::array<int, 4>{r, g, b, a} < std::array<int, 4>{o.r, o.g, o.b, o.a}; } };
constexpr Rgba kBlack{0, 0, 0, 255}, kWhite{255, 255, 255, 255}, kRim{43, 30, 34, 255};

// The draw list's image quads laid on a canvas by nearest sampling of the glyph pages: the pixels a 1:1 pass of the canvas shader gives
std::vector<Rgba> rasterize(const ui::DrawList& list, const ui::FontSet& fonts, int width, int height, float scale = 1.0f) {
    std::vector<Rgba> px(static_cast<std::size_t>(width) * static_cast<std::size_t>(height), kBlack);
    for (const ui::DrawBatch& b : list.batches()) {
        const ui::GlyphPage* page = nullptr;
        for (std::size_t f = 0; f < fonts.count() && page == nullptr; ++f) fonts.face(f).visit_pages([&](std::size_t i, const ui::GlyphPage& pg) { if (fonts.face(f).page_key(i) == b.texture) page = &pg; });
        if (page == nullptr) continue;
        for (std::uint32_t i = b.first_index; i + 6 <= b.first_index + b.index_count; i += 6) {
            const ui::CanvasVertex& a = list.vertices()[list.indices()[i]];
            const ui::CanvasVertex& c = list.vertices()[list.indices()[i + 2]];
            if (a.mode != static_cast<std::uint32_t>(ui::DrawMode::Image)) continue;  // a plain quad in the page's batch
            const int x0 = static_cast<int>(std::lround(a.x * scale)), y0 = static_cast<int>(std::lround(a.y * scale)), x1 = static_cast<int>(std::lround(c.x * scale)), y1 = static_cast<int>(std::lround(c.y * scale));
            const int u0 = static_cast<int>(std::lround(a.u * static_cast<float>(page->width))), v0 = static_cast<int>(std::lround(a.v * static_cast<float>(page->height)));
            for (int y = y0; y < y1; ++y) for (int x = x0; x < x1; ++x) {
                if (x < 0 || y < 0 || x >= width || y >= height) continue;
                const std::uint8_t* t = page->pixels.data() + (static_cast<std::size_t>(v0 + y - y0) * page->width + static_cast<std::size_t>(u0 + x - x0)) * 4;
                if (t[3] == 0) continue;
                px[static_cast<std::size_t>(y) * static_cast<std::size_t>(width) + static_cast<std::size_t>(x)] = Rgba{static_cast<std::uint8_t>(a.color & 255), static_cast<std::uint8_t>((a.color >> 8) & 255), static_cast<std::uint8_t>((a.color >> 16) & 255), 255};
            }
        }
    }
    return px;
}

// The original's rule: a blank cell next to a lit one (diagonals included) is the rim, and so is a blank cell the outside cannot reach
Rows rim_cells(const Rows& lit) {
    const int h = static_cast<int>(lit.size()) + 2, w = static_cast<int>(lit[0].size()) + 2;
    const auto on = [&](int r, int c) { return r >= 1 && c >= 1 && r < h - 1 && c < w - 1 && lit[static_cast<std::size_t>(r - 1)][static_cast<std::size_t>(c - 1)] == '#'; };
    std::vector<std::vector<int>> outside(static_cast<std::size_t>(h), std::vector<int>(static_cast<std::size_t>(w), 0));
    std::vector<std::pair<int, int>> open = {{0, 0}};
    outside[0][0] = 1;
    while (!open.empty()) {
        const auto [r, c] = open.back();
        open.pop_back();
        for (const auto [dr, dc] : {std::pair{-1, 0}, std::pair{1, 0}, std::pair{0, -1}, std::pair{0, 1}}) {
            const int nr = r + dr, nc = c + dc;
            if (nr < 0 || nc < 0 || nr >= h || nc >= w || on(nr, nc) || outside[static_cast<std::size_t>(nr)][static_cast<std::size_t>(nc)] != 0) continue;
            outside[static_cast<std::size_t>(nr)][static_cast<std::size_t>(nc)] = 1;
            open.emplace_back(nr, nc);
        }
    }
    Rows out(static_cast<std::size_t>(h), std::string(static_cast<std::size_t>(w), '.'));
    for (int r = 0; r < h; ++r) for (int c = 0; c < w; ++c) {
        bool near = false;
        for (int dr = -1; dr <= 1; ++dr) for (int dc = -1; dc <= 1; ++dc) near = near || on(r + dr, c + dc);
        if (!on(r, c) && (near || outside[static_cast<std::size_t>(r)][static_cast<std::size_t>(c)] == 0)) out[static_cast<std::size_t>(r)][static_cast<std::size_t>(c)] = 'r';
    }
    return out;
}

// A line as the original draws it, `cell` pixels to the cell: the first glyph at (ox, oy), each next one six cells on; the rim is `rim_cells` wide in cells
// and every rim goes down before any face
std::vector<Rgba> expected_text(int ox, int oy, int cell, int width, int height, const std::u32string& text = U"OI") {
    std::vector<Rgba> px(static_cast<std::size_t>(width) * static_cast<std::size_t>(height), kBlack);
    const auto put = [&](int x, int y, const Rgba& c) { if (x >= 0 && y >= 0 && x < width && y < height) px[static_cast<std::size_t>(y) * static_cast<std::size_t>(width) + static_cast<std::size_t>(x)] = c; };
    for (const bool face : {false, true}) {
        int pen = ox;
        for (const char32_t ch : text) {
            const Rows& g = hud_glyph(ch);
            if (!g.empty() && !face) {
                const Rows ring = rim_cells(g);
                for (std::size_t r = 0; r < ring.size(); ++r) for (std::size_t c = 0; c < ring[r].size(); ++c) {
                    if (ring[r][c] != 'r') continue;
                    for (int dy = 0; dy < cell; ++dy) for (int dx = 0; dx < cell; ++dx) put(pen + (static_cast<int>(c) - 1) * cell + dx, oy + (static_cast<int>(r) - 1) * cell + dy, kRim);
                }
            }
            if (face) {
                for (std::size_t r = 0; r < g.size(); ++r) for (std::size_t c = 0; c < g[r].size(); ++c) {
                    if (g[r][c] != '#') continue;
                    for (int dy = 0; dy < cell; ++dy) for (int dx = 0; dx < cell; ++dx) put(pen + static_cast<int>(c) * cell + dx, oy + static_cast<int>(r) * cell + dy, kWhite);
                }
            }
            pen += 6 * cell;
        }
    }
    return px;
}

// where the white pixels start: the O's first lit cell sits one cell in from its origin
bool first_white(const std::vector<Rgba>& px, int width, int& x, int& y) {
    for (std::size_t i = 0; i < px.size(); ++i) if (px[i] == kWhite) { x = static_cast<int>(i % static_cast<std::size_t>(width)); y = static_cast<int>(i / static_cast<std::size_t>(width)); return true; }
    return false;
}

const ui::Color kRimColour = ui::Color::rgba(43.0f / 255, 30.0f / 255, 34.0f / 255, 1);
}  // namespace

// A pixel font is a font of squares on one grid: any other draws as a distance field
JAGE_TEST(canvas, a_font_of_squares_on_a_grid_is_a_pixel_font) {
    auto fonts = pixel_fonts(true);
    const std::size_t pix = fonts->find_family("Pix"), roboto = fonts->find_family("Roboto");
    JAGE_CHECK(pix < fonts->count() && roboto < fonts->count());
    JAGE_CHECK(std::fabs(fonts->face(pix).pixel_cell_em() - 1.0f / 7.0f) < 1e-6f && fonts->face(roboto).pixel_cell_em() == 0.0f);
}

// The voxel game's HUD case: a 5 x 7 pixel font at 14 px (two screen pixels to the font pixel), a 2 px outline: the rim is the original's
// (every blank pixel next to a lit one, diagonals included, and the inside of the O), solid, in whole pixels, drawn behind the face
JAGE_TEST(canvas, a_pixel_font_outline_is_solid_and_whole_pixels_at_its_native_size) {
    auto fonts = pixel_fonts();
    ui::TextStyle st;
    st.font_size = 14;
    st.font_family = "Pix";
    const ui::TextBlock b = settled_layout("OI", st, *fonts);
    ui::DrawList list;
    list.text(b, *fonts, 3, 3, ui::Color::rgba(1, 1, 1, 1), 14, 2.0f, kRimColour, false, ui::Color::rgba(0, 0, 0, 1), 0, 0, 1.0f);
    for (const ui::CanvasVertex& v : list.vertices()) JAGE_CHECK(v.mode == static_cast<std::uint32_t>(ui::DrawMode::Image) && v.x == std::floor(v.x) && v.y == std::floor(v.y));
    const std::vector<Rgba> got = rasterize(list, *fonts, 48, 40);
    int wx = 0, wy = 0;
    JAGE_CHECK(first_white(got, 48, wx, wy));
    const std::vector<Rgba> want = expected_text(wx - 2, wy, 2, 48, 40);
    JAGE_CHECK(got == want);
    // pixel statistics: nothing but the three colours, no blended edge
    const std::set<Rgba> colours(got.begin(), got.end());
    JAGE_CHECK(colours.size() == 3 && colours.count(kBlack) == 1 && colours.count(kWhite) == 1 && colours.count(kRim) == 1);
    // the row through the O's third cell row: two rim pixels, the face's two, the counter's six filled with rim, the face's two, two rim pixels
    std::string row;
    for (int x = wx - 4; x < wx + 10; ++x) { const Rgba& p = got[static_cast<std::size_t>(wy + 4) * 48 + static_cast<std::size_t>(x)]; row += p == kRim ? 'r' : p == kWhite ? 'W' : '.'; }
    JAGE_CHECK(row == "rrWWrrrrrrWWrr");
}

// The same text at an integer scale is the same picture drawn as many times as large, rim and holes included
JAGE_TEST(canvas, a_pixel_font_outline_stays_crisp_at_integer_scales) {
    auto fonts = pixel_fonts();
    ui::TextStyle st;
    st.font_size = 14;
    st.font_family = "Pix";
    const ui::TextBlock b = settled_layout("OI", st, *fonts);
    ui::DrawList list;
    list.text(b, *fonts, 3, 3, ui::Color::rgba(1, 1, 1, 1), 14, 2.0f, kRimColour, false, ui::Color::rgba(0, 0, 0, 1), 0, 0, 2.0f);
    for (const ui::CanvasVertex& v : list.vertices()) JAGE_CHECK(v.mode == static_cast<std::uint32_t>(ui::DrawMode::Image) && std::fabs(v.x * 2.0f - std::round(v.x * 2.0f)) < 1e-4f);
    // layout points at two pixels each: the canvas of 48 x 40 points is 96 x 80 pixels
    const std::vector<Rgba> got = rasterize(list, *fonts, 96, 80, 2.0f);
    int wx = 0, wy = 0;
    JAGE_CHECK(first_white(got, 96, wx, wy));
    JAGE_CHECK(got == expected_text(wx - 4, wy, 4, 96, 80));
    const std::set<Rgba> colours(got.begin(), got.end());
    JAGE_CHECK(colours.size() == 3);
}

// The voxel game's HUD line at 1080p (a font pixel of two screen pixels, glyphs 14 high and 12 advance, a 2 pixel rim) and at 4K (four): the original's
// rule for every glyph, the umlauts, the sharp s and the digits included, exactly three colours
JAGE_TEST(canvas, the_hud_line_of_a_voxel_game_draws_the_originals_pixels_at_every_integer_scale) {
    auto fonts = pixel_fonts();
    const std::u32string line = U"HP 120 / \u00C4\u00D6\u00DC \u00DF";
    const std::string utf8 = "HP 120 / \xC3\x84\xC3\x96\xC3\x9C \xC3\x9F";
    ui::TextStyle st;
    st.font_size = 14;
    st.font_family = "Pix";
    const ui::TextBlock b = settled_layout(utf8, st, *fonts);
    for (const int scale : {1, 2}) {
        const int cell = 2 * scale, width = 200 * scale, height = 40 * scale;
        ui::DrawList list;
        list.text(b, *fonts, 3, 3, ui::Color::rgba(1, 1, 1, 1), 14, 2.0f, kRimColour, false, ui::Color::rgba(0, 0, 0, 1), 0, 0, static_cast<float>(scale));
        for (const ui::CanvasVertex& v : list.vertices()) JAGE_CHECK(v.mode == static_cast<std::uint32_t>(ui::DrawMode::Image) && std::fabs(v.x * static_cast<float>(scale) - std::round(v.x * static_cast<float>(scale))) < 1e-4f);
        const std::vector<Rgba> got = rasterize(list, *fonts, width, height, static_cast<float>(scale));
        int wx = 0, wy = 0;
        JAGE_CHECK(first_white(got, width, wx, wy));
        // the first lit cell in raster order is the H's top left one: the line starts there
        const std::vector<Rgba> want = expected_text(wx, wy, cell, width, height, line);
        JAGE_CHECK(got == want);
        const std::set<Rgba> colours(got.begin(), got.end());
        JAGE_CHECK(colours.size() == 3 && colours.count(kBlack) == 1 && colours.count(kWhite) == 1 && colours.count(kRim) == 1);
    }
}

// Off its grid (a cell of 15/7 pixels, an outline of one and a half) a pixel font draws as a distance field as before, and so does every scalable face
JAGE_TEST(canvas, a_pixel_font_off_its_grid_and_a_scalable_font_draw_as_distance_fields) {
    auto fonts = pixel_fonts(true);
    const auto draw = [&](const char* family, float size, float outline, float scale) {
        ui::TextStyle st;
        st.font_size = size;
        st.font_family = family;
        const ui::TextBlock b = settled_layout("OI", st, *fonts);
        ui::DrawList list;
        list.text(b, *fonts, 3, 3, ui::Color::rgba(1, 1, 1, 1), size, outline, kRimColour, false, ui::Color::rgba(0, 0, 0, 1), 0, 0, scale);
        return list;
    };
    for (const ui::DrawList& l : {draw("Pix", 15, 2.0f, 1.0f), draw("Pix", 14, 1.5f, 1.0f), draw("Pix", 14, 2.0f, 0.0f), draw("Pix", 14, 0.4f, 1.0f)}) {
        JAGE_CHECK(!l.vertices().empty());
        for (const ui::CanvasVertex& v : l.vertices()) JAGE_CHECK(v.mode == static_cast<std::uint32_t>(ui::DrawMode::Text));
    }
    for (const float outline : {0.0f, 2.0f}) {
        const ui::DrawList with = draw("Roboto", 14, outline, 1.0f), without = draw("Roboto", 14, outline, 0.0f);
        JAGE_CHECK(with.vertices().size() == without.vertices().size() && std::memcmp(with.vertices().data(), without.vertices().data(), with.vertices().size() * sizeof(ui::CanvasVertex)) == 0);
    }
}

// A Label with text-outline on a pixel font: the document path (pixels a point from the panel) draws the same exact pixels, on the GPU too
JAGE_TEST(render, a_pixel_font_label_with_an_outline_draws_exact_colours) {
    auto fonts = pixel_fonts();
    ui::Painter painter(fonts);
    ui::Document doc;
    JAGE_CHECK(doc.load_markup(R"(<UI><Label name="t" text="OI" style="font-family: Pix; font-size: 14px; color: #ffffff; text-outline: 2px #2b1e22; padding: 4px; margin: 0"/></UI>)"));
    doc.set_pixel_grid(1);
    doc.set_size(48, 40);
    JAGE_CHECK(doc.update());
    ui::DrawList list;
    painter.paint(doc, list);
    const std::vector<Rgba> want = rasterize(list, *fonts, 48, 40);
    int wx = 0, wy = 0;
    JAGE_CHECK(first_white(want, 48, wx, wy) && want == expected_text(wx - 2, wy, 2, 48, 40));
    jage::rhi::DeviceDesc dd;
    dd.name = "ui-tests";
    std::unique_ptr<jage::rhi::Device> dev = jage::rhi::create_device(dd);
    if (!jage::test::require_graphics_device(dev != nullptr && dev->capabilities().backend != jage::rhi::Backend::Null, "the GPU half of UI rendering")) return;
    std::vector<std::uint8_t> pixels;
    std::string error;
    JAGE_CHECK(ui::render_document_to_image(*dev, doc, painter, 48, 40, pixels, error, ui::Color::rgba(0, 0, 0, 1)) && pixels.size() == 48u * 40u * 4u);
    if (pixels.size() != 48u * 40u * 4u) return;
    std::size_t off = 0;
    for (std::size_t i = 0; i < want.size(); ++i) if (!(Rgba{pixels[i * 4], pixels[i * 4 + 1], pixels[i * 4 + 2], pixels[i * 4 + 3]} == want[i])) ++off;
    JAGE_CHECK(off == 0);
}

// A text shadow weighs 0.8 of its alpha in both paths: the distance field's shadow pass (canvas.slang) and the pixel font's bitmaps
JAGE_TEST(render, a_pixel_font_shadow_weighs_as_much_as_a_distance_field_shadow) {
    auto fonts = pixel_fonts(true);
    ui::Painter painter(fonts);
    jage::rhi::DeviceDesc dd;
    dd.name = "ui-tests";
    std::unique_ptr<jage::rhi::Device> dev = jage::rhi::create_device(dd);
    if (!jage::test::require_graphics_device(dev != nullptr && dev->capabilities().backend != jage::rhi::Backend::Null, "UI rendering")) return;
    const auto brightest_shadow = [&](const char* family, int size) {
        ui::Document doc;
        const std::string markup = std::string("<UI><Label name=\"t\" text=\"OI\" style=\"font-family: ") + family + "; font-size: " + std::to_string(size) + "px; color: #000000; text-shadow: 4px 4px #ff0000; padding: 8px; margin: 0\"/></UI>";
        JAGE_CHECK(doc.load_markup(markup));
        doc.set_pixel_grid(1);
        doc.set_size(96, 80);
        JAGE_CHECK(doc.update());
        std::vector<std::uint8_t> pixels;
        std::string error;
        JAGE_CHECK(ui::render_document_to_image(*dev, doc, painter, 96, 80, pixels, error, ui::Color::rgba(0, 0, 0, 1)) && pixels.size() == 96u * 80u * 4u);
        int best = 0;
        for (std::size_t i = 0; i + 3 < pixels.size(); i += 4) if (pixels[i + 1] == 0 && pixels[i + 2] == 0) best = std::max(best, static_cast<int>(pixels[i]));
        return best;
    };
    const int pixel = brightest_shadow("Pix", 14), field = brightest_shadow("Roboto", 40);
    JAGE_CHECK(pixel == 204 && std::abs(field - 204) <= 1);
}

// ---- images of more than 8 bits ------------------------------------------------------------------------------------------

namespace {
// the packed scanline of the pixels x0, x0 + dx, ... of row y
using Line = std::function<Bytes(std::uint32_t y, std::uint32_t x0, std::uint32_t dx)>;
Bytes png_file(std::uint8_t depth, std::uint8_t colour_type, std::uint32_t w, std::uint32_t h, bool adam7, const Line& line, const Bytes& plte = {}, const Bytes& trns = {}) {
    Bytes raw;
    auto pass = [&](std::uint32_t x0, std::uint32_t y0, std::uint32_t dx, std::uint32_t dy) {
        if (x0 >= w || y0 >= h) return;
        for (std::uint32_t y = y0; y < h; y += dy) { raw.push_back(0); const Bytes l = line(y, x0, dx); raw.insert(raw.end(), l.begin(), l.end()); }
    };
    if (!adam7) pass(0, 0, 1, 1);
    else {
        const std::uint32_t sx[7] = {0, 4, 0, 2, 0, 1, 0}, sy[7] = {0, 0, 4, 0, 2, 0, 1}, dx[7] = {8, 8, 4, 4, 2, 2, 1}, dy[7] = {8, 8, 8, 4, 4, 2, 2};
        for (int p = 0; p < 7; ++p) pass(sx[p], sy[p], dx[p], dy[p]);
    }
    Bytes out = {137, 80, 78, 71, 13, 10, 26, 10};
    auto chunk = [&](const char* type, const Bytes& data) {
        put32(out, static_cast<std::uint32_t>(data.size()));
        Bytes body(type, type + 4);
        body.insert(body.end(), data.begin(), data.end());
        out.insert(out.end(), body.begin(), body.end());
        put32(out, jage::assets::crc32(body));
    };
    Bytes ihdr;
    put32(ihdr, w);
    put32(ihdr, h);
    ihdr.insert(ihdr.end(), {depth, colour_type, 0, 0, static_cast<std::uint8_t>(adam7 ? 1 : 0)});
    chunk("IHDR", ihdr);
    if (!plte.empty()) chunk("PLTE", plte);
    if (!trns.empty()) chunk("tRNS", trns);
    chunk("IDAT", jage::assets::zlib_deflate(raw));
    chunk("IEND", {});
    return out;
}
// samples around the rounding edges: 129 and 2699 round up (truncation keeps 0 and 10), 128 and 2698 down
constexpr std::uint16_t kSamples[] = {0, 65535, 129, 128, 2699, 2698, 32767, 32896, 65407, 40000, 1000, 65280};
std::uint16_t sample16(std::uint32_t pixel, int channel, int channels) { return kSamples[(pixel * static_cast<std::uint32_t>(channels) + static_cast<std::uint32_t>(channel)) % std::size(kSamples)]; }
std::uint8_t round8(std::uint16_t s) { return static_cast<std::uint8_t>((static_cast<std::uint32_t>(s) * 255u + 32767u) / 65535u); }
constexpr std::uint32_t kPngW = 5, kPngH = 6;
}  // namespace

// A 16-bit PNG of every colour type, also interlaced, and a palette PNG decode for the UI as their 8-bit twins (16 to 8 bits rounded)
JAGE_TEST(render, a_sixteen_bit_png_loads_and_draws_as_its_eight_bit_twin) {
    struct Kind { const char* name; std::uint8_t colour_type; int channels; bool adam7; };
    const Kind kinds[] = {{"grey", 0, 1, false}, {"grey and alpha", 4, 2, false}, {"rgb", 2, 3, false}, {"rgba", 6, 4, false}, {"rgba interlaced", 6, 4, true}, {"grey and alpha interlaced", 4, 2, true}};
    Bytes rgba16_file;
    jage::assets::Image twin8;
    for (const Kind& k : kinds) {
        const Bytes file = png_file(16, k.colour_type, kPngW, kPngH, k.adam7, [&](std::uint32_t y, std::uint32_t x0, std::uint32_t dx) {
            Bytes l;
            for (std::uint32_t x = x0; x < kPngW; x += dx) for (int c = 0; c < k.channels; ++c) put16(l, sample16(y * kPngW + x, c, k.channels));
            return l;
        });
        jage::assets::Image twin;
        twin.width = kPngW; twin.height = kPngH;
        twin.pixels.resize(static_cast<std::size_t>(kPngW) * kPngH * 4);
        for (std::uint32_t p = 0; p < kPngW * kPngH; ++p) {
            std::uint8_t* t = twin.pixels.data() + p * 4;
            const auto s = [&](int c) { return round8(sample16(p, c, k.channels)); };
            if (k.channels <= 2) { t[0] = t[1] = t[2] = s(0); t[3] = k.channels == 2 ? s(1) : 255; }
            else { t[0] = s(0); t[1] = s(1); t[2] = s(2); t[3] = k.channels == 4 ? s(3) : 255; }
        }
        jage::assets::Image img, from_twin;
        std::string error;
        const bool ok = jage::assets::decode_image_rgba8(file, img, error) && jage::assets::decode_image_rgba8(jage::assets::encode_png(twin), from_twin, error);
        std::printf("    %s: %s%s\n", k.name, ok ? "loads" : "refused: ", error.c_str());
        JAGE_CHECK(ok && img.format == jage::assets::PixelFormat::RGBA8 && img.width == kPngW && img.height == kPngH && img.pixels == twin.pixels && from_twin.pixels == twin.pixels);
        if (k.colour_type == 6 && !k.adam7) { rgba16_file = file; twin8 = twin; }
    }
    // the rule: the nearest level, not the high byte
    JAGE_CHECK(round8(129) == 1 && round8(128) == 0 && round8(2699) == 11 && round8(2698) == 10 && round8(65535) == 255);
    // a palette of 8 and of 4 bits with transparency, the 4 bits interlaced
    const Bytes plte = {255, 0, 0, 0, 255, 0, 0, 0, 255, 200, 100, 50};
    const Bytes trns = {255, 128, 0};
    for (const std::uint8_t depth : {std::uint8_t{8}, std::uint8_t{4}}) {
        const Bytes file = png_file(depth, 3, kPngW, kPngH, depth == 4, [&](std::uint32_t y, std::uint32_t x0, std::uint32_t dx) {
            Bytes l;
            int bits = 0;
            for (std::uint32_t x = x0; x < kPngW; x += dx) {
                const auto index = static_cast<std::uint8_t>((y * kPngW + x) % 4);
                if (depth == 8) l.push_back(index);
                else { if (bits == 0) l.push_back(0); l.back() = static_cast<std::uint8_t>(l.back() | (index << (4 - bits))); bits = (bits + 4) % 8; }
            }
            return l;
        }, plte, trns);
        jage::assets::Image img;
        std::string error;
        JAGE_CHECK(jage::assets::decode_image_rgba8(file, img, error) && img.pixels.size() == static_cast<std::size_t>(kPngW) * kPngH * 4);
        bool same = img.pixels.size() == static_cast<std::size_t>(kPngW) * kPngH * 4;
        for (std::uint32_t p = 0; same && p < kPngW * kPngH; ++p) {
            const std::uint32_t i = p % 4;
            const std::uint8_t a = i < trns.size() ? trns[i] : 255;
            same = img.pixels[p * 4] == plte[i * 3] && img.pixels[p * 4 + 1] == plte[i * 3 + 1] && img.pixels[p * 4 + 2] == plte[i * 3 + 2] && img.pixels[p * 4 + 3] == a;
        }
        std::printf("    palette, %u bits%s: %s\n", static_cast<unsigned>(depth), depth == 4 ? ", interlaced" : "", same ? "the palette's colours" : "differs");
        JAGE_CHECK(same);
    }
    // drawn: the 16-bit RGBA image and its 8-bit twin side by side give the same pixels
    jage::rhi::DeviceDesc dd;
    dd.name = "ui-tests";
    std::unique_ptr<jage::rhi::Device> dev = jage::rhi::create_device(dd);
    if (!jage::test::require_graphics_device(dev != nullptr && dev->capabilities().backend != jage::rhi::Backend::Null, "UI image drawing")) return;
    {
        jage::assets::Image img16;
        std::string error;
        JAGE_CHECK(jage::assets::decode_image_rgba8(rgba16_file, img16, error));
        struct TwoImages final : ui::ImageProvider {
            bool resolve(std::string_view source, ui::TextureRef& out, ui::ImagePixels* pixels) override {
                if (source != "sixteen" && source != "eight") return false;
                out = ui::TextureRef{source == "sixteen" ? 0x1616u : 0x0808u, kPngW, kPngH};
                if (pixels != nullptr) { pixels->width = kPngW; pixels->height = kPngH; }
                return true;
            }
        };
        ui::Painter painter(load_fonts());
        painter.set_image_provider(std::make_shared<TwoImages>());
        ui::Document doc;
        JAGE_CHECK(doc.load_markup("<UI><VisualElement style=\"flex-direction: row; background-color: rgb(40, 80, 120)\"><Image src=\"sixteen\" style=\"width: 20px; height: 24px\"/><Image src=\"eight\" style=\"width: 20px; height: 24px\"/></VisualElement></UI>"));
        std::vector<std::uint8_t> px;
        JAGE_CHECK(ui::render_document_to_image(*dev, doc, painter, 40, 24, px, error, ui::Color::rgba(0, 0, 0, 1), [&](ui::CanvasRenderer& r) { r.register_image(0x1616, kPngW, kPngH, img16.pixels); r.register_image(0x0808, kPngW, kPngH, twin8.pixels); }));
        bool same = px.size() == 40u * 24u * 4u;
        for (std::uint32_t y = 0; same && y < 24; ++y) for (std::uint32_t x = 0; same && x < 20; ++x) same = std::memcmp(&px[(y * 40 + x) * 4], &px[(y * 40 + x + 20) * 4], 4) == 0;
        JAGE_CHECK(same);
    }
    dev->wait_idle();
}

namespace {
// a TextField in a 200 x 40 document, over the dark clear, unfocused (no caret)
std::vector<std::uint8_t> draw_field(jage::rhi::Device& dev, ui::Painter& painter, const std::string& attributes, const std::string& text, const std::string& style = {}) {
    ui::Document doc;
    JAGE_CHECK(doc.load_markup("<UI><TextField name=\"f\" " + attributes + " style=\"width: 190px; height: 32px; font-size: 20px; " + style + "\"/></UI>"));
    if (ui::Element* f = doc.find("f")) f->set_text(text);
    std::vector<std::uint8_t> pixels;
    std::string error;
    JAGE_CHECK(ui::render_document_to_image(dev, doc, painter, 200, 40, pixels, error));
    return pixels;
}
std::size_t pixels_apart(const std::vector<std::uint8_t>& a, const std::vector<std::uint8_t>& b) {
    std::size_t n = 0;
    for (std::size_t i = 0; i + 3 < a.size() && i + 3 < b.size(); i += 4)
        if (std::abs(a[i] - b[i]) > 2 || std::abs(a[i + 1] - b[i + 1]) > 2 || std::abs(a[i + 2] - b[i + 2]) > 2) ++n;
    return a.size() == b.size() ? n : a.size() + b.size();
}
}  // namespace

// A password field draws one bullet per grapheme cluster and nothing of its text; revealed, it draws its text
JAGE_TEST(render, a_password_field_draws_one_mask_glyph_per_cluster_and_no_glyph_of_its_text) {
    jage::rhi::DeviceDesc dd;
    dd.name = "ui-tests";
    std::unique_ptr<jage::rhi::Device> dev = jage::rhi::create_device(dd);
    if (!jage::test::require_graphics_device(dev != nullptr && dev->capabilities().backend != jage::rhi::Backend::Null, "UI rendering")) return;
    ui::Painter painter(load_fonts());
    const std::string text = "Wb" "e\xCC\x81" "\xF0\x9F\x87\xA9\xF0\x9F\x87\xAA";  // four clusters
    const std::string bullets = "\xE2\x80\xA2\xE2\x80\xA2\xE2\x80\xA2\xE2\x80\xA2";
    const auto masked = draw_field(*dev, painter, "password=\"true\"", text);
    const auto plain_bullets = draw_field(*dev, painter, "", bullets);
    const auto clear = draw_field(*dev, painter, "", text);
    const auto revealed = draw_field(*dev, painter, "password=\"true\" reveal=\"true\"", text);
    const std::size_t to_bullets = pixels_apart(masked, plain_bullets), to_clear = pixels_apart(masked, clear), revealed_to_clear = pixels_apart(revealed, clear);
    std::printf("    pixels apart: masked to four bullets %zu, masked to the clear text %zu, revealed to the clear text %zu\n", to_bullets, to_clear, revealed_to_clear);
    JAGE_CHECK(to_bullets == 0 && to_clear > 20 && revealed_to_clear == 0);
    dev->wait_idle();
}

// The password-mask style property names the glyph drawn per cluster
JAGE_TEST(render, a_password_mask_style_draws_its_glyph) {
    ui::ComputedStyle cs;
    const ui::ComputedStyle parent;
    JAGE_CHECK(ui::apply_declaration(cs, "password-mask", "\"*\"", parent) && ui::apply_declaration(cs, "password-mask", "#", parent));
    JAGE_CHECK(!ui::apply_declaration(cs, "password-mask", "\"**\"", parent) && !ui::apply_declaration(cs, "password-mask", "\"\"", parent));
    jage::rhi::DeviceDesc dd;
    dd.name = "ui-tests";
    std::unique_ptr<jage::rhi::Device> dev = jage::rhi::create_device(dd);
    if (!jage::test::require_graphics_device(dev != nullptr && dev->capabilities().backend != jage::rhi::Backend::Null, "UI rendering")) return;
    ui::Painter painter(load_fonts());
    const auto masked = draw_field(*dev, painter, "password=\"true\"", "abc", "password-mask: '*'");
    const auto stars = draw_field(*dev, painter, "", "***");
    std::printf("    pixels apart from three stars: %zu\n", pixels_apart(masked, stars));
    JAGE_CHECK(pixels_apart(masked, stars) == 0);
    const auto missing = draw_field(*dev, painter, "password=\"true\"", "abc", "password-mask: '\xEE\x80\x80'");  // U+E000, in no face
    std::printf("    a mask no face draws: %zu pixels apart from three stars\n", pixels_apart(missing, stars));
    JAGE_CHECK(pixels_apart(missing, stars) == 0);
    dev->wait_idle();
}

namespace {
// One frame of the panel into an RGBA8 target the way a game frame draws it: the UI's uploads at the head of the list, outside the pass.
struct UiFrame { rhi::FrameStats stats; std::uint64_t recorded = 0; };
UiFrame panel_frame(rhi::Device& dev, ui::CanvasRenderer& canvas, ui::Painter& painter, rhi::TextureHandle target, rhi::ResourceState& state, rhi::FrameUploads::Mode mode) {
    ui::Document doc;
    JAGE_CHECK(doc.load_markup(panel_markup(true)));
    doc.set_measure(painter.measure());
    doc.set_size(static_cast<float>(kPanelW), static_cast<float>(kPanelH));
    (void)doc.update();
    ui::DrawList list;
    painter.fonts().settle();  // a fixed clock settles before every paint
    painter.paint(doc, list);
    canvas.sync_fonts();
    UiFrame f;
    dev.begin_frame();
    canvas.begin_frame();
    rhi::CommandList* cl = dev.create_command_list(rhi::QueueType::Graphics, "ui-test-frame");
    cl->begin();
    f.recorded = canvas.textures().record(*cl, mode);
    const rhi::TextureBarrier to_rt[] = {{target, state, rhi::ResourceState::RenderTarget}};
    cl->barrier(to_rt, {});
    rhi::RenderPassDesc rp;
    rp.name = "ui-test-frame";
    rp.color_count = 1;
    rp.colors[0].texture = target;
    rp.colors[0].clear[3] = 1;
    cl->begin_render_pass(rp);
    canvas.render(list, *cl, kPanelW, kPanelH);
    cl->end_render_pass();
    cl->end();
    rhi::CommandList* const lists[] = {cl};
    (void)dev.submit(rhi::QueueType::Graphics, lists);
    f.stats = dev.frame_stats();
    dev.end_frame();
    dev.destroy_command_list(cl);
    state = rhi::ResourceState::RenderTarget;
    return f;
}
std::vector<std::uint8_t> read_rgba8(rhi::Device& dev, rhi::TextureHandle t, rhi::ResourceState& state) {
    const std::uint32_t row = kPanelW * 4, pitch = rhi::texture_copy_pitch(row);
    rhi::BufferDesc rb;
    rb.size = static_cast<std::uint64_t>(pitch) * kPanelH;
    rb.memory = rhi::MemoryKind::Readback;
    rb.usage = rhi::BufferUsage::CopyDest;
    rb.name = "ui-test-readback";
    const rhi::BufferHandle buf = dev.create_buffer(rb);
    rhi::CommandList* cl = dev.create_command_list(rhi::QueueType::Graphics, "ui-test-read");
    cl->begin();
    const rhi::TextureBarrier to[] = {{t, state, rhi::ResourceState::CopySource}};
    cl->barrier(to, {});
    cl->copy_texture_to_buffer(t, rhi::TextureRegion{}, buf, 0, pitch);
    cl->end();
    rhi::CommandList* const lists[] = {cl};
    dev.wait(rhi::QueueType::Graphics, dev.submit(rhi::QueueType::Graphics, lists));
    state = rhi::ResourceState::CopySource;
    std::vector<std::uint8_t> out(static_cast<std::size_t>(row) * kPanelH);
    if (const auto* p = static_cast<const std::uint8_t*>(dev.map(buf)); p != nullptr)
        for (std::uint32_t y = 0; y < kPanelH; ++y) std::memcpy(out.data() + static_cast<std::size_t>(y) * row, p + static_cast<std::size_t>(y) * pitch, row);
    dev.unmap(buf);
    dev.destroy_command_list(cl);
    dev.destroy(buf);
    return out;
}
rhi::TextureHandle panel_target(rhi::Device& dev) {
    rhi::TextureDesc td;
    td.width = kPanelW;
    td.height = kPanelH;
    td.usage = rhi::TextureUsage::RenderTarget | rhi::TextureUsage::CopySource;
    td.name = "ui-test-target";
    return dev.create_texture(td);
}
}  // namespace

// The first paint of the panel with its image, as a frame of play draws it: no create with data, no wait for the GPU in the frame, the
// image recorded at the head of the frame's list; the picture equals the offscreen render, which settles before it draws.
JAGE_TEST(render, first_paint_decodes_no_image_and_waits_for_no_gpu) {
    std::unique_ptr<rhi::Device> dev = jage::test::create_native_device("ui-tests", false, "UI rendering");
    if (dev == nullptr) return;
    {
        auto images = std::make_shared<PanelImages>();
        ui::Painter painter(load_fonts());
        painter.set_image_provider(images);
        const std::vector<std::uint8_t> solid = PanelImages::solid();
        ui::Document ref_doc;
        JAGE_CHECK(ref_doc.load_markup(panel_markup(true)));
        std::vector<std::uint8_t> reference;
        std::string error;
        JAGE_CHECK(ui::render_document_to_image(*dev, ref_doc, painter, kPanelW, kPanelH, reference, error, ui::Color::rgba(0, 0, 0, 1), [&](ui::CanvasRenderer& r) { r.register_image(kSolidKey, 8, 8, solid); }));
        ui::CanvasRenderer canvas(*dev, rhi::Format::RGBA8Unorm);
        JAGE_CHECK(canvas.valid());
        canvas.register_fonts(painter.fonts());
        dev->begin_frame();  // the fonts' textures belong to the load, not to the frame below
        dev->end_frame();
        const rhi::TextureHandle target = panel_target(*dev);
        rhi::ResourceState state = rhi::ResourceState::Common;
        canvas.register_image(kSolidKey, 8, 8, solid);
        const UiFrame first = panel_frame(*dev, canvas, painter, target, state, rhi::FrameUploads::Mode::Bounded);
        const std::vector<std::uint8_t> picture = read_rgba8(*dev, target, state);
        dev->wait_idle();
        std::printf("    first frame: gpu waits %u, creates with data %u, %llu bytes of UI uploads; the picture %s the offscreen render\n", first.stats.gpu_waits, first.stats.creates_with_data,
                    static_cast<unsigned long long>(first.stats.ui_upload_bytes), picture == reference ? "equals" : "differs from");
        JAGE_CHECK(first.stats.gpu_waits == 0 && first.stats.creates_with_data == 0 && first.stats.ui_upload_bytes == first.recorded && first.recorded > 0);
        JAGE_CHECK(canvas.textures().pending() == 0 && picture == reference);
        dev->destroy(target);
    }
    dev->wait_idle();
}

namespace {
struct UnknownKeyLines { std::vector<std::string> lines; jage::core::DiagnosticSink before = nullptr; void* before_user = nullptr; };
void keep_unknown_key_lines(const jage::core::Diagnostic& d, void* user) {
    auto* seen = static_cast<UnknownKeyLines*>(user);
    if (d.subsystem == "ui" && d.message.find("no texture under the key") != std::string_view::npos) seen->lines.emplace_back(d.message);
    if (seen->before != nullptr) seen->before(d, seen->before_user);
}
// One frame of an image quad of `key` over opaque black, as panel_frame draws a game's frame; the RGBA of the target's centre.
std::array<std::uint8_t, 4> unknown_key_frame(rhi::Device& dev, ui::CanvasRenderer& canvas, rhi::TextureHandle target, rhi::ResourceState& state, std::uint64_t key) {
    ui::DrawList list;
    list.image(ui::Rect{0, 0, static_cast<float>(kPanelW), static_cast<float>(kPanelH)}, ui::TextureRef{key, 8, 8}, ui::Color::rgba(1, 1, 1, 1));
    dev.begin_frame();
    canvas.begin_frame();
    rhi::CommandList* cl = dev.create_command_list(rhi::QueueType::Graphics, "ui-unknown-key");
    cl->begin();
    const rhi::TextureBarrier to_rt[] = {{target, state, rhi::ResourceState::RenderTarget}};
    cl->barrier(to_rt, {});
    rhi::RenderPassDesc rp;
    rp.name = "ui-unknown-key";
    rp.color_count = 1;
    rp.colors[0].texture = target;
    rp.colors[0].clear[3] = 1;
    cl->begin_render_pass(rp);
    canvas.render(list, *cl, kPanelW, kPanelH);
    cl->end_render_pass();
    cl->end();
    rhi::CommandList* const lists[] = {cl};
    (void)dev.submit(rhi::QueueType::Graphics, lists);
    dev.end_frame();
    dev.destroy_command_list(cl);
    state = rhi::ResourceState::RenderTarget;
    const std::vector<std::uint8_t> px = read_rgba8(dev, target, state);
    const std::size_t at = (static_cast<std::size_t>(kPanelH / 2) * kPanelW + kPanelW / 2) * 4;
    return {px[at], px[at + 1], px[at + 2], px[at + 3]};
}
}  // namespace

// A batch whose texture key the canvas knows under no texture draws the magenta error texture, never white, and reports the key once.
JAGE_TEST(render, a_batch_whose_texture_key_is_unknown_draws_the_error_texture_and_reports_the_key_once) {
    std::unique_ptr<rhi::Device> dev = jage::test::create_native_device("ui-tests", false, "UI rendering");
    if (dev == nullptr) return;
    UnknownKeyLines seen;
    seen.before = jage::core::diagnostic_sink(&seen.before_user);
    jage::core::replace_diagnostic_sink(&keep_unknown_key_lines, &seen);
    {
        ui::CanvasRenderer canvas(*dev, rhi::Format::RGBA8Unorm);
        JAGE_CHECK(canvas.valid());
        const rhi::TextureHandle target = panel_target(*dev);
        rhi::ResourceState state = rhi::ResourceState::Common;
        bool magenta = true;
        for (int f = 0; f < 3; ++f) {
            const std::array<std::uint8_t, 4> c = unknown_key_frame(*dev, canvas, target, state, 0x0BAD0001);
            std::printf("    frame %d, a key nothing knows: %u %u %u %u\n", f, c[0], c[1], c[2], c[3]);
            magenta = magenta && c[0] == 255 && c[1] == 0 && c[2] == 255 && c[3] == 255;
        }
        const std::size_t one_key = seen.lines.size();
        const std::array<std::uint8_t, 4> other = unknown_key_frame(*dev, canvas, target, state, 0x0BAD0002);
        std::printf("    lines after three frames of one key: %zu, after a second key: %zu\n", one_key, seen.lines.size());
        JAGE_CHECK(magenta && other[0] == 255 && other[1] == 0 && other[2] == 255);
        // a key whose owner says it has no picture yet draws nothing and reports nothing
        canvas.await_external_image(0x0BAD0003);
        const std::array<std::uint8_t, 4> awaited = unknown_key_frame(*dev, canvas, target, state, 0x0BAD0003);
        JAGE_CHECK(awaited[0] == 0 && awaited[1] == 0 && awaited[2] == 0 && awaited[3] == 255);
        JAGE_CHECK(one_key == 1 && seen.lines.size() == 2);
        if (seen.lines.size() == 2) JAGE_CHECK(seen.lines[0].find("000000000bad0001") != std::string::npos && seen.lines[1].find("000000000bad0002") != std::string::npos);
        dev->wait_idle();
        dev->destroy(target);
    }
    jage::core::replace_diagnostic_sink(seen.before, seen.before_user);
    dev->wait_idle();
}

// New pixels for an image already shown, over a bound smaller than the image: the frames before the last band show the old pixels, the
// one after it the new ones; a key never shown draws nothing until its first texture is recorded.
JAGE_TEST(render, a_changed_image_keeps_the_last_until_ready) {
    std::unique_ptr<rhi::Device> dev = jage::test::create_native_device("ui-tests", false, "UI rendering");
    if (dev == nullptr) return;
    {
        auto images = std::make_shared<PanelImages>();
        ui::Painter painter(load_fonts());
        painter.set_image_provider(images);
        ui::CanvasRenderer canvas(*dev, rhi::Format::RGBA8Unorm);
        JAGE_CHECK(canvas.valid());
        // 6 of the image's 8 rows a frame (32 bytes each): level 0 takes two frames, its 4, 2 and 1 texel mips follow in the second
        canvas.share_textures(std::make_shared<ui::DeviceTextures>(*dev, 6 * 8 * 4));
        canvas.register_fonts(painter.fonts());
        const rhi::TextureHandle target = panel_target(*dev);
        rhi::ResourceState state = rhi::ResourceState::Common;
        const std::size_t at = (16 * kPanelW + 24) * 4;  // a pixel of the image
        // a loading frame first: the panel's glyph rectangles go ahead of every image under the bound, so they are recorded before it
        (void)panel_frame(*dev, canvas, painter, target, state, rhi::FrameUploads::Mode::Unbounded);
        canvas.register_image(kSolidKey, 8, 8, PanelImages::solid());
        (void)panel_frame(*dev, canvas, painter, target, state, rhi::FrameUploads::Mode::Bounded);
        const std::vector<std::uint8_t> none = read_rgba8(*dev, target, state);
        const std::size_t skipped = canvas.skipped_images();
        (void)panel_frame(*dev, canvas, painter, target, state, rhi::FrameUploads::Mode::Bounded);
        const std::vector<std::uint8_t> old_pixels = read_rgba8(*dev, target, state);
        std::vector<std::uint8_t> green(8 * 8 * 4);
        for (std::size_t i = 0; i < green.size(); i += 4) { green[i] = 20; green[i + 1] = 220; green[i + 2] = 40; green[i + 3] = 255; }
        canvas.update_image(kSolidKey, 8, 8, green);
        (void)panel_frame(*dev, canvas, painter, target, state, rhi::FrameUploads::Mode::Bounded);
        const std::vector<std::uint8_t> during = read_rgba8(*dev, target, state);
        const bool pending_during = canvas.textures().pending(kSolidKey);
        (void)panel_frame(*dev, canvas, painter, target, state, rhi::FrameUploads::Mode::Bounded);
        const std::vector<std::uint8_t> after = read_rgba8(*dev, target, state);
        dev->wait_idle();
        const auto rgb = [&](const std::vector<std::uint8_t>& px) { return std::to_string(px[at]) + "," + std::to_string(px[at + 1]) + "," + std::to_string(px[at + 2]); };
        std::printf("    the image's pixel: before its first texture %s (%zu draws skipped), shown %s, while the new one is half recorded %s, after %s\n", rgb(none).c_str(), skipped,
                    rgb(old_pixels).c_str(), rgb(during).c_str(), rgb(after).c_str());
        JAGE_CHECK(skipped > 0 && none[at] == 70 && none[at + 1] == 58 && none[at + 2] == 50);
        JAGE_CHECK(pending_during && during == old_pixels && old_pixels[at] != 70);
        JAGE_CHECK(after[at + 1] > after[at] && after != old_pixels && canvas.textures().pending() == 0);
        dev->destroy(target);
    }
    dev->wait_idle();
}

namespace {
// The R8 pixels of a page texture, rows top-down.
std::vector<std::uint8_t> read_r8(rhi::Device& dev, rhi::TextureHandle t, std::uint32_t width, std::uint32_t height) {
    const std::uint32_t pitch = rhi::texture_copy_pitch(width);
    rhi::BufferDesc rb;
    rb.size = std::uint64_t{pitch} * height;
    rb.memory = rhi::MemoryKind::Readback;
    rb.usage = rhi::BufferUsage::CopyDest;
    rb.name = "page-readback";
    const rhi::BufferHandle buf = dev.create_buffer(rb);
    rhi::CommandList* cl = dev.create_command_list(rhi::QueueType::Graphics, "page-read");
    cl->begin();
    const rhi::TextureBarrier to[] = {{t, rhi::ResourceState::ShaderRead, rhi::ResourceState::CopySource}};
    cl->barrier(to, {});
    cl->copy_texture_to_buffer(t, rhi::TextureRegion{}, buf, 0, pitch);
    const rhi::TextureBarrier back[] = {{t, rhi::ResourceState::CopySource, rhi::ResourceState::ShaderRead}};
    cl->barrier(back, {});
    cl->end();
    rhi::CommandList* lists[] = {cl};
    dev.wait(rhi::QueueType::Graphics, dev.submit(rhi::QueueType::Graphics, lists));
    std::vector<std::uint8_t> out(std::size_t{width} * height);
    if (const auto* p = static_cast<const std::uint8_t*>(dev.map(buf)); p != nullptr)
        for (std::uint32_t y = 0; y < height; ++y) std::memcpy(out.data() + std::size_t{y} * width, p + std::size_t{y} * pitch, width);
    dev.unmap(buf);
    dev.destroy_command_list(cl);
    dev.destroy(buf);
    return out;
}
}  // namespace

JAGE_TEST(render, a_glyph_and_images_stay_pending_while_the_device_pauses) {
    for (const bool hang : {false, true}) {
        auto native = jage::test::try_create_native_device("ui-pause", true);
        if (!jage::test::require_graphics_device(native, "the device's pages and images")) return;
        const auto caps = native->capabilities();
        if (hang && caps.backend != rhi::Backend::Metal) return;
        rhi::testing::PausableDevice dev(std::move(native), caps);
        auto fonts = load_fonts();
        ui::DeviceTextures textures(dev);
        textures.sync_glyphs(*fonts);
        ui::TextStyle st;
        st.font_size = 16;
        st.font_family = "Roboto";
        (void)ui::layout_text("A", st, *fonts);
        fonts->settle();
        const auto refused = dev.refused_submits();
        dev.pause(hang);
        textures.sync_glyphs(*fonts);
        const std::vector<std::uint8_t> pixels(4 * 4 * 4, 255);
        textures.set_image(1, 4, 4, pixels);
        JAGE_CHECK(textures.stage_copy(2, 4, 4, pixels, false));
        textures.settle();
        JAGE_CHECK(!dev.takes_work() && dev.refused_submits() == refused && textures.glyphs_pending() && textures.pending(1) && textures.copy_pending(2));
        dev.resume();
        for (const jage::test::HangDeadline deadline; deadline.open() && !dev.takes_work();) p::sleep_ns(1'000'000);
        textures.settle();
        JAGE_CHECK(!textures.glyphs_pending() && textures.image(1).valid() && textures.image(2).valid());
        const ui::FontFace& face = fonts->face(fonts->find_family("Roboto"));
        const auto page = textures.glyph_page(face.page_key(0));
        std::vector<std::uint8_t> cpu;
        face.visit_pages([&](std::size_t i, const ui::GlyphPage& pg) { if (i == 0) cpu = pg.pixels; });
        JAGE_CHECK(!cpu.empty() && page.valid() && dev.refused_submits() == refused && read_r8(dev, page, 1024, 1024) == cpu);
        dev.wait_idle();
    }
}

// A new page reads 0 outside its glyphs, which come as their rectangles only.
JAGE_TEST(render, a_new_glyph_page_reads_zero_outside_its_glyphs_and_copies_only_their_rectangles) {
    rhi::DeviceDesc dd;
    dd.name = "ui-tests";
    dd.validation = true;
    std::unique_ptr<rhi::Device> dev = jage::test::create_native_device(dd, "the device's pages, copies and pictures");
    if (dev == nullptr) return;
    const std::uint64_t messages = rhi::validation_count_in_process().messages;
    auto fonts = load_fonts();
    {
        ui::DeviceTextures textures(*dev);
        textures.sync_glyphs(*fonts);  // the device's first look: no page yet
        ui::TextStyle st;
        st.font_size = 16;
        st.font_family = "Roboto";
        (void)ui::layout_text("Ab", st, *fonts);
        fonts->settle();
        textures.sync_glyphs(*fonts);
        textures.settle();
        const ui::FontFace& face = fonts->face(fonts->find_family("Roboto"));
        std::uint64_t want_bytes = 0;
        for (const char32_t c : {U'A', U'b'}) if (const ui::GlyphRef g = face.glyph_for_code_point(c); g.glyph != nullptr) want_bytes += std::uint64_t{g.glyph->width} * g.glyph->height;
        const rhi::TextureHandle page = textures.glyph_page(face.page_key(0));
        std::vector<std::uint8_t> cpu;
        face.visit_pages([&](std::size_t i, const ui::GlyphPage& pg) { if (i == 0) cpu = pg.pixels; });
        const std::vector<std::uint8_t> gpu = page.valid() ? read_r8(*dev, page, 1024, 1024) : std::vector<std::uint8_t>{};
        std::size_t lit = 0;
        for (const std::uint8_t v : gpu) lit += v != 0 ? 1u : 0u;
        const ui::DeviceTextures::GlyphUploads& u = textures.glyph_uploads();
        std::printf("    pages created with data %llu, cleared %llu; rectangles %llu, bytes %llu (the glyphs' %llu); texels set %zu, the page equals the CPU's: %s\n",
                    static_cast<unsigned long long>(u.pages_with_data), static_cast<unsigned long long>(u.pages_cleared), static_cast<unsigned long long>(u.rectangles), static_cast<unsigned long long>(u.bytes),
                    static_cast<unsigned long long>(want_bytes), lit, gpu == cpu ? "yes" : "no");
        JAGE_CHECK(u.pages_with_data == 0 && u.pages_cleared == 1 && u.rectangles == 2 && u.bytes == want_bytes && gpu == cpu && lit > 0 && lit <= want_bytes);
        dev->wait_idle();
    }
    JAGE_CHECK(rhi::validation_count_in_process().messages == messages);
}

// Bug: a panel's font was added again at every load of the panel, and nothing took a font back.
JAGE_TEST(render, a_font_given_a_hundred_times_is_one_face_and_goes_with_its_last_user) {
    rhi::DeviceDesc dd;
    dd.name = "ui-tests";
    dd.validation = true;
    std::unique_ptr<rhi::Device> dev = jage::test::create_native_device(dd, "the pages a font leaves behind");
    if (dev == nullptr) return;
    const std::uint64_t messages = rhi::validation_count_in_process().messages;
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(jage::platform::read_file(std::string(JAGE_UI_FIXTURES) + "/../../../assets/tests/fixtures/font/Roboto-Regular.ttf", bytes));
    auto fonts = load_fonts();
    {
        ui::DeviceTextures textures(*dev);
        std::string error;
        const std::size_t before = fonts->count(), face = fonts->hold_font("Panel", bytes, 32, error);
        for (int i = 1; i < 100; ++i) JAGE_CHECK(fonts->hold_font("Panel", bytes, 32, error) == face);
        JAGE_CHECK(face == before && fonts->count() == before + 1 && fonts->hold_font("Panel", std::span(bytes).first(64), 32, error) == static_cast<std::size_t>(-1));
        ui::TextStyle st;
        st.font_size = 16;
        st.font_family = "Panel";
        const auto shown = [&] {
            const ui::TextBlock block = ui::layout_text("Ab", st, *fonts);
            fonts->settle();
            textures.sync_glyphs(*fonts);
            textures.settle();
            textures.sync_glyphs(*fonts);
            return block.glyphs.empty() ? ~0u : block.glyphs[0].face;
        };
        JAGE_CHECK(shown() == face);
        const std::uint64_t key = fonts->face(face).page_key(0);
        const rhi::TextureHandle page = textures.glyph_page(key);
        const std::size_t pages = fonts->page_bytes();
        for (int i = 1; i < 100; ++i) (void)fonts->release_font(face);
        for (std::uint32_t i = 0; i < 2 * ui::FontSet::kFontKeptFrames; ++i) (void)fonts->drop_unheld();
        JAGE_CHECK(shown() == face && page.valid() && dev->alive(page));  // one user is left
        JAGE_CHECK(fonts->release_font(face) && !fonts->release_font(face));
        std::uint32_t frames = 1;
        while (fonts->drop_unheld() == 0 && frames < 1000) ++frames;
        const std::uint32_t next = shown();
        std::printf("    a font given 100 times: 1 face; freed %u frames after its last user, pages %zu and %zu bytes, its text draws with face %u\n", frames, pages, fonts->page_bytes(), next);
        JAGE_CHECK(frames == ui::FontSet::kFontKeptFrames && next != face && fonts->find_family("Panel") == static_cast<std::size_t>(-1));
        JAGE_CHECK(fonts->face(face).font() == nullptr && fonts->face(face).page_count() == 0 && !textures.glyph_page(key).valid() && !dev->alive(page));
        // the next font takes the place, with pages of its own
        JAGE_CHECK(fonts->hold_font("Panel", bytes, 32, error) == face && fonts->count() == before + 1 && shown() == face);
        JAGE_CHECK(textures.glyph_page(key).valid());
        dev->wait_idle();
    }
    JAGE_CHECK(rhi::validation_count_in_process().messages == messages);
}

// A face read in play fills its derived pages in bands under the bound; its text shows only whole.
JAGE_TEST(render, a_face_read_in_play_fills_its_derived_pages_in_bands_under_the_bound) {
    rhi::DeviceDesc dd;
    dd.name = "ui-tests";
    dd.validation = true;
    std::unique_ptr<rhi::Device> dev = jage::test::create_native_device(dd, "the device's pages, copies and pictures");
    if (dev == nullptr) return;
    const std::uint64_t messages = rhi::validation_count_in_process().messages;
    const std::string roboto = std::string(JAGE_UI_FIXTURES) + "/../../../assets/tests/fixtures/font/Roboto-Regular.ttf";
    auto set = std::make_shared<ui::FontSet>();
    set->set_clock(ui::GlyphClock::Wall);
    set->set_page_source([](const std::string&, const jage::assets::Font& f, const jage::core::Sha256& h, const jage::assets::GlyphPageParams& params, jage::assets::GlyphPageSet& out) {
        std::string error;
        const std::vector<std::uint16_t> list = jage::assets::glyph_set_list(f, jage::assets::glyph_font_id(h), false, {}, {});
        return jage::assets::build_glyph_pages(f, h, 0, list, params, out, error);
    });
    (void)set->add_file("Roboto", roboto, 32);
    constexpr std::uint64_t kBound = 64u << 10;
    {
        ui::DeviceTextures textures(*dev, kBound);
        textures.sync_glyphs(*set);  // the load: the face is not read yet, no page
        ui::TextStyle st;
        st.font_size = 16;
        st.font_family = "Roboto";
        JAGE_CHECK(ui::layout_text("Ahoy", st, *set).face_pending);
        set->settle();  // the face's read and its set, as a job would bring them in play
        const std::uint64_t creates_before = dev->upload_stats().creates_with_data;
        std::uint64_t most = 0, frames = 0, shown_at = 0, total = 0;
        bool whole_when_shown = true;
        for (std::uint64_t frame = 1; frame <= 64 && shown_at == 0; ++frame) {
            dev->begin_frame();
            const ui::TextBlock b = ui::layout_text("Ahoy", st, *set);
            textures.sync_glyphs(*set);
            rhi::CommandList* cl = dev->create_command_list(rhi::QueueType::Graphics, "ui-play-frame");
            cl->begin();
            const std::uint64_t bytes = textures.record(*cl, rhi::FrameUploads::Mode::Bounded);
            cl->end();
            rhi::CommandList* lists[] = {cl};
            (void)dev->submit(rhi::QueueType::Graphics, lists);
            dev->destroy_command_list(cl);
            dev->end_frame();
            most = std::max(most, bytes);
            total += bytes;
            frames = frame;
            if (b.complete(*set) && !b.glyphs.empty()) {
                shown_at = frame;
                const rhi::TextureHandle page = textures.glyph_page(set->face(0).page_key(0));
                std::vector<std::uint8_t> cpu;
                set->face(0).visit_pages([&](std::size_t i, const ui::GlyphPage& pg) { if (i == 0) cpu = pg.pixels; });
                whole_when_shown = page.valid() && read_r8(*dev, page, 1024, 1024) == cpu;
            }
        }
        const std::uint64_t creates = dev->upload_stats().creates_with_data - creates_before;
        std::printf("    the derived page in play: %llu bytes in %llu frames, at most %llu a frame (bound %llu); creates with data %llu; the text shown at frame %llu, the page whole then %d\n",
                    static_cast<unsigned long long>(total), static_cast<unsigned long long>(frames), static_cast<unsigned long long>(most), static_cast<unsigned long long>(kBound), static_cast<unsigned long long>(creates),
                    static_cast<unsigned long long>(shown_at), whole_when_shown ? 1 : 0);
        JAGE_CHECK(creates == 0 && most <= kBound && shown_at > 1 && whole_when_shown);
        dev->wait_idle();
    }
    JAGE_CHECK(rhi::validation_count_in_process().messages == messages);
}

// 300 new Han glyphs arrive in the frames their bytes need at 256 KiB a frame.
JAGE_TEST(render, three_hundred_new_glyphs_arrive_in_the_frames_their_bytes_need) {
    rhi::DeviceDesc dd;
    dd.name = "ui-tests";
    dd.validation = true;
    std::unique_ptr<rhi::Device> dev = jage::test::create_native_device(dd, "the device's pages, copies and pictures");
    if (dev == nullptr) return;
    const std::uint64_t messages = rhi::validation_count_in_process().messages;
    auto set = std::make_shared<ui::FontSet>();
    (void)set->add_file("NotoSansSC", p::join(ui::engine_font_directory(), "NotoSansSC-Regular.otf"), 32);
    std::string text;
    for (char32_t c = 0x5000; c < 0x5000 + 300; ++c) jage::text::utf8_append(text, c);
    ui::TextStyle st;
    st.font_size = 18;
    st.font_family = "NotoSansSC";
    {
        ui::DeviceTextures textures(*dev);
        textures.sync_glyphs(*set);
        (void)ui::layout_text(text, st, *set);
        set->settle();
        const ui::TextBlock b = ui::layout_text(text, st, *set);
        textures.sync_glyphs(*set);
        const std::uint64_t asked = textures.glyph_uploads().bytes;
        std::uint64_t most = 0, frames = 0, recorded = 0;
        while (set->unrecorded() != 0 && frames < 64) {
            dev->begin_frame();
            rhi::CommandList* cl = dev->create_command_list(rhi::QueueType::Graphics, "ui-play-frame");
            cl->begin();
            const std::uint64_t bytes = textures.record(*cl, rhi::FrameUploads::Mode::Bounded);
            cl->end();
            rhi::CommandList* lists[] = {cl};
            (void)dev->submit(rhi::QueueType::Graphics, lists);
            dev->destroy_command_list(cl);
            dev->end_frame();
            most = std::max(most, bytes);
            recorded += bytes;
            ++frames;
        }
        const std::uint64_t need = (asked + textures.bound() - 1) / textures.bound();
        std::printf("    %zu glyphs, their rectangles %llu bytes: %llu frames (their bytes need %llu at %llu a frame), at most %llu recorded a frame, %llu in all\n", b.glyphs.size(),
                    static_cast<unsigned long long>(asked), static_cast<unsigned long long>(frames), static_cast<unsigned long long>(need), static_cast<unsigned long long>(textures.bound()),
                    static_cast<unsigned long long>(most), static_cast<unsigned long long>(recorded));
        JAGE_CHECK(b.glyphs.size() == 300 && set->unrecorded() == 0 && b.complete(*set));
        JAGE_CHECK(recorded == asked && most <= textures.bound() && frames <= need + 1);
        dev->wait_idle();
    }
    JAGE_CHECK(rhi::validation_count_in_process().messages == messages);
}

// A glyph a settle copies is drawn by the next submit, every repeat.
JAGE_TEST(render, a_glyph_copied_by_a_settle_is_drawn_by_the_next_submit_every_time) {
    rhi::DeviceDesc dd;
    dd.name = "ui-tests";
    dd.validation = true;
    std::unique_ptr<rhi::Device> dev = jage::test::create_native_device(dd, "the device's pages, copies and pictures");
    if (dev == nullptr) return;
    const std::uint64_t messages = rhi::validation_count_in_process().messages;
    constexpr std::uint32_t kOut = 32;
    const std::string chars = "ABCDEFGHJKMNOPQRSTUVWXYZabcdeghkmnopqsuvwxyz023456789#%&@?$+";
    ui::Painter painter(load_fonts());
    {
        ui::CanvasRenderer canvas(*dev);
        canvas.register_fonts(painter.fonts());
        rhi::TextureDesc cd;
        cd.width = cd.height = kOut;
        cd.usage = rhi::TextureUsage::RenderTarget | rhi::TextureUsage::CopySource;
        cd.name = "glyph-order-target";
        const rhi::TextureHandle color = dev->create_texture(cd);
        const std::uint32_t row = kOut * 4, pitch = rhi::texture_copy_pitch(row);
        rhi::BufferDesc rb;
        rb.size = std::uint64_t{pitch} * kOut;
        rb.memory = rhi::MemoryKind::Readback;
        rb.usage = rhi::BufferUsage::CopyDest;
        rb.name = "glyph-order-readback";
        const rhi::BufferHandle readback = dev->create_buffer(rb);
        rhi::CommandList* cl = dev->create_command_list(rhi::QueueType::Graphics, "glyph-order");
        rhi::ResourceState state = rhi::ResourceState::Common;
        std::size_t shown = 0, repeats = 0;
        for (const char c : chars) {
            ++repeats;
            ui::Document doc;
            JAGE_CHECK(doc.load_markup(std::string("<UI><Label text=\"") + c + "\" style=\"font-family: Roboto; font-size: 24px; color: #ffffff\"/></UI>"));
            doc.set_measure(painter.measure());
            doc.set_size(static_cast<float>(kOut), static_cast<float>(kOut));
            (void)doc.update();
            painter.fonts().settle();  // a fixed clock settles before the paint
            ui::DrawList list;
            painter.paint(doc, list);
            canvas.sync_fonts();
            canvas.textures().settle();  // the rectangle's copy: its own submit
            dev->begin_frame();
            canvas.begin_frame();
            cl->begin();
            const rhi::TextureBarrier to_rt[] = {{color, state, rhi::ResourceState::RenderTarget}};
            cl->barrier(to_rt, {});
            rhi::RenderPassDesc rp;
            rp.name = "glyph-order";
            rp.color_count = 1;
            rp.colors[0].texture = color;
            rp.colors[0].clear[0] = rp.colors[0].clear[1] = rp.colors[0].clear[2] = 0;
            cl->begin_render_pass(rp);
            canvas.render(list, *cl, kOut, kOut, kOut, kOut);
            cl->end_render_pass();
            const rhi::TextureBarrier to_copy[] = {{color, rhi::ResourceState::RenderTarget, rhi::ResourceState::CopySource}};
            cl->barrier(to_copy, {});
            cl->copy_texture_to_buffer(color, rhi::TextureRegion{}, readback, 0, pitch);
            cl->end();
            rhi::CommandList* lists[] = {cl};
            dev->wait(rhi::QueueType::Graphics, dev->submit(rhi::QueueType::Graphics, lists));
            state = rhi::ResourceState::CopySource;
            std::size_t lit = 0;
            if (const auto* px = static_cast<const std::uint8_t*>(dev->map(readback)); px != nullptr)
                for (std::uint32_t y = 0; y < kOut; ++y) for (std::uint32_t x = 0; x < kOut; ++x) lit += px[std::size_t{y} * pitch + std::size_t{x} * 4] > 160 ? 1u : 0u;
            dev->unmap(readback);
            dev->end_frame();
            if (lit >= 6) ++shown;
        }
        dev->wait_idle();
        const std::uint64_t layer = rhi::validation_count_in_process().messages - messages;
        const ui::DeviceTextures::GlyphUploads& u = canvas.textures().glyph_uploads();
        std::printf("    %s: a new glyph each repeat, copied by a settle and drawn by the next submit: shown %zu of %zu; rectangles %llu, pages cleared %llu; validation messages %llu\n",
                    std::string(rhi::backend_name(dev->capabilities().backend)).c_str(), shown, repeats, static_cast<unsigned long long>(u.rectangles), static_cast<unsigned long long>(u.pages_cleared),
                    static_cast<unsigned long long>(layer));
        JAGE_CHECK(repeats == 60 && shown == repeats && u.rectangles == repeats && layer == 0);
        dev->destroy_command_list(cl);
        dev->destroy(readback);
        dev->destroy(color);
    }
}

// A picture draws from its device's shared UI textures and keeps no feed of its own.
JAGE_TEST(render, a_picture_draws_from_the_shared_textures_of_its_device) {
    rhi::DeviceDesc dd;
    dd.name = "ui-tests";
    std::unique_ptr<rhi::Device> dev = jage::test::create_native_device(dd, "the device's pages, copies and pictures");
    if (dev == nullptr) return;
    ui::Painter painter(load_fonts());
    auto shared = std::make_shared<ui::DeviceTextures>(*dev);
    shared->sync_glyphs(painter.fonts());  // the screen's first look
    ui::Document doc;
    JAGE_CHECK(doc.load_markup(R"(<UI><Label text="W" style="font-family: Roboto; font-size: 24px; color: #ffffff"/></UI>)"));
    std::vector<std::uint8_t> pixels;
    std::string error;
    JAGE_CHECK(ui::render_document_to_image(*dev, doc, painter, 32, 32, pixels, error, ui::Color::rgba(0, 0, 0, 1), nullptr, 1, shared));
    std::size_t lit = 0;
    for (std::size_t i = 0; i + 3 < pixels.size(); i += 4) lit += pixels[i] > 160 ? 1u : 0u;
    const ui::DeviceTextures::GlyphUploads& u = shared->glyph_uploads();
    const ui::GlyphRef w = painter.fonts().face(painter.fonts().find_family("Roboto")).glyph_for_code_point(U'W');
    std::printf("    the picture: %zu lit pixels; shared textures: pages with data %llu, cleared %llu, rectangles %llu; ready through %llu (W's change %llu)\n", lit,
                static_cast<unsigned long long>(u.pages_with_data), static_cast<unsigned long long>(u.pages_cleared), static_cast<unsigned long long>(u.rectangles),
                static_cast<unsigned long long>(painter.fonts().ready_seq()), static_cast<unsigned long long>(w.seq));
    JAGE_CHECK(lit > 10 && u.pages_with_data == 0 && u.pages_cleared == 1 && u.rectangles == 1 && painter.fonts().ready_seq() >= w.seq);
    dev->wait_idle();
}

// Two canvases of a device and its font set: one texture a letter page and a prebuilt atlas, each letter copied once.
JAGE_TEST(render, two_canvases_upload_a_letter_page_once) {
    rhi::DeviceDesc dd;
    dd.name = "ui-tests";
    std::unique_ptr<rhi::Device> dev = jage::test::create_native_device(dd, "the device's letter pages");
    if (dev == nullptr) return;
    jage::assets::FontAtlas atlas;
    atlas.width = 8; atlas.height = 8;
    atlas.pixel_size = 8; atlas.radius = 2;
    atlas.ascender = 6; atlas.descender = -2;
    atlas.glyphs = {{'I', 1, 0, 0, 8, 8, 0, 6, 8}};
    atlas.pixels.assign(64, 200);
    const std::shared_ptr<ui::FontSet> fonts = load_fonts();
    const std::size_t prebuilt = fonts->add("Prebuilt", std::move(atlas));
    {
        ui::CanvasRenderer screen(*dev, rhi::Format::BGRA8Unorm), linear(*dev, rhi::Format::RGBA16Float);
        linear.share_textures(screen.shared_textures());
        screen.register_fonts(*fonts);
        linear.register_fonts(*fonts);
        ui::TextStyle st;
        st.font_family = "Roboto";
        st.font_size = 20;
        (void)settled_layout("Sign", st, *fonts);
        screen.sync_fonts();
        linear.sync_fonts();
        screen.textures().settle();
        const ui::DeviceTextures::GlyphUploads& u = screen.textures().glyph_uploads();
        std::printf("    two canvases: %llu pages made, %llu letters copied, %llu atlases made\n", static_cast<unsigned long long>(u.pages_with_data + u.pages_cleared),
                    static_cast<unsigned long long>(u.rectangles), static_cast<unsigned long long>(u.atlases));
        JAGE_CHECK(u.pages_with_data + u.pages_cleared == 1 && u.rectangles == 4 && u.atlases == 1);
        JAGE_CHECK(linear.textures().glyph_page(fonts->face(prebuilt).texture_key).valid());
        dev->wait_idle();
    }
    dev->wait_idle();
}

// Three backings with their texts are one draw: the plain quads take the letter page's batch.
JAGE_TEST(canvas, solid_quads_join_the_current_batch) {
    const std::shared_ptr<ui::FontSet> fonts = load_fonts();
    ui::TextStyle st;
    st.font_family = "Roboto";
    st.font_size = 16;
    const ui::TextBlock text = settled_layout("Open", st, *fonts);
    const ui::Color white = ui::Color::rgba(1, 1, 1, 1);
    const float radii[4] = {3, 3, 3, 3};
    ui::DrawList list;
    for (int i = 0; i < 3; ++i) {
        list.rect(ui::Rect{0, 20.0f * static_cast<float>(i), 60, 18}, ui::Color::rgba(0, 0, 0, 0.5f), i == 1 ? radii : nullptr);
        list.text(text, *fonts, 4, 20.0f * static_cast<float>(i), white, st.font_size);
    }
    JAGE_CHECK(!text.glyphs.empty() && list.batches().size() == 1 && list.batches()[0].texture != 0 && list.batches()[0].untextured);
    JAGE_CHECK(list.triangle_count() == 2 * (3 + 3 * text.glyphs.size()));
}

// A derived page and a glyph placed on it before the device's next sync: the page's band holds the glyph, its rectangle is not copied again.
JAGE_TEST(render, a_rectangle_already_in_a_derived_pages_band_is_not_copied_again) {
    rhi::DeviceDesc dd;
    dd.name = "ui-tests";
    std::unique_ptr<rhi::Device> dev = jage::test::create_native_device(dd, "the device's pages, copies and pictures");
    if (dev == nullptr) return;
    std::vector<std::uint8_t> bytes;
    std::string error;
    JAGE_CHECK(p::read_file(std::string(JAGE_UI_FIXTURES) + "/../../../assets/tests/fixtures/font/Roboto-Regular.ttf", bytes));
    auto font = std::make_shared<jage::assets::Font>();
    JAGE_CHECK(font->load(bytes, error));
    ui::FontSet set;
    set.set_clock(ui::GlyphClock::Fixed);
    const std::size_t face = set.add_font("Roboto", font, 32);
    std::uint64_t band_bytes = 0, rectangles = 0, cleared = 0;
    {
        ui::DeviceTextures textures(*dev);
        textures.sync_glyphs(set);  // the device sees the set before its pages
        const jage::core::Sha256 hash = jage::core::sha256(bytes);
        jage::assets::GlyphPageSet pages;
        JAGE_CHECK(jage::assets::build_glyph_pages(*font, hash, 0, jage::assets::glyph_set_list(*font, jage::assets::glyph_font_id(hash), false, {}, {}), {}, pages, error) && set.face(face).adopt_pages(pages, error));
        ui::TextStyle st;
        st.font_size = 20;
        st.font_family = "Roboto";
        (void)settled_layout("\xC4\x80", st, set);  // U+0100: outside the set, placed on its derived page
        const ui::DeviceTextures::GlyphUploads before = textures.glyph_uploads();
        textures.sync_glyphs(set);
        const ui::DeviceTextures::GlyphUploads after = textures.glyph_uploads();
        band_bytes = after.bytes - before.bytes;
        rectangles = after.rectangles - before.rectangles;
        cleared = after.pages_cleared - before.pages_cleared;
        textures.settle();
        dev->wait_idle();
    }
    std::printf("    a derived page with a glyph placed after it: %llu page cleared, %llu band bytes, %llu rectangles copied\n", static_cast<unsigned long long>(cleared), static_cast<unsigned long long>(band_bytes),
                static_cast<unsigned long long>(rectangles));
    JAGE_CHECK(cleared == 1 && band_bytes > 0 && rectangles == 0);
}

// A set cut at the page caps: its glyphs come from the pages, a glyph the cut left out is rasterised on demand and drawn.
JAGE_TEST(text_layout, a_glyph_a_capped_set_left_out_is_rasterised_on_demand) {
    std::vector<std::uint8_t> bytes;
    std::string error;
    JAGE_CHECK(p::read_file(p::join(ui::engine_font_directory(), "NotoSansSC-Regular.otf"), bytes));
    auto font = std::make_shared<jage::assets::Font>();
    JAGE_CHECK(font->load(bytes, error));
    std::vector<std::uint16_t> list;
    std::u32string chars;
    for (char32_t c = 0x4E00; list.size() < 12000 && c < 0x9FA6; ++c)
        if (const std::uint16_t g = font->glyph_index(static_cast<std::uint32_t>(c)); g != 0) { list.push_back(g); chars.push_back(c); }
    std::vector<std::size_t> order(list.size());
    for (std::size_t i = 0; i < order.size(); ++i) order[i] = i;
    std::sort(order.begin(), order.end(), [&](std::size_t x, std::size_t y) { return list[x] < list[y]; });
    std::vector<std::uint16_t> ascending;
    for (const std::size_t i : order) ascending.push_back(list[i]);
    ascending.erase(std::unique(ascending.begin(), ascending.end()), ascending.end());
    jage::assets::GlyphPageSet pages;
    JAGE_CHECK(jage::assets::build_glyph_pages(*font, jage::core::sha256(bytes), 0, ascending, {}, pages, error) && pages.records.size() < ascending.size());
    const std::uint16_t left_out = ascending.back();
    char32_t cp = 0;
    for (std::size_t i = 0; i < list.size(); ++i) if (list[i] == left_out) cp = chars[i];
    ui::FontSet set;
    set.set_clock(ui::GlyphClock::Fixed);
    const std::size_t face = set.add_font("NotoSansSC", font, 32);
    JAGE_CHECK(set.face(face).adopt_pages(pages, error));
    std::string text;
    jage::text::utf8_append(text, cp);
    ui::TextStyle st;
    st.font_size = 20;
    st.font_family = "NotoSansSC";
    const ui::TextBlock block = settled_layout(text, st, set);
    std::size_t drawn = 0;
    for (const ui::GlyphQuad& q : block.glyphs) drawn += !q.pending && q.w > 0 ? 1u : 0u;
    std::printf("    %zu Han glyphs listed, %zu taken by 16 pages; U+%04X left out: %zu quad drawn, %llu rasterised on demand\n", ascending.size(), pages.records.size(), static_cast<unsigned>(cp), drawn,
                static_cast<unsigned long long>(set.stats().rasterised_inline));
    JAGE_CHECK(cp != 0 && drawn == 1 && set.stats().rasterised_inline == 1);
}

// Recorded pen stroke rendered with pressure-driven stroke width and eraser end inside a ScrollView.
JAGE_TEST(render, pen_pressure_and_eraser_stroke_matches_the_reference_image) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("ui-pen-test", false, "pen pressure stroke reference image");
    if (dev == nullptr) return;
    constexpr std::uint32_t kWidth = 256, kHeight = 96;
    const ui::Color kBg = ui::Color::rgba(244.0f / 255.0f, 240.0f / 255.0f, 232.0f / 255.0f, 1.0f);
    const ui::Color kInk = ui::Color::rgba(16.0f / 255.0f, 48.0f / 255.0f, 96.0f / 255.0f, 1.0f);

    ui::Document doc;
    JAGE_CHECK(doc.load_markup(
        R"(<UI><ScrollView name="sv" style="position: absolute; left: 0px; top: 0px; width: 256px; height: 96px"><VisualElement name="canvas" style="width: 256px; height: 200px"/></ScrollView></UI>)"));
    doc.set_size(static_cast<float>(kWidth), static_cast<float>(kHeight));
    doc.update();

    ui::Element* sv = doc.find("sv");
    ui::Element* canvas = doc.find("canvas");
    JAGE_CHECK(sv != nullptr && canvas != nullptr);
    if (sv == nullptr || canvas == nullptr) return;

    struct Segment { float x0, x1, y, pressure; bool eraser; };
    struct Active { bool down = false; float x = 0, y = 0; };
    std::vector<Segment> segments;
    Active active;

    canvas->on_pointer_bubble = [&](ui::Element& el, ui::PointerEventRef& ev) {
        if (ev.pointer_type != ui::PointerType::Pen) return;
        if (ev.kind == "down") {
            (void)doc.capture_pointer(el, ev.pointer_id);
            active = {true, ev.x, ev.y};
        } else if (ev.kind == "move" && active.down) {
            segments.push_back(Segment{active.x, ev.x, ev.y, ev.pressure, ev.eraser});
            active.x = ev.x;
            active.y = ev.y;
        } else if (ev.kind == "up" || ev.kind == "cancel") {
            active.down = false;
            doc.release_pointer(el, ev.pointer_id);
        }
    };
    canvas->on_paint = [&](ui::Element&, ui::DrawList& list, const ui::Rect&) {
        list.rect(ui::Rect{0.0f, 0.0f, static_cast<float>(kWidth), static_cast<float>(kHeight)}, kBg);
        for (const Segment& seg : segments) {
            const int half_px = std::max(1, static_cast<int>(std::lround(1.0f + seg.pressure * 15.0f)));
            const int x0 = static_cast<int>(std::lround(std::min(seg.x0, seg.x1)));
            const int x1 = static_cast<int>(std::lround(std::max(seg.x0, seg.x1)));
            const int cy = static_cast<int>(std::lround(seg.y));
            list.rect(ui::Rect{static_cast<float>(x0), static_cast<float>(cy - half_px),
                               static_cast<float>(std::max(1, x1 - x0)), static_cast<float>(2 * half_px)},
                      seg.eraser ? kBg : kInk);
        }
    };

    std::vector<p::Event> polled;
    p::reset_injected_input();
    (void)p::poll_events(polled);
    const auto send_sample = [&](p::TouchPhase phase, float x, float y, float pressure, bool eraser) {
        p::PenInput in;
        in.id = 7u;
        in.phase = phase;
        in.x = x;
        in.y = y;
        in.pressure = pressure;
        in.eraser = eraser;
        in.in_range = true;
        p::inject_pen(0, in);
    };
    send_sample(p::TouchPhase::Began, 20.0f, 48.0f, 0.15f, false);
    send_sample(p::TouchPhase::Moved, 60.0f, 48.0f, 0.15f, false);
    send_sample(p::TouchPhase::Moved, 100.0f, 48.0f, 0.50f, false);
    send_sample(p::TouchPhase::Moved, 140.0f, 48.0f, 0.90f, false);
    send_sample(p::TouchPhase::Moved, 180.0f, 48.0f, 0.90f, false);
    send_sample(p::TouchPhase::Moved, 220.0f, 48.0f, 0.30f, false);
    send_sample(p::TouchPhase::Ended, 220.0f, 48.0f, 0.0f, false);
    send_sample(p::TouchPhase::Began, 120.0f, 48.0f, 1.00f, true);
    send_sample(p::TouchPhase::Moved, 160.0f, 48.0f, 1.00f, true);
    send_sample(p::TouchPhase::Ended, 160.0f, 48.0f, 0.0f, true);
    (void)p::poll_events(polled);
    for (const p::Event& e : polled) {
        if (e.pointer_kind != p::PointerKind::Pen) continue;
        ui::PointerEvent pe;
        pe.x = e.x;
        pe.y = e.y;
        pe.pointer_id = e.touch + 1u;
        pe.touch = true;
        pe.button = ui::PointerButton::Left;
        pe.pressure = e.pressure;
        pe.radius = e.radius;
        pe.tilt_x = e.tilt_x;
        pe.tilt_y = e.tilt_y;
        pe.pointer_type = ui::PointerType::Pen;
        pe.eraser = e.eraser;
        if (e.type == p::EventType::TouchBegan) doc.pointer_down(pe);
        else if (e.type == p::EventType::TouchMoved) doc.pointer_move(pe);
        else if (e.type == p::EventType::TouchEnded) doc.pointer_up(pe);
    }
    p::reset_injected_input();
    (void)p::poll_events(polled);
    JAGE_CHECK(segments.size() == 6 && sv->box().scroll_y == 0.0f);

    ui::Painter painter(load_fonts());
    std::vector<std::uint8_t> pixels;
    std::string error;
    JAGE_CHECK(ui::render_document_to_image(*dev, doc, painter, kWidth, kHeight, pixels, error, kBg));
    JAGE_CHECK(pixels.size() == kWidth * kHeight * 4u);
    if (pixels.size() != kWidth * kHeight * 4u) return;

    const auto ink_rows = [&](std::uint32_t x) {
        std::uint32_t count = 0;
        for (std::uint32_t y = 0; y < kHeight; ++y) {
            const std::size_t o = (static_cast<std::size_t>(y) * kWidth + x) * 4u;
            if (pixels[o] < 60 && pixels[o + 2] > 60) ++count;
        }
        return count;
    };
    const std::uint32_t h_thin = ink_rows(40);
    const std::uint32_t h_mid = ink_rows(80);
    const std::uint32_t h_thick = ink_rows(110);
    const std::uint32_t h_erased = ink_rows(140);
    const std::uint32_t h_after = ink_rows(170);
    const std::uint32_t h_tail = ink_rows(200);
    JAGE_CHECK(h_thin == 6 && h_mid == 18 && h_thick == 30 && h_erased == 0 && h_after == 30 && h_tail == 12);

    const std::string ref_file = std::string(JAGE_UI_REFS) + "/pen-pressure-stroke.rgba";
    std::vector<std::uint8_t> ref;
    const jage::rhi::Backend backend = dev->capabilities().backend;
    const jage::test::ReferenceLoad loaded = jage::test::load_reference(ref_file, pixels, ref, backend == jage::rhi::Backend::Metal);
    JAGE_CHECK(static_cast<bool>(loaded) || loaded.outcome == jage::test::ReferenceOutcome::Written);
    if (loaded) {
        const std::size_t diff = jage::rhi::compare_reference(pixels, ref, 1);
        if (diff != 0) jage::test::keep_actual(ref_file, pixels);
        JAGE_CHECK(diff == 0);
    }
    dev->wait_idle();
}

// Each corner of a fill, a border and a clipped child takes its own radius (0, 4, 8, 12), and radii too large for a side scale as CSS does.
JAGE_TEST(render, each_corner_takes_its_own_radius_in_fill_border_and_child_clip) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("ui-tests", false, "per-corner radii reference image");
    if (dev == nullptr) return;
    ui::Painter painter(load_fonts());
    ui::Document doc;
    JAGE_CHECK(doc.load_markup(
        "<UI>"
        "<VisualElement style=\"position: absolute; left: 4px; top: 4px; width: 60px; height: 40px; background-color: rgb(40, 120, 200); border-radius: 0px 4px 8px 12px\"/>"
        "<VisualElement style=\"position: absolute; left: 72px; top: 4px; width: 60px; height: 40px; background-color: rgb(40, 120, 200); border-radius: 0px 4px 8px 12px; border-width: 2px 6px 2px 6px; border-color: rgb(220, 180, 40)\"/>"
        "<VisualElement style=\"position: absolute; left: 140px; top: 4px; width: 60px; height: 40px; border-top-left-radius: 0px; border-top-right-radius: 4px; border-bottom-right-radius: 8px; border-bottom-left-radius: 12px; overflow: hidden\">"
        "  <VisualElement style=\"width: 100%; height: 100%; background-color: rgb(220, 40, 40)\"/>"
        "</VisualElement>"
        "<VisualElement style=\"position: absolute; left: 208px; top: 4px; width: 100px; height: 40px; background-color: rgb(40, 120, 200); border-radius: 20px 40px 40px 20px\"/>"
        "</UI>"));
    constexpr std::uint32_t W = 312, H = 48;
    std::vector<std::uint8_t> px;
    std::string error;
    JAGE_CHECK(ui::render_document_to_image(*dev, doc, painter, W, H, px, error, ui::Color::rgba(0, 0, 0, 1)));
    if (px.size() != static_cast<std::size_t>(W) * H * 4) { JAGE_CHECK(false); return; }
    auto at = [&](int x, int y) { const std::size_t i = (static_cast<std::size_t>(y) * W + static_cast<std::size_t>(x)) * 4; return std::array<int, 3>{px[i], px[i + 1], px[i + 2]}; };
    auto is_clear = [&](int x, int y) { const auto c = at(x, y); return c[0] < 10 && c[1] < 10 && c[2] < 10; };
    auto is_blue = [&](int x, int y) { const auto c = at(x, y); return c[2] > 170 && c[0] < 70; };
    auto is_gold = [&](int x, int y) { const auto c = at(x, y); return c[0] > 190 && c[1] > 150 && c[2] < 70; };
    auto is_red = [&](int x, int y) { const auto c = at(x, y); return c[0] > 190 && c[1] < 70 && c[2] < 70; };
    // the fill: top-left sharp, then 4, 8 and 12
    JAGE_CHECK(is_blue(4, 4));
    JAGE_CHECK(is_clear(63, 4) && is_blue(61, 6));
    JAGE_CHECK(is_clear(62, 42) && is_blue(60, 40));
    JAGE_CHECK(is_clear(6, 41) && is_blue(9, 38));
    // the border of widths 2 6 2 6 follows the same outer corners
    JAGE_CHECK(is_gold(72, 4) && is_blue(79, 7));
    JAGE_CHECK(is_clear(131, 4) && is_gold(129, 6));
    JAGE_CHECK(is_clear(130, 42) && is_gold(128, 40));
    JAGE_CHECK(is_clear(74, 41) && is_gold(77, 38));
    // its bottom-left inner corner is an ellipse of radii 6 and 10 about (84, 32)
    JAGE_CHECK(is_gold(79, 40) && is_blue(82, 39));
    // the child is clipped to the longhand radii 0, 4, 8, 12
    JAGE_CHECK(is_red(140, 4));
    JAGE_CHECK(is_clear(199, 4) && is_red(197, 6));
    JAGE_CHECK(is_clear(198, 42) && is_red(196, 40));
    JAGE_CHECK(is_clear(142, 41) && is_red(145, 38));
    // 20 40 40 20 on a 40 px high box: the right side's 80 px scale all four by 0.5, so the left corners are 10, not 20
    JAGE_CHECK(is_blue(211, 7) && is_blue(211, 40) && is_clear(209, 5));
    JAGE_CHECK(is_clear(306, 6) && is_blue(300, 10) && is_clear(306, 41) && is_blue(300, 37));
    // the whole picture against the backend's file, D3D12's and Vulkan's own when they have one
    const jage::rhi::Backend backend = dev->capabilities().backend;
    const std::string ref_file = reference_file("corner-radii", backend, false);
    const std::string_view suffix = jage::rhi::reference_suffix(backend);
    const bool shared = !suffix.empty() && !ref_file.ends_with(std::string(suffix) + ".rgba");
    std::vector<std::uint8_t> ref;
    const jage::test::ReferenceLoad loaded = jage::test::load_reference(ref_file, px, ref, !shared);
    JAGE_CHECK(static_cast<bool>(loaded) || loaded.outcome == jage::test::ReferenceOutcome::Written);
    if (loaded) {
        const std::size_t diff = jage::rhi::compare_reference(px, ref, 2);
        if (diff != 0) { std::printf("    corner-radii: %zu bytes differ\n", diff); jage::test::keep_actual(ref_file, px); }
        JAGE_CHECK(diff == 0);
    }
    dev->wait_idle();
}

namespace {
struct ClipWarnings {
    std::vector<std::string> lines;
    static void sink(const jage::core::Diagnostic& d, void* user) {
        if (d.severity == jage::core::Severity::Warning) static_cast<ClipWarnings*>(user)->lines.emplace_back(d.message);
    }
};

// The warnings of two paints of the markup, which a rounded clip the canvas cannot keep raises once per element.
std::vector<std::string> clip_warnings_of(const char* markup) {
    ui::Painter painter(load_fonts());
    ui::Document doc;
    JAGE_CHECK(doc.load_markup(markup));
    doc.set_size(120, 120);
    doc.set_measure(painter.measure());
    JAGE_CHECK(doc.update());
    ClipWarnings cap;
    void* old_user = nullptr;
    const jage::core::DiagnosticSink old = jage::core::diagnostic_sink(&old_user);
    jage::core::replace_diagnostic_sink(&ClipWarnings::sink, &cap);
    ui::DrawList list;
    painter.paint(doc, list);
    list.clear();
    painter.paint(doc, list);
    jage::core::replace_diagnostic_sink(old, old_user);
    for (const std::string& l : cap.lines) std::printf("    %s\n", l.c_str());
    return cap.lines;
}
}  // namespace

// The canvas keeps two rounded clips at once: a third nested one drops the outermost and warns once, naming the element.
JAGE_TEST(canvas, a_third_nested_rounded_clip_warns_once_naming_the_element) {
    const std::vector<std::string> lines = clip_warnings_of(
        "<UI>"
        "<VisualElement name=\"outer\" style=\"width: 100px; height: 100px; border-radius: 10px; overflow: hidden\">"
        "  <VisualElement name=\"mid\" style=\"width: 80px; height: 80px; border-radius: 8px; overflow: hidden\">"
        "    <VisualElement name=\"inner3\" style=\"width: 60px; height: 60px; border-radius: 6px; overflow: hidden\">"
        "      <VisualElement style=\"width: 60px; height: 60px; background-color: #ff0000\"/>"
        "    </VisualElement>"
        "  </VisualElement>"
        "</VisualElement>"
        "</UI>");
    JAGE_CHECK(lines.size() == 1 && lines[0].find("'inner3'") != std::string::npos);
}

// A rotated element clips its children to its rectangle's bounds without the rounding and warns once, naming the element.
JAGE_TEST(canvas, a_rotated_rounded_clip_warns_once_naming_the_element) {
    const std::vector<std::string> lines = clip_warnings_of(
        "<UI>"
        "<VisualElement name=\"tilted\" style=\"width: 80px; height: 80px; border-radius: 12px; overflow: hidden; rotate: 20deg\">"
        "  <VisualElement style=\"width: 80px; height: 80px; background-color: #00ff00\"/>"
        "</VisualElement>"
        "</UI>");
    JAGE_CHECK(lines.size() == 1 && lines[0].find("'tilted'") != std::string::npos);
}


namespace {
struct TextPlacementMeasure {
    float got_y = 0, content_top = 0, inner_h = 0, blk_h = 0, glyph_y = 0;
    ui::VerticalAlign va = ui::VerticalAlign::Top;
    ui::Rect pad_box{};
    ui::Scissor text_scissor{};
    bool found_text_batch = false;
};

TextPlacementMeasure measure_text_placement(const std::shared_ptr<ui::FontSet>& fonts, const char* markup, const char* id) {
    TextPlacementMeasure out;
    ui::Painter painter(fonts);
    ui::Document doc;
    JAGE_CHECK(doc.load_markup(markup));
    doc.set_size(200, 120);
    doc.set_measure(painter.measure());
    JAGE_CHECK(doc.update());
    fonts->settle();
    ui::DrawList list;
    painter.paint(doc, list);
    fonts->settle();
    list.clear();
    painter.paint(doc, list);
    const ui::Element* el = doc.find(id);
    JAGE_CHECK(el != nullptr);
    if (el == nullptr) return out;
    const ui::ComputedStyle& st = el->style();
    const ui::Rect& r = el->box().world;
    out.va = st.vertical_align;
    out.pad_box = ui::Rect{r.x + st.border_width[3], r.y + st.border_width[0], std::max(0.0f, r.width - st.border_width[1] - st.border_width[3]), std::max(0.0f, r.height - st.border_width[0] - st.border_width[2])};
    out.content_top = r.y + st.padding[0] + st.border_width[0];
    out.inner_h = std::max(0.0f, r.height - st.vertical_padding_border());
    const float inner_w = std::max(0.0f, r.width - st.horizontal_padding_border());
    ui::TextBlock blk = ui::layout_text(el->text(), painter.text_style_of(*el, inner_w), *fonts);
    fonts->settle();
    (void)ui::fill_pending(blk, *fonts);
    JAGE_CHECK(!blk.glyphs.empty());
    out.blk_h = blk.height;
    out.glyph_y = blk.glyphs.empty() ? 0.0f : blk.glyphs[0].y;
    for (const ui::DrawBatch& b : list.batches()) {
        for (std::uint32_t i = 0; i < b.index_count && !out.found_text_batch; ++i) {  // plain quads may lead the batch
            const ui::CanvasVertex& v = list.vertices()[list.indices()[b.first_index + i]];
            if (v.mode != static_cast<std::uint32_t>(ui::DrawMode::Text) && v.mode != static_cast<std::uint32_t>(ui::DrawMode::Image)) continue;
            out.got_y = v.y;
            out.text_scissor = b.scissor;
            out.found_text_batch = true;
        }
        if (out.found_text_batch) break;
    }
    return out;
}
}  // namespace

// Single-line vertical-align centres (and bottom-aligns) blocks taller than their content box with a negative offset, keeping overflow: hidden clipped to the padding box.
JAGE_TEST(canvas, vertical_align_centres_single_line_taller_than_its_box) {
    const std::shared_ptr<ui::FontSet> fonts = load_fonts();

    // 26 px Button with 21 px type, 1/3 px border and 2.75 px padding-top: line box taller than 19.25 px content centres with negative offset.
    const TextPlacementMeasure arrow = measure_text_placement(
        fonts,
        "<UI><Button name=\"arrow\" text=\"A\" style=\"width: 46px; height: 26px; border-top-width: 1px; border-bottom-width: 3px; padding-top: 2.75px; padding-bottom: 0px; padding-left: 0px; padding-right: 0px; font-size: 21px; line-height: normal\"/></UI>",
        "arrow");
    const float arrow_offset = (arrow.got_y - arrow.glyph_y) - arrow.content_top;
    const float want_arrow_offset = (arrow.inner_h - arrow.blk_h) / 2.0f;
    std::printf("    arrow 26px/21px: inner_h=%.2f blk_h=%.2f offset=%.3f want=%.3f\n",
                static_cast<double>(arrow.inner_h), static_cast<double>(arrow.blk_h), static_cast<double>(arrow_offset), static_cast<double>(want_arrow_offset));
    JAGE_CHECK(arrow.found_text_batch && arrow.blk_h > arrow.inner_h && want_arrow_offset < -3.0f);
    JAGE_CHECK(std::abs(arrow_offset - want_arrow_offset) < 1e-3f);

    // Same taller centred line in an overflow: hidden element stays clipped to the padding box.
    const TextPlacementMeasure clipped = measure_text_placement(
        fonts,
        "<UI><Button name=\"arrow_clip\" text=\"A\" style=\"width: 46px; height: 26px; border-top-width: 1px; border-bottom-width: 3px; border-left-width: 2px; border-right-width: 2px; padding-top: 2.75px; padding-bottom: 0px; padding-left: 0px; padding-right: 0px; font-size: 21px; line-height: normal; overflow: hidden\"/></UI>",
        "arrow_clip");
    const float clipped_offset = (clipped.got_y - clipped.glyph_y) - clipped.content_top;
    std::printf("    arrow overflow:hidden: offset=%.3f scissor=(%d,%d %ux%u)\n",
                static_cast<double>(clipped_offset), clipped.text_scissor.x, clipped.text_scissor.y, clipped.text_scissor.width, clipped.text_scissor.height);
    JAGE_CHECK(clipped.found_text_batch && std::abs(clipped_offset - want_arrow_offset) < 1e-3f);
    JAGE_CHECK(clipped.text_scissor.x == static_cast<std::int32_t>(clipped.pad_box.x) && clipped.text_scissor.y == static_cast<std::int32_t>(clipped.pad_box.y) && clipped.text_scissor.width == 42 && clipped.text_scissor.height == 22);

    // Bottom-aligned single line taller than its box also allows a negative offset so its bottom aligns with the box bottom.
    const TextPlacementMeasure bot = measure_text_placement(
        fonts,
        "<UI><Label name=\"bot\" text=\"A\" style=\"width: 46px; height: 16px; padding: 0px; font-size: 21px; vertical-align: bottom\"/></UI>",
        "bot");
    const float bot_offset = (bot.got_y - bot.glyph_y) - bot.content_top;
    const float want_bot_offset = bot.inner_h - bot.blk_h;
    std::printf("    bottom 16px/21px: inner_h=%.2f blk_h=%.2f offset=%.3f want=%.3f\n",
                static_cast<double>(bot.inner_h), static_cast<double>(bot.blk_h), static_cast<double>(bot_offset), static_cast<double>(want_bot_offset));
    JAGE_CHECK(bot.found_text_batch && bot.blk_h > bot.inner_h && std::abs(bot_offset - want_bot_offset) < 1e-3f);
}

// vertical-align inherits from the parent like text-align, accepts the inherit keyword, and can be overridden on a child.
JAGE_TEST(canvas, vertical_align_inherits_from_parent_like_text_align) {
    JAGE_CHECK(ui::property_inherits("vertical-align"));
    ui::ComputedStyle parent_cs, child_cs;
    parent_cs.vertical_align = ui::VerticalAlign::Bottom;
    JAGE_CHECK(ui::apply_declaration(child_cs, "vertical-align", "inherit", parent_cs) && child_cs.vertical_align == ui::VerticalAlign::Bottom);

    const std::shared_ptr<ui::FontSet> fonts = load_fonts();

    // Label inside a Button with vertical-align: middle inherits middle and centres in its own content box (fitting and taller).
    const TextPlacementMeasure lbl = measure_text_placement(
        fonts,
        "<UI><Button name=\"nav\" style=\"width: 120px; height: 34px; padding: 0px; border-width: 0px; vertical-align: middle\"><Label name=\"lbl\" text=\"Governor\" style=\"width: 100px; height: 30px; padding: 0px; font-size: 16px\"/></Button></UI>",
        "lbl");
    const float lbl_offset = (lbl.got_y - lbl.glyph_y) - lbl.content_top;
    const float want_lbl_offset = (lbl.inner_h - lbl.blk_h) / 2.0f;
    std::printf("    inherited fit label: va=%d inner_h=%.2f blk_h=%.2f offset=%.3f want=%.3f\n",
                static_cast<int>(lbl.va), static_cast<double>(lbl.inner_h), static_cast<double>(lbl.blk_h), static_cast<double>(lbl_offset), static_cast<double>(want_lbl_offset));
    JAGE_CHECK(lbl.found_text_batch && lbl.va == ui::VerticalAlign::Middle && want_lbl_offset > 1.0f && std::abs(lbl_offset - want_lbl_offset) < 1e-3f);

    const TextPlacementMeasure tall = measure_text_placement(
        fonts,
        "<UI><Button name=\"nav\" style=\"width: 120px; height: 34px; padding: 0px; border-width: 0px; vertical-align: middle\"><Label name=\"tall\" text=\"Governor\" style=\"width: 100px; height: 30px; padding-top: 3px; padding-bottom: 0px; padding-left: 0px; padding-right: 0px; font-size: 23px\"/></Button></UI>",
        "tall");
    const float tall_offset = (tall.got_y - tall.glyph_y) - tall.content_top;
    const float want_tall_offset = (tall.inner_h - tall.blk_h) / 2.0f;
    std::printf("    inherited tall label: va=%d inner_h=%.2f blk_h=%.2f offset=%.3f want=%.3f\n",
                static_cast<int>(tall.va), static_cast<double>(tall.inner_h), static_cast<double>(tall.blk_h), static_cast<double>(tall_offset), static_cast<double>(want_tall_offset));
    JAGE_CHECK(tall.found_text_batch && tall.va == ui::VerticalAlign::Middle && tall.blk_h > tall.inner_h && std::abs(tall_offset - want_tall_offset) < 1e-3f);

    // Explicit vertical-align: top on the child overrides the inherited middle.
    const TextPlacementMeasure top = measure_text_placement(
        fonts,
        "<UI><Button name=\"nav\" style=\"width: 120px; height: 34px; padding: 0px; border-width: 0px; vertical-align: middle\"><Label name=\"top\" text=\"Governor\" style=\"width: 100px; height: 30px; padding: 0px; font-size: 16px; vertical-align: top\"/></Button></UI>",
        "top");
    const float top_offset = (top.got_y - top.glyph_y) - top.content_top;
    JAGE_CHECK(top.found_text_batch && top.va == ui::VerticalAlign::Top && std::abs(top_offset) < 1e-3f);
}

namespace {
// Minimal variable TrueType fixture (upem 1000, 'I' glyph 1) with wght [400..700], opsz [12..48], gvar, HVAR and trak.
std::vector<std::uint8_t> make_ui_variable_font(bool variable, bool static_bold) {
    struct W {
        std::vector<std::uint8_t> b;
        void u8(std::uint8_t v) { b.push_back(v); }
        void u16(std::uint16_t v) { b.push_back(static_cast<std::uint8_t>(v >> 8)); b.push_back(static_cast<std::uint8_t>(v & 0xFF)); }
        void s16(std::int16_t v) { u16(static_cast<std::uint16_t>(v)); }
        void u32(std::uint32_t v) { u16(static_cast<std::uint16_t>(v >> 16)); u16(static_cast<std::uint16_t>(v & 0xFFFF)); }
        void s32(std::int32_t v) { u32(static_cast<std::uint32_t>(v)); }
        void f16(float v) { s32(static_cast<std::int32_t>(std::round(v * 65536.0f))); }
        void f214(float v) { s16(static_cast<std::int16_t>(std::round(v * 16384.0f))); }
        void tag(const char s[4]) { for (int i = 0; i < 4; ++i) u8(static_cast<std::uint8_t>(s[i])); }
        void bytes(const std::vector<std::uint8_t>& v) { b.insert(b.end(), v.begin(), v.end()); }
        void pad4() { while ((b.size() & 3u) != 0) b.push_back(0); }
    };
    const std::int16_t stem = static_bold ? 200 : 100;
    const std::int16_t adv = static_bold ? 400 : 300;
    auto rect_glyph = [](std::int16_t x0, std::int16_t x1) {
        W g;
        g.s16(1); g.s16(x0); g.s16(0); g.s16(x1); g.s16(700);
        g.u16(3); g.u16(0);
        for (int i = 0; i < 4; ++i) g.u8(1);
        g.s16(x0); g.s16(0); g.s16(static_cast<std::int16_t>(x1 - x0)); g.s16(0);
        g.s16(0); g.s16(700); g.s16(0); g.s16(-700);
        g.pad4();
        return g.b;
    };
    const std::vector<std::uint8_t> g0 = rect_glyph(53, 253), g1 = rect_glyph(103, static_cast<std::int16_t>(103 + stem));
    W glyf, loca;
    loca.u32(0); glyf.bytes(g0);
    loca.u32(static_cast<std::uint32_t>(glyf.b.size())); glyf.bytes(g1);
    loca.u32(static_cast<std::uint32_t>(glyf.b.size()));

    W head;
    head.u32(0x00010000u); head.u32(0x00010000u); head.u32(0); head.u32(0x5F0F3CF5u);
    head.u16(0); head.u16(1000);
    for (int i = 0; i < 4; ++i) head.u32(0);
    head.s16(0); head.s16(-200); head.s16(600); head.s16(800);
    head.u16(0); head.u16(8); head.s16(2); head.s16(1); head.s16(0);

    W hhea;
    hhea.u32(0x00010000u); hhea.s16(800); hhea.s16(-200); hhea.s16(0);
    hhea.u16(600); hhea.s16(0); hhea.s16(0); hhea.s16(600);
    hhea.s16(1); hhea.s16(0); hhea.s16(0);
    for (int i = 0; i < 5; ++i) hhea.s16(0);
    hhea.u16(2);

    W maxp; maxp.u32(0x00010000u); maxp.u16(2);
    W hmtx; hmtx.u16(300); hmtx.s16(50); hmtx.u16(static_cast<std::uint16_t>(adv)); hmtx.s16(100);
    W cmap;
    cmap.u16(0); cmap.u16(1); cmap.u16(3); cmap.u16(10); cmap.u32(12);
    cmap.u16(12); cmap.u16(0); cmap.u32(28); cmap.u32(0); cmap.u32(1);
    cmap.u32('I'); cmap.u32('I'); cmap.u32(1);

    std::vector<std::pair<std::string, std::vector<std::uint8_t>>> tbls = {
        {"cmap", cmap.b}, {"glyf", glyf.b}, {"head", head.b}, {"hhea", hhea.b}, {"hmtx", hmtx.b}, {"loca", loca.b}, {"maxp", maxp.b},
    };
    if (variable) {
        W fvar;
        fvar.u16(1); fvar.u16(0); fvar.u16(16); fvar.u16(2);
        fvar.u16(2); fvar.u16(20); fvar.u16(0); fvar.u16(0);
        fvar.tag("wght"); fvar.f16(400.0f); fvar.f16(400.0f); fvar.f16(700.0f); fvar.u16(0); fvar.u16(256);
        fvar.tag("opsz"); fvar.f16(12.0f); fvar.f16(24.0f); fvar.f16(48.0f); fvar.u16(0); fvar.u16(257);

        W t0;
        t0.u8(0x40u | 7u);
        const std::int16_t deltas[] = {0, 0, 100, 100, 0, 100, 0, 0};
        for (const std::int16_t d : deltas) t0.s16(d);
        t0.u8(0x80u | 7u);  // 8 zero Y deltas
        W g1v;
        g1v.u16(1); g1v.u16(8);
        g1v.u16(static_cast<std::uint16_t>(t0.b.size())); g1v.u16(0);
        g1v.bytes(t0.b);
        if ((g1v.b.size() & 1u) != 0) g1v.u8(0);
        W gvar;
        gvar.u16(1); gvar.u16(0); gvar.u16(2); gvar.u16(1); gvar.u32(32);
        gvar.u16(2); gvar.u16(1); gvar.u32(36);
        gvar.u32(0); gvar.u32(0); gvar.u32(static_cast<std::uint32_t>(g1v.b.size()));
        gvar.f214(1.0f); gvar.f214(0.0f);
        gvar.bytes(g1v.b);

        W hvar;
        hvar.u16(1); hvar.u16(0); hvar.u32(20); hvar.u32(0); hvar.u32(0); hvar.u32(0);
        // IVS at 20: 1 region (wght [0,1,1]), 2 items (gid 0 -> 0, gid 1 -> +100)
        hvar.u16(1); hvar.u32(12); hvar.u16(1); hvar.u32(28);
        hvar.u16(2); hvar.u16(1);
        hvar.f214(0.0f); hvar.f214(1.0f); hvar.f214(1.0f);
        hvar.f214(0.0f); hvar.f214(0.0f); hvar.f214(0.0f);
        hvar.u16(2); hvar.u16(1); hvar.u16(1); hvar.u16(0);
        hvar.s16(0); hvar.s16(100);

        tbls.push_back({"HVAR", hvar.b});
        tbls.push_back({"fvar", fvar.b});
        tbls.push_back({"gvar", gvar.b});
        std::sort(tbls.begin(), tbls.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    }
    W sfnt;
    sfnt.u32(0x00010000u); sfnt.u16(static_cast<std::uint16_t>(tbls.size())); sfnt.u16(0); sfnt.u16(0); sfnt.u16(0);
    std::uint32_t off = 12u + static_cast<std::uint32_t>(tbls.size()) * 16u;
    for (const auto& [name, data] : tbls) {
        sfnt.tag(name.c_str()); sfnt.u32(0); sfnt.u32(off); sfnt.u32(static_cast<std::uint32_t>(data.size()));
        off += static_cast<std::uint32_t>((data.size() + 3u) & ~std::size_t{3});
    }
    for (const auto& [name, data] : tbls) { sfnt.bytes(data); sfnt.pad4(); }
    return sfnt.b;
}
}  // namespace

// A font size animated over the axis draws whole points up to 32, then 36, 40 and 48: the pages keep one cut for each, and nothing frees them.
JAGE_TEST(text_layout, an_animated_font_size_draws_few_optical_sizes) {
    auto font = std::make_shared<jage::assets::Font>();
    std::string error;
    JAGE_CHECK(font->load(make_ui_variable_font(true, false), error));
    ui::FontSet set;
    const std::size_t face = set.add_font("Optical", font, 48.0f);
    set.face(face).optical_size = true;
    std::set<std::uint32_t> cuts;
    for (float size = 12.0f; size <= 48.0f; size += 0.5f) {
        std::uint32_t instance = 0;
        JAGE_CHECK(set.face(face).instance_for(size, 400, instance) != nullptr);
        cuts.insert(instance);
    }
    std::printf("    73 sizes from 12 to 48: %zu cuts\n", cuts.size());
    JAGE_CHECK(cuts.size() == 24);
}

// `ui.system_font_weights` of a project.json reaches the platform font of the set `jage ui render` makes.
JAGE_TEST(text_layout, the_platform_uses_its_weight_axis_unless_the_project_opts_out) {
    const jage::test::TempDir tmp("ui-system-weights");
    std::string pictures[2];
    for (const bool on : {false, true}) {
        const std::string root = p::join(tmp.path(), on ? "on" : "off");
        JAGE_CHECK(p::create_directories(root));
        JAGE_CHECK(ui::project_system_font_options(root).real_weights);
        JAGE_CHECK(p::write_text(p::join(root, "project.json"), std::string(R"({"name":"Weights","settings":{"ui":{"system_font_weights":)") + (on ? "true" : "false") + "}}}"));
        JAGE_CHECK(p::write_text(p::join(root, "bold.uxml"), R"(<UI><Label text="Hallo" style="font-family: system; -unity-font-style: bold; font-size: 40px; color: #ffffff"/></UI>)"));
        JAGE_CHECK(ui::project_system_font_options(root).real_weights == on);
        pictures[on ? 1 : 0] = p::join(root, "bold.png");
    }
    std::vector<std::string> issues;
    JAGE_CHECK(ui::system_font_options_from_json(jage::core::json::Value(jage::core::json::Object{{"system_font_weights", 700}}), {.real_weights = true}, issues).real_weights && issues.size() == 1);
    p::SystemFont system;
    if (!p::system_ui_font(system) || !system.bold.empty() || system.bold_weight <= 0.0f) { std::printf("    the platform's font has no weights in one file here\n"); return; }
    ui::FontSet set;
    ui::TextStyle bold;
    bold.font_family = std::string(ui::kSystemFamily);
    bold.font_size = 40.0f;
    bold.font_weight = 700;
    bold.bold = true;
    JAGE_CHECK(ui::add_system_font(set));
    const ui::TextBlock native = settled_layout("Hallo", bold, set);
    JAGE_CHECK(!native.glyphs.empty() && native.glyphs[0].embolden == 0.0f);
    JAGE_CHECK(ui::add_system_font(set, {.real_weights = false}));
    const ui::TextBlock synthetic = settled_layout("Hallo", bold, set);
    JAGE_CHECK(!synthetic.glyphs.empty() && synthetic.glyphs[0].embolden > 0.0f);
    if (!jage::test::require_native_backend("the platform font's weights through jage ui render")) return;
    const jage::core::Command* command = jage::core::find_command("ui");
    JAGE_CHECK(command != nullptr);
    std::vector<std::uint8_t> bytes[2];
    for (int i = 0; i < 2; ++i) {
        const std::string markup = p::join(std::string(p::parent_path(pictures[i])), "bold.uxml");
        const std::string_view args[] = {"render", markup, "--out", pictures[i], "--size", "200x80", "--default-fonts"};
        JAGE_CHECK(command->fn(args) == 0 && p::read_file(pictures[i], bytes[i]) && !bytes[i].empty());
    }
    JAGE_CHECK(bytes[0] != bytes[1]);
}

JAGE_TEST(text_layout, variable_font_instances_key_glyph_pages_by_size_and_weight) {
    const std::vector<std::uint8_t> var_bytes = make_ui_variable_font(true, false);
    auto font = std::make_shared<jage::assets::Font>();
    std::string error;
    JAGE_CHECK(font->load(var_bytes, error));

    // 1. Default face (variable_weight = false): bold stays synthesised
    ui::FontSet def_set;
    (void)def_set.add_font("Var", font, 48.0f);
    ui::TextStyle st;
    st.font_family = "Var";
    st.font_size = 20.0f;
    const ui::TextBlock b_reg = settled_layout("II", st, def_set);
    st.bold = true;
    const ui::TextBlock b_synth = settled_layout("II", st, def_set);
    JAGE_CHECK(b_reg.glyphs.size() == 2 && b_synth.glyphs.size() == 2);
    JAGE_CHECK(b_synth.glyphs[0].embolden > 0.0f && b_synth.glyphs[0].instance == 0);
    JAGE_CHECK(b_synth.width > b_reg.width);

    // 2. Opt-in real variable weights: wght=400, 550, 700 use distinct instance-keyed glyph page records with embolden == 0
    ui::FontSet real_set;
    const std::size_t f_real = real_set.add_font("VarReal", font, 48.0f);
    real_set.face(f_real).variable_weight = true;
    st.font_family = "VarReal";
    st.bold = false;
    st.font_weight = 400;
    const ui::TextBlock w400 = settled_layout("II", st, real_set);
    st.font_weight = 550;
    const ui::TextBlock w550 = settled_layout("II", st, real_set);
    st.font_weight = 700;
    st.bold = true;
    const ui::TextBlock w700 = settled_layout("II", st, real_set);
    JAGE_CHECK(w400.glyphs.size() == 2 && w550.glyphs.size() == 2 && w700.glyphs.size() == 2);
    JAGE_CHECK(w400.glyphs[0].embolden == 0.0f && w550.glyphs[0].embolden == 0.0f && w700.glyphs[0].embolden == 0.0f);
    JAGE_CHECK(w400.glyphs[0].instance == 0 && w550.glyphs[0].instance != 0 && w700.glyphs[0].instance != 0 && w550.glyphs[0].instance != w700.glyphs[0].instance);
    JAGE_CHECK(w400.width < w550.width && w550.width < w700.width);
    JAGE_CHECK(w700.glyphs[0].w > w400.glyphs[0].w);
    // 3 distinct instances of glyph 'I' stored on the face's glyph pages
    JAGE_CHECK(real_set.face(f_real).glyphs_rasterised() == 3);

    // 3. Wall-clock pending/fill_pending path for non-default variable instance
    ui::FontSet wall_set;
    wall_set.set_clock(ui::GlyphClock::Wall);
    const std::size_t f_wall = wall_set.add_font("VarWall", font, 48.0f);
    wall_set.face(f_wall).variable_weight = true;
    ui::TextStyle wst;
    wst.font_family = "VarWall";
    wst.font_size = 20.0f;
    wst.font_weight = 700;
    wst.bold = true;
    ui::TextBlock wb = ui::layout_text("II", wst, wall_set);
    JAGE_CHECK(wb.pending_glyphs == 2 && wb.glyphs.size() == 2 && wb.glyphs[0].instance != 0);
    wall_set.settle();
    JAGE_CHECK(ui::fill_pending(wb, wall_set) && wb.pending_glyphs == 0 && wb.glyphs[0].w > 0.0f);

#if defined(__APPLE__) && !TARGET_OS_IPHONE
    // Platform advances and optical sizes
    ui::FontSet sys_set;
    JAGE_CHECK(ui::add_system_font(sys_set));
    const std::size_t sys_idx = sys_set.find_family(ui::kSystemFamily);
    JAGE_CHECK(sys_idx != static_cast<std::size_t>(-1));
    const std::string line_text = "The quick brown fox jumps over 13 lazy dogs.";
    CFStringRef cf_str = CFStringCreateWithCString(nullptr, line_text.c_str(), kCFStringEncodingUTF8);
    std::uint32_t insts[3] = {};
    const float pts[3] = {13.0f, 18.0f, 28.0f};
    for (int k = 0; k < 3; ++k) {
        ui::TextStyle sst;
        sst.font_family = std::string(ui::kSystemFamily);
        sst.font_size = pts[k];
        const ui::TextBlock blk = settled_layout(line_text, sst, sys_set);
        JAGE_CHECK(!blk.glyphs.empty());
        insts[k] = blk.glyphs[0].instance;

        CTFontRef ct_font = CTFontCreateUIFontForLanguage(kCTFontUIFontSystem, static_cast<CGFloat>(pts[k]), nullptr);
        const void* keys[] = {kCTFontAttributeName};
        const void* vals[] = {ct_font};
        CFDictionaryRef attrs = CFDictionaryCreate(nullptr, keys, vals, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        CFAttributedStringRef as = CFAttributedStringCreate(nullptr, cf_str, attrs);
        CTLineRef line = CTLineCreateWithAttributedString(as);
        const double ct_w = CTLineGetTypographicBounds(line, nullptr, nullptr, nullptr);
        CFRelease(line); CFRelease(as); CFRelease(attrs); CFRelease(ct_font);

        const double err_pct = std::fabs(static_cast<double>(blk.width) - ct_w) / ct_w * 100.0;
        std::printf("    ui::layout_text system @%.0f pt: width=%.4f px, CoreText=%.4f px (diff=%.4f%%, instance=%u)\n",
                    static_cast<double>(pts[k]), static_cast<double>(blk.width), ct_w, err_pct, insts[k]);
        JAGE_CHECK(err_pct <= 0.5);
    }
    CFRelease(cf_str);
    // 13 pt (opsz 17), 18 pt (opsz 18) and 28 pt (opsz 28 default) occupy 3 distinct glyph page instances
    JAGE_CHECK(insts[0] != insts[1] && insts[1] != insts[2] && insts[0] != insts[2]);

    ui::TextStyle bst;
    bst.font_family = std::string(ui::kSystemFamily);
    bst.font_size = 20.0f;
    bst.bold = true;
    const ui::TextBlock sys_bold = settled_layout("Hallo", bst, sys_set);
    std::uint32_t expected = 0;
    const auto instance = sys_set.face(sys_idx).instance_for(bst.font_size, 700, expected);
    JAGE_CHECK(instance && expected != 0 && !sys_bold.glyphs.empty() && sys_bold.glyphs[0].embolden == 0.0f && sys_bold.glyphs[0].instance == expected);
#endif
}

// Tiled nine-slice emits repeat/round periods with sub-rect bounds while leaving corners identical to stretched slices.
JAGE_TEST(canvas, sliced_image_repeat_and_round_emit_tiled_edges_and_unchanged_corners) {
    const ui::TextureRef tex{52, 64, 64};
    const float slice[4] = {16, 16, 16, 16};
    const auto approx = [](float a, float b) { return std::abs(a - b) < 1e-4f; };

    ui::DrawList stretched, repeated, rounded, horiz_only;
    stretched.image_sliced(ui::Rect{0, 0, 144, 112}, tex, ui::Color::rgba(1, 1, 1, 1), slice, 1.0f);
    repeated.image_sliced(ui::Rect{0, 0, 144, 112}, tex, ui::Color::rgba(1, 1, 1, 1), slice, 1.0f, nullptr, nullptr, ui::SliceRepeat::Repeat, ui::SliceRepeat::Repeat);
    rounded.image_sliced(ui::Rect{0, 0, 144, 112}, tex, ui::Color::rgba(1, 1, 1, 1), slice, 1.0f, nullptr, nullptr, ui::SliceRepeat::Round, ui::SliceRepeat::Round);
    horiz_only.image_sliced(ui::Rect{0, 0, 144, 112}, tex, ui::Color::rgba(1, 1, 1, 1), slice, 1.0f, nullptr, nullptr, ui::SliceRepeat::Repeat, ui::SliceRepeat::Stretch);

    // 9 cells -> 36 vertices regardless of repeat count
    JAGE_CHECK(stretched.vertices().size() == 36 && repeated.vertices().size() == 36 && rounded.vertices().size() == 36 && horiz_only.vertices().size() == 36);
    if (repeated.vertices().size() != 36 || rounded.vertices().size() != 36 || horiz_only.vertices().size() != 36) return;

    // Corners (cells 0, 2, 6, 8) match stretched bit-for-bit, with sides == 0
    for (const std::size_t cell : {0u, 2u, 6u, 8u}) {
        for (std::size_t k = 0; k < 4; ++k) {
            const auto& vs = stretched.vertices()[cell * 4 + k];
            const auto& vr = repeated.vertices()[cell * 4 + k];
            const auto& vd = rounded.vertices()[cell * 4 + k];
            JAGE_CHECK(vr.x == vs.x && vr.y == vs.y && vr.u == vs.u && vr.v == vs.v && vr.s0 == 0 && vr.s1 == 0 && vr.s2 == 0 && vr.s3 == 0);
            JAGE_CHECK(vd.x == vs.x && vd.y == vs.y && vd.u == vs.u && vd.v == vs.v && vd.s0 == 0 && vd.s1 == 0 && vd.s2 == 0 && vd.s3 == 0);
        }
    }

    // Inner span is 112 x 80 with 32 x 32 tiles -> repeat = 3.5 x 2.5, round = 4 x 3
    const auto& rep_top = repeated.vertices()[1 * 4];
    const auto& rep_top_r = repeated.vertices()[1 * 4 + 1];
    JAGE_CHECK(approx(rep_top.u, 0.0f) && approx(rep_top_r.u, 3.5f) && approx(rep_top.v, 0.0f));
    JAGE_CHECK(approx(rep_top.s0, 0.25f) && approx(rep_top.s1, 0.0f) && approx(rep_top.s2, 0.75f) && approx(rep_top.s3, -0.25f));

    const auto& rep_mid_tl = repeated.vertices()[4 * 4];
    const auto& rep_mid_br = repeated.vertices()[4 * 4 + 2];
    JAGE_CHECK(approx(rep_mid_tl.u, 0.0f) && approx(rep_mid_br.u, 3.5f) && approx(rep_mid_tl.v, 0.0f) && approx(rep_mid_br.v, 2.5f));
    JAGE_CHECK(approx(rep_mid_tl.s0, 0.25f) && approx(rep_mid_tl.s1, 0.25f) && approx(rep_mid_tl.s2, 0.75f) && approx(rep_mid_tl.s3, 0.75f));

    const auto& rnd_mid_br = rounded.vertices()[4 * 4 + 2];
    JAGE_CHECK(approx(rnd_mid_br.u, 4.0f) && approx(rnd_mid_br.v, 3.0f));

    // Horizontal-only repeat leaves left/right edges (cells 3, 5) stretched with sides == 0
    for (const std::size_t cell : {3u, 5u}) {
        const auto& vh = horiz_only.vertices()[cell * 4];
        JAGE_CHECK(vh.s0 == 0 && vh.s1 == 0 && vh.s2 == 0 && vh.s3 == 0);
    }

    // Sprite sub-rect places tile bounds inside the sprite rect, and shrinking opposite insets skips the collapsed middle cleanly
    const ui::TextureRef atlas{53, 96, 96};
    const ui::Rect sub{16, 16, 64, 64};
    ui::DrawList sprite_rep, shrunk;
    sprite_rep.image_sliced(ui::Rect{0, 0, 144, 112}, atlas, ui::Color::rgba(1, 1, 1, 1), slice, 1.0f, sub, nullptr, nullptr, ui::SliceRepeat::Repeat, ui::SliceRepeat::Repeat);
    JAGE_CHECK(sprite_rep.vertices().size() == 36);
    if (sprite_rep.vertices().size() == 36) {
        const auto& sm = sprite_rep.vertices()[4 * 4];
        JAGE_CHECK(approx(sm.s0, 32.0f / 96.0f) && approx(sm.s1, 32.0f / 96.0f) && approx(sm.s2, 64.0f / 96.0f) && approx(sm.s3, 64.0f / 96.0f));
    }
    shrunk.image_sliced(ui::Rect{0, 0, 24, 112}, tex, ui::Color::rgba(1, 1, 1, 1), slice, 1.0f, nullptr, nullptr, ui::SliceRepeat::Repeat, ui::SliceRepeat::Repeat);
    JAGE_CHECK(shrunk.vertices().size() == 24);  // middle column collapsed, left/right edges still tile vertically
    if (shrunk.vertices().size() == 24) {
        const auto& left_edge_br = shrunk.vertices()[2 * 4 + 2];
        JAGE_CHECK(approx(left_edge_br.v, 2.5f) && left_edge_br.s3 > 0.0f);
    }
}

namespace {
constexpr std::uint64_t kTiledSliceKey = 0x511CE2;
constexpr std::uint64_t kTiledAtlasKey = 0x511CE3;

// 64x64 test texture: magenta gradient corners, 32-texel green/blue edges, 32x32 cyan/teal middle (zero red outside corners).
std::vector<std::uint8_t> tiled_slice_pixels() {
    std::vector<std::uint8_t> px(64u * 64u * 4u, 255);
    for (std::uint32_t y = 0; y < 64; ++y) {
        for (std::uint32_t x = 0; x < 64; ++x) {
            const bool cx = x < 16 || x >= 48;
            const bool cy = y < 16 || y >= 48;
            std::uint8_t* p = px.data() + (static_cast<std::size_t>(y) * 64u + x) * 4u;
            if (cx && cy) {
                p[0] = static_cast<std::uint8_t>(255u - (x % 16u) * 4u);
                p[1] = 0;
                p[2] = static_cast<std::uint8_t>(255u - (y % 16u) * 4u);
            } else if (!cx && cy) {
                const bool first_half = (x - 16u) < 16u;
                p[0] = 0;
                p[1] = first_half ? 230 : 40;
                p[2] = first_half ? 0 : 230;
            } else if (cx && !cy) {
                const bool first_half = (y - 16u) < 16u;
                p[0] = 0;
                p[1] = first_half ? 230 : 40;
                p[2] = first_half ? 0 : 230;
            } else {
                const bool light = ((x - 16u) < 16u) == ((y - 16u) < 16u);
                p[0] = 0;
                p[1] = light ? 210 : 60;
                p[2] = light ? 210 : 90;
            }
            p[3] = 255;
        }
    }
    return px;
}

// 96x96 atlas with a bright-red border around the 64x64 tiled slice at (16, 16) to catch any mip bleed past the sprite rect.
std::vector<std::uint8_t> tiled_atlas_pixels(const std::vector<std::uint8_t>& tile) {
    std::vector<std::uint8_t> atlas(96u * 96u * 4u, 0);
    for (std::size_t i = 0; i < atlas.size(); i += 4) { atlas[i] = 255; atlas[i + 1] = 0; atlas[i + 2] = 0; atlas[i + 3] = 255; }
    for (std::uint32_t y = 0; y < 64; ++y) {
        for (std::uint32_t x = 0; x < 64; ++x) {
            const std::size_t src = (static_cast<std::size_t>(y) * 64u + x) * 4u;
            const std::size_t dst = (static_cast<std::size_t>(y + 16u) * 96u + (x + 16u)) * 4u;
            for (std::size_t c = 0; c < 4; ++c) atlas[dst + c] = tile[src + c];
        }
    }
    return atlas;
}

struct TiledSliceImages final : ui::ImageProvider {
    bool resolve(std::string_view source, ui::TextureRef& out, ui::ImagePixels*) override {
        if (source == "tiled-slice") { out = ui::TextureRef{kTiledSliceKey, 64, 64}; return true; }
        if (source == "sprite:tiled-atlas") { out = ui::TextureRef{kTiledAtlasKey, 96, 96}; return true; }
        return false;
    }
    bool sprite(std::string_view source, ui::SpriteImage& out) override {
        if (source != "sprite:tiled-atlas") return false;
        out = ui::SpriteImage{"tiled-atlas", 16, 16, 64, 64, {16, 16, 16, 16}};
        return true;
    }
};

// Average pixel spacing between green->blue crossings along row y in [x0, x1).
double measure_edge_period(const std::vector<std::uint8_t>& px, std::uint32_t w, std::uint32_t y, std::uint32_t x0, std::uint32_t x1, int& max_red, int& crossings) {
    max_red = 0;
    crossings = 0;
    int first = -1, last = -1;
    bool prev_green = false, have_prev = false;
    for (std::uint32_t x = x0; x < x1; ++x) {
        const std::uint8_t* p = px.data() + (static_cast<std::size_t>(y) * w + x) * 4u;
        max_red = std::max(max_red, static_cast<int>(p[0]));
        const bool is_green = static_cast<int>(p[1]) > static_cast<int>(p[2]) + 30;
        const bool is_blue = static_cast<int>(p[2]) > static_cast<int>(p[1]) + 30;
        if (have_prev && prev_green && is_blue) {
            if (first < 0) first = static_cast<int>(x);
            last = static_cast<int>(x);
            ++crossings;
        }
        if (is_green) { prev_green = true; have_prev = true; }
        else if (is_blue) { prev_green = false; have_prev = true; }
    }
    return crossings >= 2 ? static_cast<double>(last - first) / static_cast<double>(crossings - 1) : 0.0;
}
}  // namespace

// Tiled nine-slice keeps the same edge period at two box sizes, stays seamless without mip bleed, and matches stretched corners.
JAGE_TEST(render, sliced_image_repeat_keeps_period_seamless_and_corners_identical) {
    jage::rhi::DeviceDesc dd;
    dd.name = "ui-tests";
    std::unique_ptr<jage::rhi::Device> dev = jage::rhi::create_device(dd);
    if (!jage::test::require_graphics_device(dev != nullptr && dev->capabilities().backend != jage::rhi::Backend::Null, "UI rendering")) return;

    const std::vector<std::uint8_t> tile_px = tiled_slice_pixels();
    const std::vector<std::uint8_t> atlas_px = tiled_atlas_pixels(tile_px);
    ui::Painter painter(load_fonts());
    painter.set_image_provider(std::make_shared<TiledSliceImages>());

    const auto render_box = [&](std::uint32_t w, std::uint32_t h, const std::string& style, std::vector<std::uint8_t>& out, ui::Color clear = ui::Color::rgba(0, 0, 0, 1)) {
        ui::Document doc;
        const std::string xml = "<UI><VisualElement style=\"position: absolute; left: 0; top: 0; width: " +
                                std::to_string(w) + "px; height: " + std::to_string(h) + "px; " + style + "\"/></UI>";
        JAGE_CHECK(doc.load_markup(xml));
        std::string error;
        const bool ok = ui::render_document_to_image(*dev, doc, painter, w, h, out, error, clear, [&](ui::CanvasRenderer& r) {
            r.register_image(kTiledSliceKey, 64, 64, tile_px);
            r.register_image(kTiledAtlasKey, 96, 96, atlas_px);
        });
        JAGE_CHECK(ok && out.size() == static_cast<std::size_t>(w) * h * 4u);
        return ok && out.size() == static_cast<std::size_t>(w) * h * 4u;
    };

    // 1. Scale 1.0 at two box sizes (144 px and 272 px): same 32 px period, zero corner bleed, corners identical to stretch
    std::vector<std::uint8_t> rep_small, rep_wide, str_small;
    if (!render_box(144, 80, "background-image: url('tiled-slice'); background-slice: 16 16 16 16; background-slice-scale: 1; background-slice-repeat: repeat", rep_small)) return;
    if (!render_box(272, 80, "background-image: url('tiled-slice'); background-slice: 16 16 16 16; background-slice-scale: 1; background-slice-repeat: repeat", rep_wide)) return;
    if (!render_box(144, 80, "background-image: url('tiled-slice'); background-slice: 16 16 16 16; background-slice-scale: 1; background-slice-repeat: stretch", str_small)) return;

    int red_small = 0, cross_small = 0, red_wide = 0, cross_wide = 0;
    const double period_small = measure_edge_period(rep_small, 144, 8, 16, 128, red_small, cross_small);
    const double period_wide = measure_edge_period(rep_wide, 272, 8, 16, 256, red_wide, cross_wide);
    std::printf("    scale 1.0: 144px period=%.2f (n=%d, red=%d), 272px period=%.2f (n=%d, red=%d)\n", period_small, cross_small, red_small, period_wide, cross_wide, red_wide);
    JAGE_CHECK(cross_small == 3 && cross_wide == 7);
    JAGE_CHECK(std::abs(period_small - 32.0) < 0.05 && std::abs(period_wide - 32.0) < 0.05 && red_small <= 5 && red_wide <= 5);

    // Every pixel in all four 16x16 corners is bit-identical to the stretched slice
    int max_corner_diff = 0;
    for (const std::uint32_t cy : {0u, 64u})
        for (const std::uint32_t cx : {0u, 128u})
            for (std::uint32_t dy = 0; dy < 16; ++dy)
                for (std::uint32_t dx = 0; dx < 16; ++dx)
                    for (std::size_t c = 0; c < 4; ++c) {
                        const std::size_t idx = (static_cast<std::size_t>(cy + dy) * 144u + (cx + dx)) * 4u + c;
                        max_corner_diff = std::max(max_corner_diff, std::abs(static_cast<int>(rep_small[idx]) - static_cast<int>(str_small[idx])));
                    }
    JAGE_CHECK(max_corner_diff == 0);

    // 2. Scale 0.6 at 648 px and 1400 px (trilinear mip 0/1) plus scale 0.25 (mip 2): same grain period, zero corner bleed
    std::vector<std::uint8_t> sheet_648, sheet_1400, mip2_box;
    if (!render_box(648, 64, "background-image: url('tiled-slice'); background-slice: 16 16 16 16; background-slice-scale: 0.6; background-slice-repeat: repeat", sheet_648)) return;
    if (!render_box(1400, 64, "background-image: url('tiled-slice'); background-slice: 16 16 16 16; background-slice-scale: 0.6; background-slice-repeat: repeat", sheet_1400)) return;
    if (!render_box(160, 64, "background-image: url('tiled-slice'); background-slice: 16 16 16 16; background-slice-scale: 0.25; background-slice-repeat: repeat", mip2_box)) return;

    int red_648 = 0, cross_648 = 0, red_1400 = 0, cross_1400 = 0, red_mip2 = 0, cross_mip2 = 0;
    const double period_648 = measure_edge_period(sheet_648, 648, 4, 11, 637, red_648, cross_648);
    const double period_1400 = measure_edge_period(sheet_1400, 1400, 4, 11, 1389, red_1400, cross_1400);
    const double period_mip2 = measure_edge_period(mip2_box, 160, 2, 5, 155, red_mip2, cross_mip2);
    std::printf("    scale 0.6: 648px period=%.2f (red=%d), 1400px period=%.2f (red=%d); scale 0.25: period=%.2f (red=%d)\n",
                period_648, red_648, period_1400, red_1400, period_mip2, red_mip2);
    JAGE_CHECK(std::abs(period_648 - 19.2) < 0.25 && std::abs(period_1400 - 19.2) < 0.25 && std::abs(period_648 - period_1400) < 0.15);
    JAGE_CHECK(red_648 <= 5 && red_1400 <= 5 && red_mip2 <= 5 && std::abs(period_mip2 - 8.0) < 0.25);

    // 3. round fits a whole number of tiles (112 / 32 = 3.5 -> 4 tiles), ending on blue instead of repeat's cut green half-tile
    std::vector<std::uint8_t> rnd_small;
    if (!render_box(144, 80, "background-image: url('tiled-slice'); background-slice: 16 16 16 16; background-slice-scale: 1; background-slice-repeat: round", rnd_small)) return;
    const std::uint8_t* rep_end = rep_small.data() + (8u * 144u + 124u) * 4u;
    const std::uint8_t* rnd_end = rnd_small.data() + (8u * 144u + 124u) * 4u;
    JAGE_CHECK(rep_end[0] <= 5 && rep_end[1] > 180 && rep_end[2] < 60);
    JAGE_CHECK(rnd_end[0] <= 5 && rnd_end[2] > 180 && rnd_end[1] < 80);

    // 4. border-radius, tint, and sprite sub-rect with bright-red atlas surround at scale 0.5
    std::vector<std::uint8_t> rounded_tinted, sprite_tiled;
    if (!render_box(144, 80, "border-radius: 16px; tint: rgba(255, 255, 128, 1); background-image: url('tiled-slice'); background-slice: 16 16 16 16; background-slice-scale: 1; background-slice-repeat: repeat",
                    rounded_tinted, ui::Color::rgba(1, 0, 0, 1))) return;
    const std::uint8_t* cut_corner = rounded_tinted.data() + (1u * 144u + 1u) * 4u;
    const std::uint8_t* tinted_blue = rounded_tinted.data() + (8u * 144u + 40u) * 4u;
    JAGE_CHECK(cut_corner[0] > 240 && cut_corner[1] < 15 && cut_corner[2] < 15);
    JAGE_CHECK(tinted_blue[0] <= 5 && tinted_blue[2] >= 90 && tinted_blue[2] <= 140);

    if (!render_box(160, 64, "background-image: url('sprite:tiled-atlas'); background-slice-scale: 0.5; background-slice-repeat: repeat", sprite_tiled)) return;
    int red_sprite = 0, cross_sprite = 0;
    const double period_sprite = measure_edge_period(sprite_tiled, 160, 4, 9, 151, red_sprite, cross_sprite);
    std::printf("    sprite atlas scale 0.5: period=%.2f (n=%d, red=%d)\n", period_sprite, cross_sprite, red_sprite);
    JAGE_CHECK(red_sprite <= 5 && std::abs(period_sprite - 16.0) < 0.25);

    dev->wait_idle();
}

// A gradient, an outset, a blurred and an inset shadow take each corner's own radius, and a repeating radial gradient starts at its first stop.
JAGE_TEST(render, gradients_and_shadows_follow_each_corner_and_the_first_stop) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("ui-tests", false, "gradient and shadow corners");
    if (dev == nullptr) return;
    ui::Painter painter(load_fonts());
    ui::Document doc;
    JAGE_CHECK(doc.load_markup(
        "<UI>"
        "<VisualElement style=\"position: absolute; left: 4px; top: 4px; width: 60px; height: 40px; background-image: linear-gradient(90deg, #ffffff, #ffffff); border-radius: 16px 0px 0px 0px\"/>"
        "<VisualElement style=\"position: absolute; left: 80px; top: 8px; width: 60px; height: 32px; box-shadow: 0 0 0 6px #ffffff; border-radius: 16px 0px 0px 0px\"/>"
        "<VisualElement style=\"position: absolute; left: 156px; top: 4px; width: 60px; height: 40px; box-shadow: inset 0 0 0 6px #ffffff; border-radius: 0px 0px 16px 0px\"/>"
        "<VisualElement style=\"position: absolute; left: 236px; top: 10px; width: 60px; height: 28px; box-shadow: 0 0 6px 0 #ffffff; border-radius: 14px 0px 0px 0px\"/>"
        "<VisualElement style=\"position: absolute; left: 308px; top: 4px; width: 80px; height: 80px; background-image: repeating-radial-gradient(circle, #ff0000 10px, #0000ff 30px)\"/>"
        "</UI>"));
    constexpr std::uint32_t W = 392, H = 88;
    std::vector<std::uint8_t> px;
    std::string error;
    JAGE_CHECK(ui::render_document_to_image(*dev, doc, painter, W, H, px, error, ui::Color::rgba(0, 0, 0, 1)));
    if (px.size() != static_cast<std::size_t>(W) * H * 4) { JAGE_CHECK(false); return; }
    const auto at = [&](int x, int y, int channel) { return static_cast<int>(px[(static_cast<std::size_t>(y) * W + static_cast<std::size_t>(x)) * 4 + static_cast<std::size_t>(channel)]); };
    JAGE_CHECK(at(5, 5, 0) < 10 && at(62, 5, 0) > 240 && at(62, 42, 0) > 240 && at(5, 42, 0) > 240);
    JAGE_CHECK(at(75, 3, 0) < 10 && at(144, 3, 0) > 240 && at(144, 44, 0) > 240 && at(75, 44, 0) > 240);
    JAGE_CHECK(at(157, 5, 0) > 240 && at(157, 42, 0) > 240 && at(214, 42, 0) < 10 && at(186, 24, 0) < 10);
    JAGE_CHECK(at(297, 8, 0) > at(234, 8, 0) + 20 && at(297, 39, 0) > at(234, 8, 0) + 20);
    // distances 12 and 28 from the centre (348, 44) lie near the period's two ends, 7 near the end of the period before
    JAGE_CHECK(at(360, 44, 0) > 200 && at(360, 44, 2) < 60);
    JAGE_CHECK(at(376, 44, 2) > 200 && at(376, 44, 0) < 60);
    JAGE_CHECK(at(355, 44, 2) > at(355, 44, 0) + 100);
    dev->wait_idle();
}

JAGE_TEST(render, layout_depth_matches_reference) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("ui-layout-depth", false, "layout depth reference image");
    if (dev == nullptr) return;

    ui::Document doc;
    std::string markup;
    JAGE_CHECK(jage::platform::read_text(std::string(JAGE_UI_FIXTURES) + "/layout-depth.uxml", markup));
    JAGE_CHECK(doc.load_markup(markup, "layout-depth", [](std::string_view path, std::string& out) {
        return jage::platform::read_text(std::string(JAGE_UI_FIXTURES) + "/" + std::string(path), out);
    }));
    constexpr std::uint32_t kWidth = 512, kHeight = 384;
    doc.set_size(static_cast<float>(kWidth), static_cast<float>(kHeight));
    JAGE_CHECK(doc.update() && doc.issues().empty());

    // Verify grid + aspect-ratio + gap layout geometry.
    const ui::Element* header = doc.find("header");
    const ui::Element* radial = doc.find("radial-card");
    const ui::Element* ratio = doc.find("ratio-box");
    const ui::Element* fg1 = doc.find("fg1");
    const ui::Element* fg3 = doc.find("fg3");
    JAGE_CHECK(header != nullptr && std::fabs(header->box().world.width - 316.0f) < 0.5f && std::fabs(header->box().world.height - 72.0f) < 0.5f);
    JAGE_CHECK(radial != nullptr && std::fabs(radial->box().world.x - 344.0f) < 0.5f && std::fabs(radial->box().world.height - 184.0f) < 0.5f);
    JAGE_CHECK(ratio != nullptr && std::fabs(ratio->box().world.width - 128.0f) < 0.5f && std::fabs(ratio->box().world.height - 72.0f) < 0.5f);
    JAGE_CHECK(fg1 != nullptr && fg3 != nullptr && std::fabs(fg1->box().world.x - 102.0f) < 0.5f && std::fabs(fg3->box().world.y - 292.0f) < 0.5f);

    // Verify z-index hit-testing on exact overlap points inside z-stack-panel at (264, 216).
    JAGE_CHECK(ui::pick(doc.root(), 264 + 65, 216 + 55) == doc.find("z-top"));
    JAGE_CHECK(ui::pick(doc.root(), 264 + 120, 216 + 70) == doc.find("z-mid"));
    JAGE_CHECK(ui::pick(doc.root(), 264 + 150, 216 + 70) == doc.find("z-iso-child"));
    JAGE_CHECK(ui::pick(doc.root(), 264 + 70, 216 + 96) == doc.find("z-mid"));
    JAGE_CHECK(ui::pick(doc.root(), 264 + 35, 216 + 120) == doc.find("z-neg"));

    // Verify batched canvas draw cost and ramp deduplication.
    ui::Painter painter(load_fonts());
    ui::DrawList bench_list;
    painter.paint(doc, bench_list);
    JAGE_CHECK(bench_list.gradient_ramps().size() == 4);
    JAGE_CHECK(bench_list.draw_count() <= 10);
    jage::test::timing_bound("ui.render layout-depth paint", jage::test::Bound::AtMost, 5.0, "ms", [&]() {
        const auto t0 = std::chrono::steady_clock::now();
        for (int i = 0; i < 100; ++i) painter.paint(doc, bench_list);
        return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count() / 100.0;
    });

    std::vector<std::uint8_t> pixels;
    std::string error;
    JAGE_CHECK(ui::render_document_to_image(*dev, doc, painter, kWidth, kHeight, pixels, error, ui::Color::rgba(0.11f, 0.118f, 0.149f, 1.0f)));
    JAGE_CHECK(pixels.size() == kWidth * kHeight * 4u);
    if (pixels.size() != kWidth * kHeight * 4u) return;

    const auto px = [&](std::uint32_t x, std::uint32_t y) {
        const std::size_t o = (static_cast<std::size_t>(y) * kWidth + x) * 4u;
        return std::array<std::uint8_t, 4>{pixels[o], pixels[o + 1], pixels[o + 2], pixels[o + 3]};
    };
    // Header linear gradient: red on left, blue on right; shadow darkens below header at y=92.
    const auto hdr_l = px(32, 52), hdr_r = px(316, 52), bg_ref = px(4, 4), hdr_sh = px(100, 92);
    JAGE_CHECK(hdr_l[0] > 200 && hdr_l[2] < 80);
    JAGE_CHECK(hdr_r[2] > 200 && hdr_r[0] < 80);
    JAGE_CHECK(hdr_sh[0] < bg_ref[0] && hdr_sh[2] < bg_ref[2]);
    // Radial card: bright yellow near (35%, 35%) center, dark blue near bottom-right corner.
    const auto rad_c = px(397, 80), rad_e = px(484, 188);
    JAGE_CHECK(rad_c[0] > 220 && rad_c[1] > 200 && rad_c[2] < 130);
    JAGE_CHECK(rad_e[2] > rad_e[0] && rad_e[0] < 60);
    // Outset box-shadow cutout on translucent card (196..316, 114..186): ring at x=193 is orange, interior at (256, 150) has no orange bleed.
    const auto sh_ring = px(193, 150), sh_in = px(256, 150);
    JAGE_CHECK(sh_ring[0] > 220 && sh_ring[1] > 130 && sh_ring[2] < 60);
    JAGE_CHECK(sh_in[0] < 120 && sh_in[2] > sh_in[0]);
    // Z-index overlap colors match hit-test winners.
    const auto p_top = px(264 + 65, 216 + 55), p_mid_iso = px(264 + 120, 216 + 70), p_iso_c = px(264 + 150, 216 + 70), p_neg = px(264 + 35, 216 + 120);
    JAGE_CHECK(p_top[0] > 200 && p_top[1] < 80);
    JAGE_CHECK(p_mid_iso[2] > 130 && p_mid_iso[0] < 90);
    JAGE_CHECK(p_iso_c[0] > 220 && p_iso_c[1] > 140 && p_iso_c[2] < 120);
    JAGE_CHECK(p_neg[1] > 130 && p_neg[2] > 120 && p_neg[0] < 70);

    const std::string ref_file = std::string(JAGE_UI_REFS) + "/layout-depth.rgba";
    std::vector<std::uint8_t> ref;
    const jage::rhi::Backend backend = dev->capabilities().backend;
    const jage::test::ReferenceLoad loaded = jage::test::load_reference(ref_file, pixels, ref, backend == jage::rhi::Backend::Metal);
    JAGE_CHECK(static_cast<bool>(loaded) || loaded.outcome == jage::test::ReferenceOutcome::Written);
    if (loaded) {
        const std::size_t diff = jage::rhi::compare_reference(pixels, ref, 2);
        if (diff != 0) jage::test::keep_actual(ref_file, pixels);
        JAGE_CHECK(diff == 0);
    }
    dev->wait_idle();
}

JAGE_TEST(render, a_canvas_leaves_the_global_alias_of_an_external_texture_to_its_other_holders) {
    rhi::DeviceDesc dd;
    dd.name = "ui-tests";
    dd.backend = rhi::Backend::Null;
    dd.prefer_native = false;
    dd.device_class = rhi::DeviceClass::Gl31;
    std::unique_ptr<rhi::Device> dev = rhi::create_device(dd);
    JAGE_CHECK(dev != nullptr && dev->capabilities().binding == rhi::BindingModel::TextureSlots);
    if (dev == nullptr) return;
    constexpr std::uint64_t kKey = 0x5157;
    constexpr std::uint32_t kOut = 32;
    rhi::TextureDesc td;
    td.width = td.height = 4;
    td.usage = rhi::TextureUsage::Sampled | rhi::TextureUsage::Bindless | rhi::TextureUsage::CopyDest;
    td.residency = rhi::BindlessResidency::Window;
    td.upload_state = rhi::ResourceState::ShaderRead;
    td.name = "alias-shared";
    const std::vector<std::uint8_t> texels(std::size_t{4} * 4 * 4, 255);
    const rhi::TextureHandle shared = dev->create_texture(td, texels);
    td.name = "alias-other";
    const rhi::TextureHandle other = dev->create_texture(td, texels);
    td.name = "alias-replacement";
    const rhi::TextureHandle replacement = dev->create_texture(td, texels);
    const std::uint32_t index = dev->bindless_index(shared), global = dev->capabilities().bindless_global;
    JAGE_CHECK(index != rhi::kInvalidBindless && index >= global);
    // the shader global's holder takes the alias first
    const std::uint32_t alias = dev->bindless_alias(index, rhi::kBindlessGlobalWindow);
    JAGE_CHECK(alias != rhi::kInvalidBindless && alias < global);
    rhi::TextureDesc cd;
    cd.width = cd.height = kOut;
    cd.usage = rhi::TextureUsage::RenderTarget;
    cd.name = "alias-target";
    const rhi::TextureHandle color = dev->create_texture(cd);
    ui::DrawList list;
    list.image(ui::Rect{0, 0, static_cast<float>(kOut), static_cast<float>(kOut)}, ui::TextureRef{kKey, 4, 4}, ui::Color::rgba(1, 1, 1, 1));
    rhi::CommandList* cl = dev->create_command_list(rhi::QueueType::Graphics, "alias-canvas");
    auto frame = [&](std::initializer_list<ui::CanvasRenderer*> canvases) {
        std::size_t draws = 0;
        dev->begin_frame();
        cl->begin();
        for (ui::CanvasRenderer* c : canvases) {
            c->begin_frame();
            rhi::RenderPassDesc rp;
            rp.name = "alias-canvas";
            rp.color_count = 1;
            rp.colors[0].texture = color;
            cl->begin_render_pass(rp);
            c->render(list, *cl, kOut, kOut, kOut, kOut);
            cl->end_render_pass();
            draws += c->draws();
        }
        cl->end();
        rhi::CommandList* lists[] = {cl};
        dev->wait(rhi::QueueType::Graphics, dev->submit(rhi::QueueType::Graphics, lists));
        dev->end_frame();
        return draws;
    };
    // whether the alias is still the shared texture's: a freed entry goes to the next texture that asks, or the texture gets another
    auto held = [&] {
        const std::uint32_t next = dev->bindless_alias(dev->bindless_index(other), rhi::kBindlessGlobalWindow), again = dev->bindless_alias(index, rhi::kBindlessGlobalWindow);
        if (next == alias || again != alias) std::printf("    the shared texture's alias %u: the next texture took %u, the shared texture now reads through %u\n", alias, next, again);
        return next != alias && again == alias;
    };
    {
        ui::CanvasRenderer first(*dev), second(*dev);
        JAGE_CHECK(first.valid() && second.valid());
        first.set_external_image(kKey, shared);
        second.set_external_image(kKey, shared);
        JAGE_CHECK(frame({&first, &second}) == 2);
        first.set_external_image(kKey, replacement);
        const auto free = dev->bindless_free(rhi::kBindlessGlobalWindow);
        JAGE_CHECK(frame({&first}) == 1 && dev->bindless_free(rhi::kBindlessGlobalWindow) + 1 == free);
        first.set_external_image(kKey, shared);
        JAGE_CHECK(frame({&first, &second}) == 2);
        // one canvas drops the texture; the frames in flight pass, so a deferred return would have run
        first.set_external_image(kKey, {});
        for (int i = 0; i < 4; ++i) (void)frame({&second});
        JAGE_CHECK(held());
    }
    for (int i = 0; i < 4; ++i) (void)frame({});
    JAGE_CHECK(held());
    dev->wait_idle();
    dev->destroy_command_list(cl);
    dev->destroy(color);
    dev->destroy(replacement);
    dev->destroy(other);
    dev->destroy(shared);
}
