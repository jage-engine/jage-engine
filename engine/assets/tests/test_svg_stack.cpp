#include <cstddef>
#include <cstdint>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <initializer_list>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include "jage/assets/vector.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/thread.hpp"
#include "jage/test/test.hpp"
#include "../src/vector/svg_internal.hpp"

// The reader and rasteriser never overflow a stack: nesting bombs run on a worker thread with a 256 KiB stack.

namespace a = jage::assets;
namespace x = jage::assets::svgx;
namespace p = jage::platform;

namespace {

constexpr std::size_t kSmallStack = std::size_t{256} << 10;
constexpr std::size_t kBigStack = std::size_t{16} << 20;
#if defined(_WIN32)
constexpr std::size_t kTinyStack = std::size_t{192} << 10;
#else
constexpr std::size_t kTinyStack = std::size_t{64} << 10;
#endif
// the smallest stack the guard alone runs the nesting bombs on
#if defined(_WIN32)
constexpr std::size_t kGuardStack = std::size_t{192} << 10;
#else
constexpr std::size_t kGuardStack = std::size_t{96} << 10;
#endif

// Runs `fn` on a new thread with a stack of `bytes`; false when the thread did not start.
bool on_stack(std::size_t bytes, const std::function<void()>& fn) {
    return p::run_on_thread_with_stack(bytes, [](void* arg) { (*static_cast<const std::function<void()>*>(arg))(); }, const_cast<std::function<void()>*>(&fn));
}

std::string svg_doc(const std::string& body, const std::string& root_attrs = "") {
    return "<svg xmlns=\"http://www.w3.org/2000/svg\" xmlns:xlink=\"http://www.w3.org/1999/xlink\" viewBox=\"0 0 100 100\" " + root_attrs + ">" + body + "</svg>";
}
std::string repeat(const std::string& s, int n) { std::string o; for (int i = 0; i < n; ++i) o += s; return o; }

// What reading a document and drawing it gives, as bytes: the intermediate and the picture.
struct Outcome {
    bool parsed = false;
    std::string error;
    std::vector<std::uint8_t> blob;
    std::vector<std::uint8_t> pixels;
    std::size_t paths = 0;
    std::uint64_t checks = 0;
    std::size_t low_water = SIZE_MAX, start = 0;
};
Outcome read_and_draw(const std::string& text) {
    Outcome o;
    x::stack_reset_probe();
    o.start = p::current_thread_stack_remaining();
    a::VectorDocument doc;
    o.parsed = a::parse_svg(text, doc, o.error);
    if (o.parsed) {
        o.paths = doc.paths.size();
        o.blob = a::serialize_vector(doc);
        a::VectorDocument back;
        if (a::deserialize_vector(o.blob, back)) o.pixels = a::rasterize_vector(back, 64, 64).pixels;
        else o.pixels = a::rasterize_vector(doc, 64, 64).pixels;
    }
    o.checks = x::stack_checks();
    o.low_water = x::stack_low_water();
    return o;
}
// `guard_only` turns the hop onto a big stack off for the thread, so the last-resort guard (svgx::stack_has) is what keeps it alive
Outcome on_small(const std::string& text, std::size_t stack = kSmallStack, bool guard_only = false) {
    Outcome o;
    JAGE_CHECK(on_stack(stack, [&] { x::g_stack_hop_disabled = guard_only; o = read_and_draw(text); }));
    return o;
}
bool same(const Outcome& l, const Outcome& r) { return l.parsed == r.parsed && l.blob == r.blob && l.pixels == r.pixels; }

// Nesting bombs, each a few KB of text
std::string deep_groups(int depth, const std::string& leaf) { return repeat("<g fill=\"#00f\">", depth) + leaf + repeat("</g>", depth); }
std::string use_chain(int n) {
    std::string s = "<defs><rect id=\"u0\" width=\"10\" height=\"10\" fill=\"#f00\"/></defs>";
    for (int k = 1; k <= n; ++k) s += "<use id=\"u" + std::to_string(k) + "\" href=\"#u" + std::to_string(k - 1) + "\"/>";
    return s;
}
std::string pattern_chain(int n) {
    std::string s = "<defs><pattern id=\"p0\" patternUnits=\"userSpaceOnUse\" width=\"10\" height=\"10\"><rect width=\"5\" height=\"5\" fill=\"#f00\"/></pattern>";
    for (int k = 1; k <= n; ++k) s += "<pattern id=\"p" + std::to_string(k) + "\" patternUnits=\"userSpaceOnUse\" width=\"20\" height=\"20\"><rect width=\"10\" height=\"10\" fill=\"url(#p" + std::to_string(k - 1) + ")\"/></pattern>";
    return s + "</defs><rect width=\"100\" height=\"100\" fill=\"url(#p" + std::to_string(n) + ")\"/>";
}
std::string clip_chain(int n) {
    std::string s = "<defs><clipPath id=\"c0\"><rect width=\"90\" height=\"90\"/></clipPath>";
    for (int k = 1; k <= n; ++k) s += "<clipPath id=\"c" + std::to_string(k) + "\" clip-path=\"url(#c" + std::to_string(k - 1) + ")\"><rect width=\"" + std::to_string(95 - (k % 5)) + "\" height=\"90\"/></clipPath>";
    return s + "</defs><rect width=\"100\" height=\"100\" fill=\"#f00\" clip-path=\"url(#c" + std::to_string(n) + ")\"/>";
}
std::string mask_chain(int n) {
    std::string s = "<defs>";
    for (int k = 0; k < n; ++k) s += "<mask id=\"m" + std::to_string(k) + "\" maskUnits=\"userSpaceOnUse\" x=\"0\" y=\"0\" width=\"100\" height=\"100\"><rect width=\"100\" height=\"100\" fill=\"#fff\"" + (k > 0 ? " mask=\"url(#m" + std::to_string(k - 1) + ")\"" : "") + "/></mask>";
    return s + "</defs><rect width=\"100\" height=\"100\" fill=\"#f00\" mask=\"url(#m" + std::to_string(n - 1) + ")\"/>";
}
std::string filter_image_chain(int n) {
    std::string s = "<defs><g id=\"g0\"><rect width=\"30\" height=\"30\" fill=\"#0f0\"/></g>";
    for (int k = 0; k < n; ++k) {
        s += "<filter id=\"f" + std::to_string(k) + "\" filterUnits=\"userSpaceOnUse\" x=\"0\" y=\"0\" width=\"100\" height=\"100\"><feImage href=\"#g" + std::to_string(k) + "\"/></filter>";
        s += "<g id=\"g" + std::to_string(k + 1) + "\" filter=\"url(#f" + std::to_string(k) + ")\"><rect width=\"40\" height=\"40\" fill=\"#00f\"/></g>";
    }
    return s + "</defs><rect width=\"100\" height=\"100\" fill=\"#f00\" filter=\"url(#f" + std::to_string(n - 1) + ")\"/>";
}
std::string effect_nest(const char* attr, int n) {
    return "<defs><clipPath id=\"c\"><rect width=\"100\" height=\"100\"/></clipPath><mask id=\"m\" maskUnits=\"userSpaceOnUse\" x=\"0\" y=\"0\" width=\"100\" height=\"100\"><rect width=\"100\" height=\"100\" fill=\"#fff\"/></mask><filter id=\"f\" filterUnits=\"userSpaceOnUse\" x=\"0\" y=\"0\" width=\"100\" height=\"100\"><feOffset dx=\"1\"/></filter></defs>" +
           repeat(std::string("<g ") + attr + ">", n) + "<rect width=\"100\" height=\"100\" fill=\"#f00\"/>" + repeat("</g>", n);
}
std::string selector_bomb(const std::string& open, const std::string& close, int n, const std::string& core) {
    return "<style>rect" + repeat(open, n) + core + repeat(close, n) + " { fill: #0f0 }</style><rect width=\"100\" height=\"100\"/>";
}

// every nesting the reader draws, as a list for the loops below
struct Bomb { const char* name; std::string svg; };
const std::vector<Bomb>& bombs() {
    static const std::vector<Bomb> list = [] {
    std::vector<Bomb> v;
    v.push_back({"deep groups 510", svg_doc(deep_groups(510, "<rect width=\"50\" height=\"50\"/>"))});
    v.push_back({"deep groups 600", svg_doc(deep_groups(600, "<rect width=\"50\" height=\"50\"/>"))});
    v.push_back({"use chain 40", svg_doc(use_chain(40))});
    v.push_back({"patterns 40", svg_doc(pattern_chain(40))});
    v.push_back({"clip paths 40", svg_doc(clip_chain(40))});
    v.push_back({"masks 60", svg_doc(mask_chain(60))});
    v.push_back({"feImage 40", svg_doc(filter_image_chain(40))});
    v.push_back({"clip-path 40", svg_doc(effect_nest("clip-path=\"url(#c)\"", 40))});
    v.push_back({"mask 40", svg_doc(effect_nest("mask=\"url(#m)\"", 40))});
    v.push_back({"filter 40", svg_doc(effect_nest("filter=\"url(#f)\"", 40))});
    v.push_back({"is 1000", svg_doc(selector_bomb(":is(", ")", 1000, "rect"))});
    v.push_back({"not 1000", svg_doc(selector_bomb(":not(", ")", 1000, "circle"))});
    v.push_back({"has 1000", svg_doc(selector_bomb(":has(", ")", 1000, "circle"))});
    v.push_back({"nth-child of 1000", svg_doc(selector_bomb(":nth-child(1 of ", ")", 1000, "rect"))});
    v.push_back({"media parens 1000", svg_doc("<style>@media " + repeat("(", 1000) + "width > 1px" + repeat(")", 1000) + " { rect { fill: #0f0 } }</style><rect width=\"100\" height=\"100\"/>")});
    v.push_back({"supports parens 1000", svg_doc("<style>@supports " + repeat("(", 1000) + "fill: red" + repeat(")", 1000) + " { rect { fill: #0f0 } }</style><rect width=\"100\" height=\"100\"/>")});
    v.push_back({"at-rules 1000", svg_doc("<style>" + repeat("@media screen { ", 1000) + "rect { fill: #0f0 }" + repeat(" }", 1000) + "</style><rect width=\"100\" height=\"100\"/>")});
    v.push_back({"color-mix 1000", svg_doc("<rect width=\"100\" height=\"100\" fill=\"" + repeat("color-mix(in srgb, ", 1000) + "red" + repeat(", blue)", 1000) + "\"/>")});
    v.push_back({"light-dark 1000", svg_doc("<rect width=\"100\" height=\"100\" fill=\"" + repeat("light-dark(", 1000) + "red, blue" + repeat(", blue)", 1000) + "\"/>")});
    std::string descendant = "<style>";
    for (int k = 0; k < 500; ++k) descendant += "g ";
    descendant += "rect { fill: #0f0 }</style>" + deep_groups(500, "<rect width=\"50\" height=\"50\"/>");
    v.push_back({"descendant 500 on 500", svg_doc(descendant)});
    std::string siblings = "<style>";
    for (int k = 0; k < 299; ++k) siblings += "rect ~ ";
    siblings += "rect { fill: #0f0 }</style>" + repeat("<rect width=\"10\" height=\"10\"/>", 300);
    v.push_back({"subsequent siblings 300", svg_doc(siblings)});
    std::string transform_boxes;
    for (int k = 0; k < 300; ++k) transform_boxes += "<g style=\"transform-box: fill-box; transform: translate(0.1px, 0)\">";
    transform_boxes += "<rect width=\"10\" height=\"10\" fill=\"#f00\"/>" + repeat("</g>", 300);
    v.push_back({"transform-box 300", svg_doc(transform_boxes)});
    std::string symbols = "<defs><symbol id=\"s0\" viewBox=\"0 0 10 10\"><rect width=\"10\" height=\"10\" fill=\"#f00\"/></symbol>";
    for (int k = 1; k <= 31; ++k) symbols += "<symbol id=\"s" + std::to_string(k) + "\" viewBox=\"0 0 10 10\"><use href=\"#s" + std::to_string(k - 1) + "\" width=\"10\" height=\"10\"/></symbol>";
    symbols += "</defs><use href=\"#s31\" width=\"100\" height=\"100\"/>";
    v.push_back({"symbols 31", svg_doc(symbols)});
    std::string nested_svg = repeat("<svg width=\"90\" height=\"90\" x=\"1\" y=\"1\">", 400) + "<rect width=\"50\" height=\"50\"/>" + repeat("</svg>", 400);
    v.push_back({"nested svg 400", svg_doc(nested_svg)});
    return v;
    }();
    return list;
}

}  // namespace

JAGE_TEST(svg_stack, a_600_deep_document_is_refused_and_a_512_deep_one_is_drawn_on_a_small_stack) {
    const std::string refused = svg_doc(deep_groups(600, "<rect width=\"50\" height=\"50\"/>"));
    const Outcome small = on_small(refused);
    JAGE_CHECK(!small.parsed && small.error.find("nested too deeply") != std::string::npos);
    // svg + 510 groups + rect: 512 elements deep, the most the reader takes
    const std::string deepest = svg_doc(deep_groups(510, "<rect width=\"50\" height=\"50\"/>"));
    const Outcome edge_small = on_small(deepest);
    Outcome edge_big;
    JAGE_CHECK(on_stack(kBigStack, [&] { edge_big = read_and_draw(deepest); }));
    JAGE_CHECK(edge_small.parsed && edge_small.paths == 1 && same(edge_small, edge_big));
    // one more is refused
    JAGE_CHECK(!on_small(svg_doc(deep_groups(511, "<rect width=\"50\" height=\"50\"/>"))).parsed);
}

namespace {
// every bomb read and drawn on the main thread and on 256 KiB, once for the suite
struct Baseline { Outcome main_thread, small; };
const std::vector<Baseline>& baselines() {
    static const std::vector<Baseline> list = [] {
        std::vector<Baseline> v;
        for (const Bomb& b : bombs()) v.push_back({read_and_draw(b.svg), on_small(b.svg)});
        return v;
    }();
    return list;
}
bool is_one_of(const std::string& name, std::initializer_list<const char*> names) {
    for (const char* n : names) if (name == n) return true;
    return false;
}
}  // namespace

JAGE_TEST(svg_stack, nesting_bombs_are_the_same_on_a_small_stack_and_survive_the_guard_alone) {
    const std::vector<Baseline>& base = baselines();
    for (std::size_t i = 0; i < bombs().size(); ++i) {
        const Bomb& b = bombs()[i];
        const std::string name = b.name;
        const Outcome& small = base[i].small;
        // drawn, and the picture of the main thread's: use chains, nested viewports, selectors, conditions and colours
        if (is_one_of(name, {"use chain 40", "symbols 31", "nested svg 400", "transform-box 300", "is 1000", "not 1000", "has 1000", "nth-child of 1000",
                             "descendant 500 on 500", "subsequent siblings 300", "media parens 1000", "supports parens 1000", "at-rules 1000", "color-mix 1000", "light-dark 1000"})) {
            if (!(small.parsed && same(small, base[i].main_thread))) std::printf("    %s\n", b.name);
            JAGE_CHECK(small.parsed && same(small, base[i].main_thread));
        }
        // of 40 uses the ones deeper than the limit of 32 draw nothing
        if (name == "use chain 40") JAGE_CHECK(small.paths == 32);
        if (is_one_of(name, {"is 1000", "not 1000", "has 1000", "nth-child of 1000", "descendant 500 on 500", "subsequent siblings 300"})) {
            // nested 1000 deep is an invalid selector (rule dropped, rect stays black); a long matching chain applies
            const bool green = small.pixels.size() > 4 && small.pixels[(3 * 64 + 3) * 4 + 1] == 255;
            const bool expect_green = name == "descendant 500 on 500" || name == "subsequent siblings 300";
            if (green != expect_green) std::printf("    %s green=%d\n", b.name, green ? 1 : 0);
            JAGE_CHECK(green == expect_green);
        }
        // the guard alone: no crash is the check; a level that does not fit is not drawn
        if (is_one_of(name, {"patterns 40", "clip paths 40", "masks 60", "feImage 40", "clip-path 40", "mask 40", "filter 40"})) JAGE_CHECK(on_small(b.svg, kGuardStack, true).parsed);
    }
    // every use of a chain draws the rect once: 30 uses draw 30
    JAGE_CHECK(on_small(svg_doc(use_chain(30))).paths == 30);
    // nesting inside the limit of 16 still works, on a small stack too
    for (const std::pair<const char*, const char*> kind : {std::pair{":is(", "rect"}, std::pair{":not(", "circle"}, std::pair{":where(", "rect"}, std::pair{":has(", "circle"}}) {
        const std::string text = svg_doc(selector_bomb(kind.first, ")", 3, kind.second) + "<circle r=\"1\"/>");
        const bool expect_green = std::string(kind.first) != ":has(";  // the rect has no circle inside it
        const Outcome small = on_small(text);
        JAGE_CHECK(small.parsed && (small.pixels[(3 * 64 + 3) * 4 + 1] == 255) == expect_green);
    }
}

namespace {
struct JobProbe { Outcome* out; const std::string* text; std::atomic<bool> done{false}; std::size_t stack = 0; };
}  // namespace

JAGE_TEST(svg_stack, the_output_is_a_function_of_the_input_on_every_thread) {
    // the derivation key has no stack: main, 256 KiB, default std::thread and job-worker threads give the same bytes; one bomb per hop site runs on the last two
    jage::jobs::start(3);
    const std::vector<Baseline>& base = baselines();
    for (std::size_t i = 0; i < bombs().size(); ++i) {
        const Bomb& b = bombs()[i];
        const Outcome& main_thread = base[i].main_thread;
        if (!same(main_thread, base[i].small)) std::printf("    %s\n", b.name);
        JAGE_CHECK(same(main_thread, base[i].small));
        if (!is_one_of(b.name, {"deep groups 510", "symbols 31", "is 1000", "media parens 1000", "patterns 40", "feImage 40"})) continue;
        Outcome plain;
        std::thread t([&] { plain = read_and_draw(b.svg); });  // deliberately std::thread: its default stack is the case under test
        t.join();
        JobProbe probe{&plain, &b.svg};
        Outcome worker;
        probe.out = &worker;
        jage::jobs::run(jage::jobs::JobDesc{"svg-stack", "assets", [&probe] {
            probe.stack = p::current_thread_stack_remaining();
            *probe.out = read_and_draw(*probe.text);
            probe.done.store(true, std::memory_order_release);
        }});
        while (!probe.done.load(std::memory_order_acquire)) p::yield_thread();
        if (!(same(main_thread, plain) && same(main_thread, worker))) std::printf("    %s\n", b.name);
        JAGE_CHECK(same(main_thread, plain) && same(main_thread, worker));
        JAGE_CHECK(probe.stack > p::kJobWorkerStackBytes - (std::size_t{256} << 10));  // a job worker has the 8 MiB the platform gives it
    }
    jage::jobs::stop();
}

namespace {
a::VecPath square(float x0, float y0, float x1, float y1, std::uint32_t fill) {
    a::VecPath p;
    a::VecContour c;
    c.start = {x0, y0};
    c.closed = true;
    for (const a::VecPoint q : {a::VecPoint{x1, y0}, a::VecPoint{x1, y1}, a::VecPoint{x0, y1}}) { a::VecSegment s; s.end = q; c.segments.push_back(s); }
    p.contours.push_back(c);
    p.fill = fill;
    return p;
}
}  // namespace

namespace {
// Tables the reader never writes: deep patterns, clip path and mask chains, nested layers, a self-filtering feImage.
struct Hostile { const char* name; a::VectorDocument doc; };
std::vector<Hostile> hostile_docs() {
    // 100 patterns, each painting a rect with the one before it
    a::VectorDocument pats;
    pats.width = pats.height = 100;
    for (int k = 0; k < 100; ++k) {
        a::VecPattern pat;
        pat.width = pat.height = 20;
        a::VecPath r = square(0, 0, 10, 10, 0xFF0000FF);
        if (k > 0) r.fill_pattern = k - 1;
        pat.paths.push_back(r);
        pats.patterns.push_back(pat);
    }
    a::VecPath top = square(0, 0, 100, 100, 0);
    top.fill_pattern = 99;
    pats.paths.push_back(top);
    // 64 clip paths, each clipped by the one before it
    a::VectorDocument clips;
    clips.width = clips.height = 100;
    for (int k = 0; k < 65; ++k) {
        a::VecClipPath cp;
        cp.shapes.push_back(square(0, 0, 95, 95, 0xFFFFFFFF));
        if (k > 0) cp.clip_paths.push_back(k - 1);
        clips.clip_paths.push_back(cp);
    }
    a::VecPath clipped = square(0, 0, 100, 100, 0xFF0000FF);
    clipped.clip_paths.push_back(64);
    clips.paths.push_back(clipped);
    // 64 layers over the same path, nested; 16 masks in a chain
    a::VectorDocument layers;
    layers.width = layers.height = 100;
    layers.paths.push_back(square(0, 0, 100, 100, 0xFF0000FF));
    for (int k = 0; k < 64; ++k) { a::VecLayer l; l.first = 0; l.count = 1; l.opacity = 0.99f; layers.layers.push_back(l); }
    a::VectorDocument masks;
    masks.width = masks.height = 100;
    for (int k = 0; k < 16; ++k) {
        a::VecMask m;
        m.paths.push_back(square(0, 0, 100, 100, 0xFFFFFFFF));
        if (k > 0) { a::VecLayer l; l.first = 0; l.count = 1; l.mask = k - 1; m.layers.push_back(l); }
        masks.masks.push_back(m);
    }
    masks.paths.push_back(square(0, 0, 100, 100, 0xFF0000FF));
    { a::VecLayer l; l.first = 0; l.count = 1; l.mask = 15; masks.layers.push_back(l); }
    // a filter whose feImage shows content that is filtered by the same filter: the rasteriser follows it 8 deep
    a::VectorDocument images;
    images.width = images.height = 100;
    {
        a::VecFilter f;
        f.width = f.height = 100;
        a::VecFilterPrimitive fp;
        fp.op = a::VecFilterOp::Image;
        fp.content = 0;
        f.primitives.push_back(fp);
        images.filters.push_back(f);
        a::VecMask m;
        m.paths.push_back(square(10, 10, 60, 60, 0x00FF00FF));
        a::VecLayer l;
        l.first = 0; l.count = 1; l.filter = 0;
        m.layers.push_back(l);
        images.masks.push_back(m);
        images.paths.push_back(square(0, 0, 100, 100, 0xFF0000FF));
        images.layers.push_back(l);
    }
    std::vector<Hostile> v;
    v.push_back({"patterns 100", pats});
    v.push_back({"clip paths 65", clips});
    v.push_back({"layers 64", layers});
    v.push_back({"masks 16", masks});
    v.push_back({"feImage self", images});
    return v;
}
}  // namespace

JAGE_TEST(svg_stack, hostile_tables_are_drawn_without_recursion_on_a_tiny_stack) {
    // 64 KiB (192 KiB on Windows): the picture equals the big-stack one; with the guard alone it must not crash.
    for (const Hostile& h : hostile_docs()) {
        std::vector<std::uint8_t> hopped, guarded, big;
        JAGE_CHECK(on_stack(kTinyStack, [&] { hopped = a::rasterize_vector(h.doc, 64, 64).pixels; }));
        JAGE_CHECK(on_stack(kTinyStack, [&] { x::g_stack_hop_disabled = true; guarded = a::rasterize_vector(h.doc, 64, 64).pixels; }));
        JAGE_CHECK(on_stack(kBigStack, [&] { big = a::rasterize_vector(h.doc, 64, 64).pixels; }));
        JAGE_CHECK(!hopped.empty() && !guarded.empty() && hopped == big);
    }
    // a blob that nests brackets 300 deep is refused before the parser sees it
    std::string deep = "JAGEVEC5{\"width\":1,\"height\":1,\"x\":" + repeat("[", 300) + repeat("]", 300) + "}";
    a::VectorDocument out;
    bool loaded = true;
    JAGE_CHECK(on_stack(kTinyStack, [&] { loaded = a::deserialize_vector(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(deep.data()), deep.size()), out); }));
    JAGE_CHECK(!loaded);
}

JAGE_TEST(svg_stack_budget, the_per_level_budgets_cover_what_a_level_uses) {
    // Stack depth at the checks of each bomb on a big stack against the per-level constants; ASan and TSan are largest.
    struct Budget { const char* name; std::size_t bytes; };
    constexpr std::size_t sel = x::kSelectorLevelBytes, cond = x::kConditionLevelBytes, build = x::kBuildLevelBytes, ras = x::kRasterLevelBytes, smp = x::kSampleLevelBytes;
    const Budget budgets[] = {
        {"is 1000", 17 * sel}, {"not 1000", 17 * sel}, {"has 1000", 17 * sel}, {"nth-child of 1000", 17 * sel},
        {"media parens 1000", 17 * cond}, {"supports parens 1000", 17 * cond}, {"color-mix 1000", 9 * cond}, {"light-dark 1000", 9 * cond},
        {"patterns 40", 33 * build}, {"masks 60", 17 * build}, {"clip paths 40", 17 * build}, {"feImage 40", 17 * build + 9 * ras},
        {"patterns 100", 33 * smp}, {"feImage self", 9 * ras},
    };
    for (const Budget& bg : budgets) {
        std::size_t used = 0;
        std::uint64_t checks = 0;
        JAGE_CHECK(on_stack(kBigStack, [&] {
            x::stack_reset_probe();
            const std::size_t start = p::current_thread_stack_remaining();
            bool found = false;
            for (const Bomb& b : bombs()) if (std::string(b.name) == bg.name) { a::VectorDocument d; std::string e; if (a::parse_svg(b.svg, d, e)) (void)a::rasterize_vector(d, 64, 64); found = true; }
            for (const Hostile& h : hostile_docs()) if (std::string(h.name) == bg.name) { (void)a::rasterize_vector(h.doc, 64, 64); found = true; }
            checks = found ? x::stack_checks() : 0;
            used = start - x::stack_low_water();
        }));
        if (checks == 0 || used > bg.bytes || std::getenv("JAGE_STACK_REPORT") != nullptr) std::printf("    %s: %llu checks, %zu bytes used, %zu promised\n", bg.name, static_cast<unsigned long long>(checks), used, bg.bytes);
        JAGE_CHECK(checks > 0 && used <= bg.bytes);
    }
}
