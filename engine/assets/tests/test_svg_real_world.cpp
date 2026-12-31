#include <clocale>
#include <cstdio>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>

#include "jage/assets/vector.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/test/test.hpp"
#include "../src/vector/svg_internal.hpp"

// Real icon exports: CSS colour syntaxes, currentColor, <style> sheets, <use>, <symbol>, nested <svg> and <pattern>.

namespace a = jage::assets;
namespace p = jage::platform;

namespace {

std::string fixtures_dir() { std::string d; if (p::get_env("JAGE_ASSETS_FIXTURES", d)) return d; return p::normalize(p::join(p::executable_directory(), "../../../engine/assets/tests/fixtures")); }
std::string read_fixture(const char* name) { std::string t; (void)p::read_text(p::join(p::join(fixtures_dir(), "vector"), name), t); return t; }

std::string svg_doc(const std::string& body, const std::string& root_attrs = "") {
    return "<svg xmlns=\"http://www.w3.org/2000/svg\" xmlns:xlink=\"http://www.w3.org/1999/xlink\" viewBox=\"0 0 100 100\" " + root_attrs + ">" + body + "</svg>";
}
a::VectorDocument parse(const std::string& text) {
    a::VectorDocument doc;
    std::string error;
    if (!a::parse_svg(text, doc, error)) doc = a::VectorDocument{};
    return doc;
}
a::Image render_text(const std::string& text, std::uint32_t w = 100, std::uint32_t h = 100) { return a::rasterize_vector(parse(text), w, h); }
a::Image render(const std::string& body, const std::string& root_attrs = "") { return render_text(svg_doc(body, root_attrs)); }
const std::uint8_t* px(const a::Image& img, std::uint32_t x, std::uint32_t y) { return img.pixels.data() + (static_cast<std::size_t>(y) * img.width + x) * 4; }
bool is(const a::Image& img, std::uint32_t x, std::uint32_t y, int r, int g, int b, int al, int tol = 1) {
    const std::uint8_t* c = px(img, x, y);
    return std::abs(c[0] - r) <= tol && std::abs(c[1] - g) <= tol && std::abs(c[2] - b) <= tol && std::abs(c[3] - al) <= tol;
}
bool empty(const a::Image& img, std::uint32_t x, std::uint32_t y) { return px(img, x, y)[3] == 0; }
bool red(const a::Image& img, std::uint32_t x, std::uint32_t y) { return is(img, x, y, 255, 0, 0, 255, 0); }

constexpr std::uint32_t kBlack = 0x000000FFu;
// the fill of the first path of a document made of `body`
std::uint32_t first_fill(const std::string& body, const std::string& root_attrs = "") {
    const a::VectorDocument d = parse(svg_doc(body, root_attrs));
    return d.paths.empty() ? 0xDEADBEEFu : d.paths[0].fill;
}
constexpr std::uint32_t kInherited = 0x123456FFu;
constexpr std::uint32_t kGreen = 0x00FF00FFu, kRed = 0xFF0000FFu, kBlue = 0x0000FFFFu;

// One 'G' per path of `body` whose fill is #0f0 after the rule `selector{fill:#0f0}`, '.' for the others.
std::string hits(const std::string& selector, std::string body) {
    for (std::size_t at = body.find("<rect"); at != std::string::npos; at = body.find("<rect", at + 5)) body.insert(at + 5, " width=\"1\" height=\"1\"");  // a rect needs a size to draw
    const a::VectorDocument d = parse(svg_doc("<style>" + selector + "{fill:#0f0}</style>" + body));
    std::string out;
    for (const a::VecPath& path : d.paths) out += path.fill == kGreen ? 'G' : '.';
    return out;
}
}  // namespace

// ---- currentColor: SVG 2 painting 13.2 and 13.3, CSS Color 4 section 6.4 ("computes to itself": inherited as the keyword)

JAGE_TEST(svg_color, current_color_for_fill_and_stroke) {
    JAGE_CHECK(first_fill("<rect width=\"1\" height=\"1\" fill=\"currentColor\"/>") == kBlack);  // the initial value of color is black
    JAGE_CHECK(first_fill("<g color=\"#f00\"><rect width=\"1\" height=\"1\" fill=\"currentColor\"/></g>") == kRed);
    JAGE_CHECK(first_fill("<rect width=\"1\" height=\"1\" color=\"#0f0\" fill=\"CURRENTCOLOR\"/>") == kGreen);
    JAGE_CHECK(first_fill("<rect width=\"1\" height=\"1\" style=\"color: blue; fill: currentcolor\"/>") == kBlue);
    const a::VectorDocument d = parse(svg_doc("<g color=\"#f00\"><rect width=\"1\" height=\"1\" fill=\"none\" stroke=\"currentColor\"/></g>"));
    JAGE_CHECK(d.paths.size() == 1 && d.paths[0].stroke == kRed && (d.paths[0].fill & 0xFF) == 0);
    // the keyword is what inherits: a descendant with its own color paints with its own colour
    JAGE_CHECK(first_fill("<g fill=\"currentColor\" color=\"red\"><rect width=\"1\" height=\"1\" color=\"blue\"/></g>") == kBlue);
    // the colour is whatever `color` is where the paint is used, also through three levels
    JAGE_CHECK(first_fill("<g fill=\"currentColor\"><g color=\"#0f0\"><rect width=\"1\" height=\"1\"/></g></g>") == kGreen);
    // color: currentColor takes the inherited colour; an alpha in color reaches the paint
    JAGE_CHECK(first_fill("<g color=\"#f00\"><g color=\"currentColor\"><rect width=\"1\" height=\"1\" fill=\"currentColor\"/></g></g>") == kRed);
    JAGE_CHECK(first_fill("<g color=\"rgba(255,0,0,0.5)\"><rect width=\"1\" height=\"1\" fill=\"currentColor\" fill-opacity=\"0.5\"/></g>") == 0xFF000040u);
    // the root element carries presentation as well: the icon-set layout fill="none" stroke="currentColor" on <svg>
    const a::VectorDocument lucide = parse(svg_doc("<path d=\"M10 50 H90\"/>", "fill=\"none\" stroke=\"currentColor\" stroke-width=\"10\" color=\"#0000ff\""));
    JAGE_CHECK(lucide.paths.size() == 1 && lucide.paths[0].stroke == kBlue && (lucide.paths[0].fill & 0xFF) == 0);
    const a::Image img = a::rasterize_vector(lucide, 100, 100);
    JAGE_CHECK(is(img, 50, 50, 0, 0, 255, 255, 0) && is(img, 50, 45, 0, 0, 255, 255, 0) && empty(img, 50, 20));  // the band covers y 45 to 55
}

// ---- <style> sheets and the cascade: SVG 2 styling 6.2 and 6.6, CSS Cascade 4 section 6.1, Selectors 4 sections 6, 13, 15

JAGE_TEST(svg_style, cascade_order_of_attributes_sheets_style_attribute_and_important) {
    const std::string r = "<rect class=\"c\" id=\"i\" width=\"1\" height=\"1\"";
    JAGE_CHECK(first_fill(r + " fill=\"#f00\"/>") == kRed);                                                                 // attribute alone
    JAGE_CHECK(first_fill("<style>rect{fill:#0f0}</style>" + r + " fill=\"#f00\"/>") == kGreen);                            // sheet beats presentation attribute
    JAGE_CHECK(first_fill("<style>*{fill:#0f0}</style>" + r + " fill=\"#f00\"/>") == kGreen);                               // even the universal selector (specificity 0)
    JAGE_CHECK(first_fill("<style>#i{fill:#0f0}</style>" + r + " fill=\"#f00\" style=\"fill:#00f\"/>") == kBlue);           // style attribute beats the sheet
    JAGE_CHECK(first_fill("<style>rect{fill:#0f0 !important}</style>" + r + " style=\"fill:#00f\"/>") == kGreen);           // !important in the sheet beats it
    JAGE_CHECK(first_fill("<style>rect{fill:#0f0 !important}</style>" + r + " style=\"fill:#00f !important\"/>") == kBlue);  // and an important style attribute beats that
    JAGE_CHECK(first_fill("<style>.c{fill:#f00 !important} #i{fill:#00f}</style>" + r + "/>") == kRed);                    // importance before specificity
    JAGE_CHECK(first_fill("<style>#i{fill:#0f0 !important} .c{fill:#f00 !important}</style>" + r + "/>") == kGreen);        // among important ones: specificity
    JAGE_CHECK(first_fill("<style>.c{fill : #0f0 ! important}</style>" + r + "/>") == kGreen);                              // whitespace around the bang
    JAGE_CHECK(first_fill("<style>.c{FILL:GREEN}</style>" + r + "/>") == 0x008000FFu);                                      // property names and keywords: any case
    // an !important declaration in a presentation attribute is an invalid value (SVG 2 styling 6.6)
    JAGE_CHECK(first_fill("<g fill=\"#123456\">" + r + " fill=\"#0f0 !important\"/></g>") == kInherited);
    // an invalid declaration is dropped: the next lower one applies
    JAGE_CHECK(first_fill("<style>rect{fill:bogus}</style>" + r + " fill=\"#f00\"/>") == kRed);
    JAGE_CHECK(first_fill("<style>rect{fill:#0f0}</style>" + r + " style=\"fill:bogus\"/>") == kGreen);
    JAGE_CHECK(first_fill("<style>rect{fill:#0f0} #i{fill:rgb(1,2)}</style>" + r + "/>") == kGreen);
    // the style attribute alone, with comments, a trailing semicolon, a url() holding a semicolon and uppercase names
    JAGE_CHECK(first_fill(r + " style=\"/* c */ FILL: #0f0 ; ; stroke:url(data:x;y);\"/>") == kGreen);
}

JAGE_TEST(svg_style, combinators_and_selector_lists) {
    const std::string tree = "<g class=\"o\"><g><rect/></g><rect/></g>";
    JAGE_CHECK(hits(".o > rect", tree) == ".G");   // child: only the rect whose parent is .o
    JAGE_CHECK(hits(".o rect", tree) == "GG");     // descendant
    JAGE_CHECK(hits("g > g > rect", tree) == "G."); // the nested one
    JAGE_CHECK(hits("svg > g rect", tree) == "GG" && hits("svg rect", tree) == "GG" && hits("svg > rect", tree) == "..");
    const std::string sib = "<rect class=\"a\"/><rect/><rect class=\"z\"/>";
    JAGE_CHECK(hits(".a + rect", sib) == ".G.");   // next sibling
    JAGE_CHECK(hits(".a ~ rect", sib) == ".GG");   // any later sibling
    JAGE_CHECK(hits(".a ~ .z", sib) == "..G");
    JAGE_CHECK(hits("rect + rect + rect", sib) == "..G");
    JAGE_CHECK(hits(".z, .a", sib) == "G.G");      // a list matches by any of its selectors
    JAGE_CHECK(hits(".a,\n.z", sib) == "G.G");
    JAGE_CHECK(hits("g>rect", "<g><rect/></g>") == "G" && hits("g   >   rect", "<g><rect/></g>") == "G");
    JAGE_CHECK(hits(":root", "<rect/>") == "G");   // fill on the root element inherits into the rect
}

JAGE_TEST(svg_style, attribute_selectors) {
    const std::string body = "<rect width=\"1\" height=\"1\" data-k=\"alpha-beta\" lang=\"en-US\" class=\"x y\" xlink:href=\"#q\"/>";
    struct Case { const char* selector; bool match; };
    const Case cases[] = {
        {"[data-k]", true}, {"[nope]", false}, {"[data-k=\"alpha-beta\"]", true}, {"[data-k=alpha-beta]", true}, {"[data-k='alpha-beta']", true}, {"[data-k=\"alpha\"]", false},
        {"[data-k^=\"alpha\"]", true}, {"[data-k^=\"beta\"]", false}, {"[data-k$=\"beta\"]", true}, {"[data-k$=\"alpha\"]", false}, {"[data-k*=\"ha-b\"]", true}, {"[data-k*=\"zz\"]", false},
        {"[lang|=\"en\"]", true}, {"[lang|=\"en-US\"]", true}, {"[lang|=\"e\"]", false}, {"[class~=\"y\"]", true}, {"[class~=\"z\"]", false}, {"[data-k~=\"alpha\"]", false},
        {"[data-k=\"ALPHA-BETA\" i]", true}, {"[data-k=\"ALPHA-BETA\"]", false}, {"[data-k=\"ALPHA-BETA\" s]", false}, {"[data-k^=\"\"]", false}, {"[ data-k = \"alpha-beta\" ]", true},
        {"rect[data-k][lang]", true}, {"rect[data-k][nolang]", false}, {"[xlink\\:href]", true}, {"[xlink\\:href=\"#q\"]", true},
    };
    for (const Case& c : cases) JAGE_CHECK(hits(c.selector, body) == (c.match ? "G" : "."));
    // an attribute selector adds to the class level of the specificity
    JAGE_CHECK(first_fill("<style>[data-k]{fill:#0f0} rect{fill:#f00}</style>" + body) == kGreen);
}

JAGE_TEST(svg_style, structural_and_unsupported_pseudo_classes) {
    const std::string three = "<g><rect/><rect/><rect/></g>";
    JAGE_CHECK(hits("rect:first-child", three) == "G..");
    JAGE_CHECK(hits("rect:last-child", three) == "..G");
    JAGE_CHECK(hits("rect:nth-child(2)", three) == ".G.");
    JAGE_CHECK(hits("rect:nth-child(odd)", three) == "G.G" && hits("rect:nth-child(2n+1)", three) == "G.G" && hits("rect:nth-child(even)", three) == ".G.");
    JAGE_CHECK(hits("rect:nth-child(-n+2)", three) == "GG." && hits("rect:nth-child(n+2)", three) == ".GG");
    JAGE_CHECK(hits("rect:nth-last-child(1)", three) == "..G" && hits("rect:nth-last-child(2)", three) == ".G.");
    JAGE_CHECK(hits("rect:only-child", three) == "..." && hits("rect:only-child", "<g><rect/></g>") == "G");
    JAGE_CHECK(hits("rect:not(:first-child)", three) == ".GG" && hits("rect:not(:first-child):not(:last-child)", three) == ".G.");
    JAGE_CHECK(hits("rect:empty", three) == "GGG" && hits("g:empty", "<g/><rect/>") == ".");  // the empty <g/> draws nothing and its fill reaches no sibling
    JAGE_CHECK(hits("rect:hover", three) == "..." && hits("rect:focus", three) == "..." && hits("rect::before", three) == "..." && hits("rect:unknown-thing(3)", three) == "...");
    JAGE_CHECK(hits("rect:hover, rect:last-child", three) == "..G");  // only the unsupported selector never matches
    JAGE_CHECK(hits("rect:unknown-thing, rect:last-child", three) == "...");  // an unknown pseudo-class invalidates the whole rule (Selectors 4)
    JAGE_CHECK(hits(":is(rect, circle):not(.q)", three) == "GGG");
}

// ---- <use>, <symbol> and nested <svg>: SVG 2 struct 5.1.4, 5.4, 5.5; coords 8.2

JAGE_TEST(svg_use, position_transform_order_and_references) {
    const std::string def = "<defs><rect id=\"r\" width=\"10\" height=\"10\" fill=\"#f00\"/></defs>";
    const a::Image at = render(def + "<use href=\"#r\" x=\"20\" y=\"30\"/>");
    JAGE_CHECK(red(at, 25, 35) && red(at, 20, 30) && red(at, 29, 39) && empty(at, 15, 35) && empty(at, 30, 40) && empty(at, 5, 5));  // the definition itself draws nothing
    JAGE_CHECK(red(render(def + "<use xlink:href=\"#r\" x=\"20\" y=\"30\"/>"), 25, 35));  // the deprecated attribute
    JAGE_CHECK(red(render(def + "<use xlink:href=\"#nothere\" href=\"#r\" x=\"20\"/>"), 25, 5));  // href wins over xlink:href
    // translate(x, y) is appended to the right of the transform list: scale(2) translate(10 10) maps the origin to (20, 20)
    const a::Image order = render(def + "<use href=\"#r\" transform=\"scale(2)\" x=\"10\" y=\"10\"/>");
    JAGE_CHECK(red(order, 25, 25) && red(order, 39, 39) && empty(order, 15, 15) && empty(order, 45, 45) && empty(order, 19, 19));
    // the referenced element keeps its own transform, applied inside the use's
    JAGE_CHECK(red(render("<defs><g id=\"g\" transform=\"translate(10,0)\"><rect width=\"10\" height=\"10\" fill=\"#f00\"/></g></defs><use href=\"#g\" x=\"20\"/>"), 35, 5));
    // a reference to a missing id, to another document or to nothing draws nothing, and does not stop the rest
    JAGE_CHECK(parse(svg_doc(def + "<use href=\"#nothere\"/><use href=\"other.svg#r\"/><use/><use href=\"#\"/>")).paths.empty());
    // a use is hidden by display none, and the referenced element's own display is honoured
    JAGE_CHECK(parse(svg_doc(def + "<use href=\"#r\" display=\"none\"/>")).paths.empty());
    JAGE_CHECK(parse(svg_doc("<defs><rect id=\"h\" display=\"none\" width=\"1\" height=\"1\"/></defs><use href=\"#h\"/>")).paths.empty());
    // width and height on a use have no effect when the target is not a viewport (struct 5.5.2)
    JAGE_CHECK(red(render(def + "<use href=\"#r\" width=\"0\" height=\"0\"/>"), 5, 5));
    // a forward reference works: the target may come after the use
    JAGE_CHECK(red(render("<use href=\"#r\" x=\"50\"/>" + def), 55, 5));
}

JAGE_TEST(svg_use, symbol_viewbox_and_preserve_aspect_ratio) {
    const std::string sq = "<symbol id=\"s\" viewBox=\"0 0 10 10\"><rect width=\"10\" height=\"10\" fill=\"#f00\"/></symbol>";
    // viewBox 10 x 10 into 50 x 50 at (10, 10): scale 5
    const a::Image img = render(sq + "<use href=\"#s\" x=\"10\" y=\"10\" width=\"50\" height=\"50\"/>");
    JAGE_CHECK(red(img, 10, 10) && red(img, 59, 59) && empty(img, 9, 9) && empty(img, 60, 60));
    // a symbol is never drawn on its own
    JAGE_CHECK(parse(svg_doc(sq)).paths.empty());
    // xMidYMid meet (the default): 100 x 50 viewport, scale min(10, 5) = 5, the 50 x 50 content centred: x 25..75
    const a::Image meet = render(sq + "<use href=\"#s\" width=\"100\" height=\"50\"/>");
    JAGE_CHECK(red(meet, 25, 0) && red(meet, 74, 49) && empty(meet, 24, 10) && empty(meet, 75, 10) && empty(meet, 50, 50));
    // a left red / right blue symbol shows the alignment: xMaxYMid places the content against the right edge (x 50..100)
    const std::string two = "<rect width=\"5\" height=\"10\" fill=\"#f00\"/><rect x=\"5\" width=\"5\" height=\"10\" fill=\"#00f\"/></symbol>";
    const a::Image max = render("<symbol id=\"s\" viewBox=\"0 0 10 10\" preserveAspectRatio=\"xMaxYMid meet\">" + two + "<use href=\"#s\" width=\"100\" height=\"50\"/>");
    JAGE_CHECK(red(max, 50, 25) && red(max, 74, 25) && is(max, 75, 25, 0, 0, 255, 255, 0) && is(max, 99, 25, 0, 0, 255, 255, 0) && empty(max, 49, 25));
    const a::Image min = render("<symbol id=\"s\" viewBox=\"0 0 10 10\" preserveAspectRatio=\"xMinYMin meet\">" + two + "<use href=\"#s\" width=\"100\" height=\"50\"/>");
    JAGE_CHECK(red(min, 0, 25) && is(min, 49, 25, 0, 0, 255, 255, 0) && empty(min, 50, 25));
    // none: scale 10 x 5, red 0..50, blue 50..100, full height 0..50
    const a::Image none = render("<symbol id=\"s\" viewBox=\"0 0 10 10\" preserveAspectRatio=\"none\">" + two + "<use href=\"#s\" width=\"100\" height=\"50\"/>");
    JAGE_CHECK(red(none, 25, 25) && is(none, 75, 25, 0, 0, 255, 255, 0) && red(none, 0, 0) && empty(none, 25, 55));
    // slice: scale max(10, 5) = 10, 100 x 100 content centred vertically (y -25..75), clipped to the 100 x 50 viewport
    const a::Image slice = render("<symbol id=\"s\" viewBox=\"0 0 10 10\" preserveAspectRatio=\"xMidYMid slice\">" + two + "<use href=\"#s\" width=\"100\" height=\"50\"/>");
    JAGE_CHECK(red(slice, 25, 0) && red(slice, 25, 49) && is(slice, 75, 25, 0, 0, 255, 255, 0) && empty(slice, 25, 50) && empty(slice, 75, 60));
    // a symbol's own width and height are the default size (struct 5.4); the use overrides them
    JAGE_CHECK(red(render("<symbol id=\"s\" viewBox=\"0 0 10 10\" width=\"20\" height=\"20\"><rect width=\"10\" height=\"10\" fill=\"#f00\"/></symbol><use href=\"#s\"/>"), 19, 19));
    JAGE_CHECK(empty(render("<symbol id=\"s\" viewBox=\"0 0 10 10\" width=\"20\" height=\"20\"><rect width=\"10\" height=\"10\" fill=\"#f00\"/></symbol><use href=\"#s\"/>"), 21, 21));
    // auto size is 100% of the viewport: viewBox 10 x 10 into 100 x 100
    JAGE_CHECK(red(render(sq + "<use href=\"#s\"/>"), 99, 99));
    // a zero size on the use disables the instance; a negative size is ignored (the symbol's own size applies)
    JAGE_CHECK(parse(svg_doc(sq + "<use href=\"#s\" width=\"0\"/>")).paths.empty() && parse(svg_doc(sq + "<use href=\"#s\" height=\"0\"/>")).paths.empty());
    JAGE_CHECK(red(render(sq + "<use href=\"#s\" width=\"-5\" height=\"-5\"/>"), 99, 99));
    // a viewBox with a zero size disables rendering, a negative one is ignored
    JAGE_CHECK(parse(svg_doc("<symbol id=\"s\" viewBox=\"0 0 0 10\"><rect width=\"1\" height=\"1\"/></symbol><use href=\"#s\"/>")).paths.empty());
    JAGE_CHECK(red(render("<symbol id=\"s\" viewBox=\"0 0 -10 10\"><rect width=\"10\" height=\"10\" fill=\"#f00\"/></symbol><use href=\"#s\"/>"), 5, 5));
    // a viewBox with a non-zero origin: min-x min-y are mapped to the viewport origin
    JAGE_CHECK(red(render("<symbol id=\"s\" viewBox=\"-5 -5 10 10\"><rect x=\"-5\" y=\"-5\" width=\"5\" height=\"5\" fill=\"#f00\"/></symbol><use href=\"#s\" width=\"10\" height=\"10\"/>"), 0, 0));
}

JAGE_TEST(svg_use, cycles_and_runaway_references_terminate) {
    JAGE_CHECK(parse(svg_doc("<g id=\"a\"><rect width=\"1\" height=\"1\"/><use href=\"#a\"/></g>")).paths.size() == 1);  // a reference to an ancestor is in error
    JAGE_CHECK(parse(svg_doc("<use id=\"u\" href=\"#u\"/>")).paths.empty());
    // a -> b -> a: the use that would close the cycle is not rendered
    const a::VectorDocument loop = parse(svg_doc("<defs><g id=\"a\"><rect width=\"1\" height=\"1\"/><use href=\"#b\"/></g><g id=\"b\"><rect width=\"2\" height=\"2\"/><use href=\"#a\"/></g></defs><use href=\"#a\"/>"));
    JAGE_CHECK(!loop.paths.empty() && loop.paths.size() <= 4);
    // 10 uses per level, 8 levels: 10^8 instances without a bound; the reader stops, quickly
    std::string bomb = "<defs><rect id=\"l0\" width=\"1\" height=\"1\"/>";
    for (int level = 1; level <= 8; ++level) {
        bomb += "<g id=\"l" + std::to_string(level) + "\">";
        for (int k = 0; k < 10; ++k) bomb += "<use href=\"#l" + std::to_string(level - 1) + "\"/>";
        bomb += "</g>";
    }
    bomb += "</defs><use href=\"#l8\"/>";
    const a::VectorDocument big = parse(svg_doc(bomb));
    JAGE_CHECK(!big.paths.empty() && big.paths.size() <= 65536);
    // a very deep chain of use elements stops at the depth bound
    std::string chain = "<defs><rect id=\"c0\" width=\"1\" height=\"1\"/>";
    for (int level = 1; level <= 200; ++level) chain += "<use id=\"c" + std::to_string(level) + "\" href=\"#c" + std::to_string(level - 1) + "\"/>";
    chain += "</defs><use href=\"#c200\"/>";
    JAGE_CHECK(parse(svg_doc(chain)).paths.empty());
}

// ---- <pattern>: SVG 2 section 14.3 (tile, units, viewBox, patternTransform, href, overflow hidden), 14.1.1 (templates)

JAGE_TEST(svg_pattern, object_bounding_box_units_and_content_units) {
    // patternUnits objectBoundingBox (default): box (20, 20, 50, 50) gives 10 x 10 tiles holding a 5 x 5 red square
    const std::string body = "<defs><pattern id=\"p\" width=\"0.2\" height=\"0.2\"><rect width=\"5\" height=\"5\" fill=\"#f00\"/></pattern></defs><rect x=\"20\" y=\"20\" width=\"50\" height=\"50\" fill=\"url(#p)\"/>";
    const a::Image img = render(body);
    JAGE_CHECK(red(img, 20, 20) && red(img, 24, 24) && empty(img, 25, 20) && empty(img, 20, 25) && red(img, 30, 30) && red(img, 64, 64) && empty(img, 65, 65) && empty(img, 70, 20) && empty(img, 19, 20));
    // x and y are fractions too, and percentages mean the same: x=10% shifts the tile origin by 5
    const a::Image shifted = render("<defs><pattern id=\"p\" x=\"10%\" y=\"0.1\" width=\"20%\" height=\"0.2\"><rect width=\"5\" height=\"5\" fill=\"#f00\"/></pattern></defs><rect x=\"20\" y=\"20\" width=\"50\" height=\"50\" fill=\"url(#p)\"/>");
    JAGE_CHECK(red(shifted, 25, 25) && red(shifted, 29, 29) && empty(shifted, 30, 25) && empty(shifted, 22, 22) && red(shifted, 35, 35));
    // patternContentUnits objectBoundingBox: the content scales by the box (box 80, tile 0.5 = 40, square 0.25 = 20)
    const a::Image content = render("<defs><pattern id=\"p\" width=\"0.5\" height=\"0.5\" patternContentUnits=\"objectBoundingBox\"><rect width=\"0.25\" height=\"0.25\" fill=\"#f00\"/></pattern></defs><rect x=\"10\" y=\"10\" width=\"80\" height=\"80\" fill=\"url(#p)\"/>");
    JAGE_CHECK(red(content, 10, 10) && red(content, 29, 29) && empty(content, 30, 10) && empty(content, 10, 30) && red(content, 50, 10) && red(content, 69, 69) && empty(content, 70, 70) && empty(content, 9, 9));
    // both in user space units
    const a::Image user = render("<defs><pattern id=\"p\" patternUnits=\"userSpaceOnUse\" patternContentUnits=\"objectBoundingBox\" width=\"40\" height=\"40\"><rect width=\"0.25\" height=\"0.25\" fill=\"#f00\"/></pattern></defs><rect x=\"10\" y=\"10\" width=\"80\" height=\"80\" fill=\"url(#p)\"/>");
    JAGE_CHECK(red(user, 40, 40) && red(user, 59, 59) && empty(user, 60, 60) && empty(user, 50, 70) && red(user, 80, 40) && red(user, 10, 10));
    // an empty bounding box under objectBoundingBox units paints nothing (a horizontal line has no height)
    JAGE_CHECK(parse(svg_doc("<defs><pattern id=\"p\" width=\"0.5\" height=\"0.5\"><rect width=\"5\" height=\"5\"/></pattern></defs><line x1=\"0\" y1=\"50\" x2=\"100\" y2=\"50\" stroke=\"url(#p)\" stroke-width=\"10\"/>")).paths[0].stroke_pattern == -1);
    JAGE_CHECK(empty(render("<defs><pattern id=\"p\" width=\"0.5\" height=\"0.5\"><rect width=\"5\" height=\"5\" fill=\"#f00\"/></pattern></defs><line x1=\"0\" y1=\"50\" x2=\"100\" y2=\"50\" stroke=\"url(#p) #0f0\" stroke-width=\"10\"/>"), 5, 50));
}

// ---- exports written in the layouts of real tools

JAGE_TEST(svg_pattern, pattern_transform) {
    // rotate(90) maps pattern space (u, v) to user space (-v, u): a 10 x 4 bar covers x [16, 20), y [0, 10) per tile
    const std::string rotated = "<defs><pattern id=\"p\" patternUnits=\"userSpaceOnUse\" width=\"20\" height=\"20\" patternTransform=\"rotate(90)\"><rect width=\"10\" height=\"4\" fill=\"#f00\"/></pattern></defs><rect width=\"100\" height=\"100\" fill=\"url(#p)\"/>";
    const a::Image rot = render(rotated);
    JAGE_CHECK(red(rot, 16, 0) && red(rot, 19, 9) && red(rot, 36, 5) && red(rot, 17, 25) && empty(rot, 5, 2) && empty(rot, 15, 5) && empty(rot, 17, 10) && empty(rot, 20, 5));
    // scale(2) doubles the tile and the content: 20 x 20 square on a 40 pitch
    const a::Image scaled = render("<defs><pattern id=\"p\" patternUnits=\"userSpaceOnUse\" width=\"20\" height=\"20\" patternTransform=\"scale(2)\"><rect width=\"10\" height=\"10\" fill=\"#f00\"/></pattern></defs><rect width=\"100\" height=\"100\" fill=\"url(#p)\"/>");
    JAGE_CHECK(red(scaled, 0, 0) && red(scaled, 19, 19) && empty(scaled, 20, 5) && empty(scaled, 5, 20) && red(scaled, 40, 40) && empty(scaled, 60, 60));
    // translate in the pattern transform moves the tile origin like x and y do
    const a::Image moved = render("<defs><pattern id=\"p\" patternUnits=\"userSpaceOnUse\" width=\"20\" height=\"20\" patternTransform=\"translate(5 5)\"><rect width=\"10\" height=\"10\" fill=\"#f00\"/></pattern></defs><rect width=\"100\" height=\"100\" fill=\"url(#p)\"/>");
    JAGE_CHECK(red(moved, 5, 5) && empty(moved, 4, 4) && empty(moved, 15, 15) && red(moved, 14, 14));
    // the transform of the referencing element applies to the pattern: the rect is scaled by 2, so is the 20 pitch (40)
    const a::Image outer = render("<defs><pattern id=\"p\" patternUnits=\"userSpaceOnUse\" width=\"20\" height=\"20\"><rect width=\"10\" height=\"10\" fill=\"#f00\"/></pattern></defs><g transform=\"scale(2)\"><rect width=\"50\" height=\"50\" fill=\"url(#p)\"/></g>");
    JAGE_CHECK(red(outer, 0, 0) && red(outer, 19, 19) && empty(outer, 20, 5) && red(outer, 40, 40) && empty(outer, 60, 60));
    // a singular pattern transform paints nothing
    JAGE_CHECK(empty(render("<defs><pattern id=\"p\" patternUnits=\"userSpaceOnUse\" width=\"20\" height=\"20\" patternTransform=\"scale(0)\"><rect width=\"20\" height=\"20\" fill=\"#f00\"/></pattern></defs><rect width=\"100\" height=\"100\" fill=\"url(#p)\"/>"), 5, 5));
}

JAGE_TEST(svg_pattern, href_templates_nesting_and_invalid_references) {
    const std::string base = "<pattern id=\"base\" patternUnits=\"userSpaceOnUse\" width=\"20\" height=\"20\"><rect width=\"10\" height=\"10\" fill=\"#f00\"/></pattern>";
    const std::string fill = "<rect width=\"100\" height=\"100\" fill=\"url(#p)\"/>";
    // attributes and content come from the template; width and height given here win (tile 40 instead of 20)
    const a::Image attrs = render("<defs>" + base + "<pattern id=\"p\" href=\"#base\" width=\"40\" height=\"40\"/></defs>" + fill);
    JAGE_CHECK(red(attrs, 5, 5) && empty(attrs, 25, 5) && empty(attrs, 25, 25) && red(attrs, 45, 45));
    // own content wins over the template's; the template still gives the units and size
    const a::Image own = render("<defs>" + base + "<pattern id=\"p\" xlink:href=\"#base\"><rect width=\"10\" height=\"10\" fill=\"#00f\"/></pattern></defs>" + fill);
    JAGE_CHECK(is(own, 5, 5, 0, 0, 255, 255, 0) && is(own, 25, 5, 0, 0, 255, 255, 0) && empty(own, 15, 5));
    // descriptive children do not count as content (14.1.1)
    const a::Image desc = render("<defs>" + base + "<pattern id=\"p\" href=\"#base\"><title>t</title><desc>d</desc></pattern></defs>" + fill);
    JAGE_CHECK(red(desc, 5, 5) && red(desc, 25, 25));
    // a chain: p -> mid -> base takes the nearest attribute and the nearest content
    const a::Image chain = render("<defs>" + base + "<pattern id=\"mid\" href=\"#base\" x=\"5\"/><pattern id=\"p\" href=\"#mid\" y=\"5\"/></defs>" + fill);
    JAGE_CHECK(red(chain, 5, 5) && red(chain, 14, 14) && empty(chain, 4, 5) && empty(chain, 5, 4) && empty(chain, 15, 15));
    // a template that is not a pattern is not followed; a cycle ends the chain
    JAGE_CHECK(empty(render("<defs><linearGradient id=\"lg\"/><pattern id=\"p\" patternUnits=\"userSpaceOnUse\" width=\"20\" height=\"20\" href=\"#lg\"/></defs>" + fill), 5, 5));
    JAGE_CHECK(red(render("<defs><pattern id=\"p\" href=\"#q\" patternUnits=\"userSpaceOnUse\" width=\"20\" height=\"20\"><rect width=\"10\" height=\"10\" fill=\"#f00\"/></pattern><pattern id=\"q\" href=\"#p\"/></defs>" + fill), 5, 5));
    // nested patterns: B (4 x 4 tiles, 2 x 2 red) fills a 10 x 10 square inside A's 20 x 20 tile
    const a::Image nest = render("<defs><pattern id=\"b\" patternUnits=\"userSpaceOnUse\" width=\"4\" height=\"4\"><rect width=\"2\" height=\"2\" fill=\"#f00\"/></pattern>"
                                 "<pattern id=\"p\" patternUnits=\"userSpaceOnUse\" width=\"20\" height=\"20\"><rect width=\"10\" height=\"10\" fill=\"url(#b)\"/></pattern></defs>" + fill);
    JAGE_CHECK(red(nest, 0, 0) && red(nest, 1, 1) && empty(nest, 2, 0) && empty(nest, 0, 2) && red(nest, 4, 4) && red(nest, 9, 9) && red(nest, 8, 8) && empty(nest, 6, 6) && empty(nest, 10, 0) && empty(nest, 12, 12) && red(nest, 20, 0) && red(nest, 41, 1));
    // the content of a pattern inherits from the pattern's ancestors, not from the referencing element
    const a::Image inh = render("<g fill=\"#00f\"><defs><pattern id=\"p\" patternUnits=\"userSpaceOnUse\" width=\"20\" height=\"20\"><rect width=\"10\" height=\"10\"/></pattern></defs></g><g fill=\"#f00\"><rect width=\"100\" height=\"100\" fill=\"url(#p)\"/></g>");
    JAGE_CHECK(is(inh, 5, 5, 0, 0, 255, 255, 0));
    // a missing pattern uses the fallback; without one nothing is painted; zero or negative size paints nothing even with a fallback
    JAGE_CHECK(is(render("<rect width=\"100\" height=\"100\" fill=\"url(#nothere) #00ff00\"/>"), 5, 5, 0, 255, 0, 255, 0));
    JAGE_CHECK(empty(render("<rect width=\"100\" height=\"100\" fill=\"url(#nothere)\"/>"), 5, 5));
    for (const char* size : {"width=\"0\" height=\"20\"", "width=\"20\" height=\"0\"", "width=\"-20\" height=\"20\"", "height=\"20\"", ""})
        JAGE_CHECK(empty(render(std::string("<defs><pattern id=\"p\" patternUnits=\"userSpaceOnUse\" ") + size + "><rect width=\"20\" height=\"20\" fill=\"#f00\"/></pattern></defs><rect width=\"100\" height=\"100\" fill=\"url(#p) #0f0\"/>"), 5, 5));
    // a pattern without content paints nothing
    JAGE_CHECK(empty(render("<defs><pattern id=\"p\" patternUnits=\"userSpaceOnUse\" width=\"20\" height=\"20\"/></defs><rect width=\"100\" height=\"100\" fill=\"url(#p) #0f0\"/>"), 5, 5));
    // a pattern whose content refers to itself terminates and paints the rest of its content
    const a::Image self = render("<defs><pattern id=\"p\" patternUnits=\"userSpaceOnUse\" width=\"20\" height=\"20\"><rect width=\"10\" height=\"10\" fill=\"url(#p)\"/><rect x=\"10\" width=\"10\" height=\"10\" fill=\"#f00\"/></pattern></defs>" + fill);
    JAGE_CHECK(empty(self, 5, 5) && red(self, 15, 5));
    // a pattern is not a gradient: the same id used as both kinds of paint stays consistent
    JAGE_CHECK(parse(svg_doc("<defs><pattern id=\"p\" patternUnits=\"userSpaceOnUse\" width=\"20\" height=\"20\"><rect width=\"10\" height=\"10\"/></pattern></defs><rect width=\"9\" height=\"9\" fill=\"url(#p)\" stroke=\"url(#p)\"/>")).patterns.size() == 1);  // built once for both paints
}

JAGE_TEST(svg_pattern, reader_rejects_bad_pattern_and_clip_tables) {
    const a::VectorDocument doc = parse(svg_doc("<defs><pattern id=\"p\" patternUnits=\"userSpaceOnUse\" width=\"20\" height=\"20\"><rect width=\"10\" height=\"10\" fill=\"#f00\"/></pattern></defs><rect width=\"100\" height=\"100\" fill=\"url(#p)\"/>"));
    const std::vector<std::uint8_t> bytes = a::serialize_vector(doc);
    const std::string good(bytes.begin(), bytes.end());
    auto load = [](const std::string& s) { a::VectorDocument d; return a::deserialize_vector(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(s.data()), s.size()), d); };
    JAGE_CHECK(load(good));
    auto replaced = [&](const std::string& from, const std::string& to) { std::string s = good; const std::size_t at = s.find(from); if (at == std::string::npos) return std::string("missing"); s.replace(at, from.size(), to); return s; };
    // an index outside its table
    JAGE_CHECK(!load(replaced("\"fill_pattern\": 0", "\"fill_pattern\": 5")));
    JAGE_CHECK(!load(replaced("\"fill_pattern\": 0", "\"fill_pattern\": -2")));
    JAGE_CHECK(!load(replaced("\"clip\": -1", "\"clip\": 0")));
    // a pattern may only use patterns defined before it: a self reference in its own content is a cycle and is rejected
    const std::string self = replaced("\"fill_pattern\": -1", "\"fill_pattern\": 0");
    JAGE_CHECK(self != "missing" && !load(self));
    // a pattern with a non-positive tile or a missing key
    JAGE_CHECK(!load(replaced("\"width\": 20", "\"width\": 0")));
    for (const char* key : {"\"patterns\"", "\"clips\"", "\"fill_pattern\"", "\"stroke_pattern\"", "\"clip\"", "\"matrix\"", "\"paths\""}) {
        std::string broken = good;
        const std::size_t at = broken.find(key);
        JAGE_CHECK(at != std::string::npos);
        if (at != std::string::npos) broken.replace(at, std::strlen(key), "\"zz\"");
        JAGE_CHECK(!load(broken));
    }
    // a clip polygon with fewer than three points
    a::VectorDocument clipped = parse(svg_doc("<symbol id=\"s\"><rect width=\"5\" height=\"5\"/></symbol><use href=\"#s\" width=\"3\" height=\"3\"/>"));
    JAGE_CHECK(clipped.clips.size() == 1);
    clipped.clips[0].resize(2);
    const std::vector<std::uint8_t> two_points = a::serialize_vector(clipped);
    JAGE_CHECK(!load(std::string(two_points.begin(), two_points.end())));
}

JAGE_TEST(svg_fixture, illustrator_style_block_with_generated_classes) {
    const a::VectorDocument doc = parse(read_fixture("export_illustrator.svg"));
    JAGE_CHECK(doc.width == 100 && doc.height == 100 && doc.paths.size() == 3 && doc.gradients.size() == 1);
    JAGE_CHECK(doc.paths[0].fill_gradient == 0 && doc.paths[0].fill == 0 && doc.paths[1].stroke_width == 4.0f && doc.paths[1].stroke == 0x1D1D1BFFu && (doc.paths[1].fill & 0xFF) == 0 && doc.paths[2].fill == 0xFFFFFFFFu);
    const a::Image img = a::rasterize_vector(doc, 100, 100);
    // the gradient runs x 10..90, FFD400 to E30613: at pixel 50 t = 0.50625, R = 240.8, G = 107.7, B = 9.6
    JAGE_CHECK(is(img, 50, 35, 241, 108, 10, 255, 1));
    JAGE_CHECK(is(img, 14, 35, 253, 200, 1, 255, 1));  // t = 4.5 / 80 = 0.05625: 253.4, 200.4, 1.07
    JAGE_CHECK(is(img, 50, 10, 29, 29, 27, 255, 0) && is(img, 50, 9, 29, 29, 27, 255, 0));  // the stroke covers y 8..12
    JAGE_CHECK(is(img, 50, 80, 255, 255, 255, 255, 0) && empty(img, 50, 95) && empty(img, 5, 5));
}

JAGE_TEST(svg_fixture, figma_icon_with_current_color) {
    const std::string text = read_fixture("export_figma_icon.svg");
    JAGE_CHECK(!text.empty());
    // the embedding page sets the colour: here on the root element
    std::string coloured = text;
    const std::size_t at = coloured.find("<svg ");
    JAGE_CHECK(at != std::string::npos);
    if (at != std::string::npos) coloured.insert(at + 5, "color=\"#0050ff\" ");
    const a::Image img = render_text(coloured, 96, 96);  // 4 pixels per unit
    JAGE_CHECK(is(img, 20, 48, 0, 80, 255, 255, 0) && is(img, 48, 20, 0, 80, 255, 255, 0));  // the horizontal and the vertical stroke
    JAGE_CHECK(is(img, 60, 40, 0, 80, 255, 64, 1));                                           // the circle: fill-opacity 0.25 of 255
    JAGE_CHECK(empty(img, 20, 20) && empty(img, 80, 80));
    // without a colour the icon is black, as an <img> would show it
    const a::Image black = render_text(text, 96, 96);
    JAGE_CHECK(is(black, 20, 48, 0, 0, 0, 255, 0));
}

JAGE_TEST(svg_fixture, inkscape_layer_style_attributes_and_metadata) {
    const a::VectorDocument doc = parse(read_fixture("export_inkscape.svg"));
    JAGE_CHECK(doc.width == 50 && doc.height == 50 && doc.paths.size() == 2);  // the label text and the metadata draw nothing
    const a::Image img = a::rasterize_vector(doc, 50, 50);
    JAGE_CHECK(is(img, 15, 15, 255, 127, 0, 255, 0) && empty(img, 2, 2) && empty(img, 30, 30));  // the rect sits at y 252 - 247 = 5
    JAGE_CHECK(is(img, 31, 6, 0, 0, 255, 128, 0) && empty(img, 37, 12) && is(img, 44, 19, 0, 0, 255, 128, 0));  // even-odd ring at half opacity, hole 33..42
    JAGE_CHECK(doc.paths[0].stroke == 0x000000FFu && doc.paths[0].stroke_width == 0.5f);
}

JAGE_TEST(svg_fixture, icon_sprite_with_symbols_classes_and_inherited_colour) {
    const a::VectorDocument doc = parse(read_fixture("export_sprite.svg"));
    JAGE_CHECK(doc.width == 100 && doc.height == 40 && doc.paths.size() == 3);  // rect, circle, circle
    const a::Image img = a::rasterize_vector(doc, 100, 40);
    // symbol viewBox 24 into 40: scale 5/3; the rect 2..22 covers 3.33..36.67; its colour is the first use's color
    JAGE_CHECK(is(img, 20, 20, 0, 80, 255, 255, 0) && empty(img, 1, 1) && empty(img, 38, 20));
    // the second symbol at x = 50: the circle centre (12, 12) maps to (70, 20) with colour #222 inherited from the root; the accent is red
    JAGE_CHECK(is(img, 70, 20, 34, 34, 34, 255, 0) && is(img, 81, 8, 227, 6, 19, 255, 0) && empty(img, 55, 35));
}

JAGE_TEST(svg_fixture, pattern_icon_with_classes_current_color_and_a_rotated_hatch) {
    const a::VectorDocument doc = parse(read_fixture("export_pattern_icon.svg"));
    JAGE_CHECK(doc.paths.size() == 3 && doc.patterns.size() == 1 && doc.paths[0].fill_pattern == 0 && doc.paths[1].stroke == 0x1B5FD6FFu && doc.paths[2].fill == 0xF4B400FFu);
    JAGE_CHECK(doc.patterns[0].paths.size() == 1 && doc.patterns[0].paths[0].stroke == 0x1B5FD6FFu);  // currentColor inside the tile is the badge colour
    const a::Image img = a::rasterize_vector(doc, 64, 64);
    // hatch at 45 degrees, u = (x + y) / sqrt 2: pixel (17, 17) is on the line, (20, 20) between the lines
    JAGE_CHECK(is(img, 17, 17, 27, 95, 214, 255, 0) && empty(img, 20, 20));
    JAGE_CHECK(is(img, 32, 32, 244, 180, 0, 255, 0));            // the dot covers the hatch
    JAGE_CHECK(is(img, 6, 32, 27, 95, 214, 255, 0) && empty(img, 1, 1));  // the frame: stroke 4 centred on x = 6 covers x 4..8
}

// ---- review round: bounds on hostile documents, locale, CSS-wide keywords, of-type selectors, refX and refY, style media

JAGE_TEST(svg_pattern, deep_pattern_chains_stop_at_the_depth_bound) {
    // 100000 patterns, each filling a rect with the one before it: the depth of the recursion is bounded
    std::string defs = "<defs><pattern id=\"p0\" patternUnits=\"userSpaceOnUse\" width=\"10\" height=\"10\"><rect width=\"5\" height=\"5\" fill=\"#f00\"/></pattern>";
    for (int k = 1; k <= 100000; ++k) {
        const std::string n = std::to_string(k), prev = std::to_string(k - 1);
        defs += "<pattern id=\"p" + n + "\" patternUnits=\"userSpaceOnUse\" width=\"10\" height=\"10\"><rect width=\"5\" height=\"5\" fill=\"url(#p" + prev + ")\"/></pattern>";
    }
    defs += "</defs><rect width=\"100\" height=\"100\" fill=\"url(#p100000)\"/>";
    const a::VectorDocument doc = parse(svg_doc(defs));
    JAGE_CHECK(doc.paths.size() == 1 && doc.patterns.size() >= 1 && doc.patterns.size() <= 33);
    // a chain shorter than the bound still works all the way down: 10 levels end in the red square
    std::string short_chain = "<defs><pattern id=\"p0\" patternUnits=\"userSpaceOnUse\" width=\"10\" height=\"10\"><rect width=\"5\" height=\"5\" fill=\"#f00\"/></pattern>";
    for (int k = 1; k <= 10; ++k) short_chain += "<pattern id=\"p" + std::to_string(k) + "\" patternUnits=\"userSpaceOnUse\" width=\"10\" height=\"10\"><rect width=\"10\" height=\"10\" fill=\"url(#p" + std::to_string(k - 1) + ")\"/></pattern>";
    short_chain += "</defs><rect width=\"100\" height=\"100\" fill=\"url(#p10)\"/>";
    const a::Image img = render_text(svg_doc(short_chain));
    JAGE_CHECK(red(img, 2, 2) && empty(img, 7, 7) && red(img, 12, 2));
}

JAGE_TEST(svg_pattern, pattern_fan_out_is_budgeted_and_repeated_builds_are_shared) {
    // 20 pattern levels, each filling with the level below: 2^20 builds without a budget, the reader stops at 65536
    std::string defs = "<defs><pattern id=\"p0\" width=\"0.5\" height=\"0.5\"><rect width=\"1\" height=\"1\" fill=\"#f00\"/></pattern>";
    for (int k = 1; k <= 20; ++k) {
        const std::string prev = "url(#p" + std::to_string(k - 1) + ")";
        defs += "<pattern id=\"p" + std::to_string(k) + "\" width=\"0.5\" height=\"0.5\"><rect width=\"10\" height=\"10\" fill=\"" + prev + "\"/><rect x=\"20\" width=\"11\" height=\"10\" fill=\"" + prev + "\"/></pattern>";
    }
    defs += "</defs><rect width=\"100\" height=\"100\" fill=\"url(#p20)\"/>";
    const a::VectorDocument bomb = parse(svg_doc(defs));
    JAGE_CHECK(!bomb.patterns.empty() && bomb.patterns.size() <= 65536);
    // many shapes with the same pattern under the same transform share one tile
    std::string many = "<defs><pattern id=\"p\" patternUnits=\"userSpaceOnUse\" width=\"10\" height=\"10\"><rect width=\"5\" height=\"5\" fill=\"#f00\"/></pattern></defs>";
    for (int k = 0; k < 500; ++k) many += "<rect x=\"" + std::to_string(k % 50) + "\" width=\"3\" height=\"3\" fill=\"url(#p)\"/>";
    const a::VectorDocument shared = parse(svg_doc(many));
    JAGE_CHECK(shared.paths.size() == 500 && shared.patterns.size() == 1);
    // under objectBoundingBox units a different box needs a different tile
    JAGE_CHECK(parse(svg_doc("<defs><pattern id=\"p\" width=\"0.5\" height=\"0.5\"><rect width=\"5\" height=\"5\"/></pattern></defs><rect width=\"10\" height=\"10\" fill=\"url(#p)\"/><rect width=\"20\" height=\"10\" fill=\"url(#p)\"/><rect width=\"10\" height=\"10\" fill=\"url(#p)\"/>")).patterns.size() == 2);
}

JAGE_TEST(svg_style, descendant_chains_on_deep_trees_stay_polynomial) {
    namespace x = a::svgx;
    x::XmlNode root;
    root.name = "svg";
    x::XmlNode* cur = &root;
    for (int k = 0; k < 300; ++k) { cur->children.emplace_back(); cur->children.back().name = "g"; cur = &cur->children.back(); }
    cur->children.emplace_back();
    cur->children.back().name = "rect";
    const x::XmlNode* leaf = &cur->children.back();
    x::link_parents(root);
    std::string chain = ".nope";
    for (int k = 0; k < 300; ++k) chain += " g";
    x::Stylesheet failing;
    failing.add(chain + " rect{fill:red}");
    std::vector<x::MatchedDeclaration> out;
    failing.matching(*leaf, nullptr, out);
    JAGE_CHECK(out.empty());
    JAGE_CHECK(failing.compound_match_count() < 400000);  // at most (compounds x elements); unmemoised it is exponential in the depth
    // the same chain without the impossible head matches
    x::Stylesheet passing;
    passing.add("svg" + chain.substr(5) + " rect{fill:red}");
    passing.matching(*leaf, nullptr, out);
    JAGE_CHECK(out.size() == 1 && passing.compound_match_count() < 400000);
    // sibling combinators too: a long failing sibling chain on 300 siblings
    x::XmlNode flat;
    flat.name = "svg";
    for (int k = 0; k < 300; ++k) { flat.children.emplace_back(); flat.children.back().name = "rect"; }
    x::link_parents(flat);
    std::string sib = ".nope";
    for (int k = 0; k < 150; ++k) sib += " ~ rect";
    x::Stylesheet siblings;
    siblings.add(sib + "{fill:red}");
    std::vector<x::MatchedDeclaration> out2;
    siblings.matching(flat.children.back(), nullptr, out2);
    JAGE_CHECK(out2.empty() && siblings.compound_match_count() < 400000);
}

JAGE_TEST(svg_style, nth_child_numbers_that_do_not_fit_never_match) {
    const std::string three = "<g><rect/><rect/><rect/></g>";
    for (const char* sel : {"rect:nth-child(99999999999999999999)", "rect:nth-child(99999999999999999999n)", "rect:nth-child(99999999999999999999n+1)", "rect:nth-child(n+99999999999999999999)", "rect:nth-child(-2147483649)", "rect:nth-last-child(4294967296n)", "rect:nth-child(+)", "rect:nth-child(n+)"})
        JAGE_CHECK(hits(sel, three) == "...");
    JAGE_CHECK(hits("rect:nth-child(2147483647)", three) == "...");
    JAGE_CHECK(hits("rect:nth-child(2147483647n+1)", three) == "G..");
    JAGE_CHECK(hits("rect:nth-child(-2147483647n+3)", three) == "..G");
}

JAGE_TEST(svg_style, unsupported_transform_functions_are_invalid_declarations) {
    const std::string r = "<rect width=\"10\" height=\"10\" fill=\"#f00\" transform=\"translate(50,0)\"";
    // the 3D functions are not supported: the style value is invalid, the attribute applies
    JAGE_CHECK(red(render(r + " style=\"transform:rotate3d(1,0,0,45deg)\"/>"), 55, 5) && empty(render(r + " style=\"transform:rotate3d(1,0,0,45deg)\"/>"), 15, 5));
    JAGE_CHECK(red(render(r + " style=\"transform:perspective(100px)\"/>"), 55, 5));
    JAGE_CHECK(red(render(r + " style=\"transform:translate3d(1px,2px,3px)\"/>"), 55, 5));
    JAGE_CHECK(red(render(r + " style=\"transform:translate(10px) foo(1)\"/>"), 55, 5));
    JAGE_CHECK(red(render(r + " style=\"transform:translate(1,2,3)\"/>"), 55, 5));
    JAGE_CHECK(red(render(r + " style=\"transform:rotate()\"/>"), 55, 5));
    JAGE_CHECK(red(render(r + " style=\"transform:scale(1 2 3)\"/>"), 55, 5));
    JAGE_CHECK(red(render(r + " style=\"transform:matrix(1 0 0 1 0)\"/>"), 55, 5));
    JAGE_CHECK(red(render(r + " style=\"transform:translate(10px\"/>"), 55, 5));
    JAGE_CHECK(red(render(r + " style=\"transform:12\"/>"), 55, 5));
    JAGE_CHECK(red(render(r + " style=\"transform:translateX(10deg)\"/>"), 55, 5));  // an angle is no length
    JAGE_CHECK(red(render(r + " style=\"transform:rotate(10px)\"/>"), 55, 5));       // and a length no angle
    // supported lists apply, and win over the attribute
    JAGE_CHECK(red(render(r + " style=\"transform:translate(20px, 0px) scale(1)\"/>"), 25, 5));
    JAGE_CHECK(red(render(r + " style=\"transform:rotate(0deg 0 0) skewX(0) skewY(0deg) matrix(1,0,0,1,30,0)\"/>"), 35, 5));
    JAGE_CHECK(red(render(r + " style=\"transform:translateX(20px)\"/>"), 25, 5) && red(render(r + " style=\"transform:translateY(20px)\"/>"), 5, 25));
    // an unsupported attribute value is ignored as well
    JAGE_CHECK(red(render("<rect width=\"10\" height=\"10\" fill=\"#f00\" transform=\"rotate3d(1,0,0,45)\"/>"), 5, 5));
}

JAGE_TEST(svg_style, first_last_only_and_nth_of_type) {
    const std::string mixed = "<g><circle r=\"1\"/><rect/><rect/><circle r=\"1\"/><rect/></g>";  // paths in order: circle rect rect circle rect
    JAGE_CHECK(hits("rect:first-of-type", mixed) == ".G...");
    JAGE_CHECK(hits("rect:last-of-type", mixed) == "....G");
    JAGE_CHECK(hits("circle:first-of-type", mixed) == "G....");
    JAGE_CHECK(hits("circle:last-of-type", mixed) == "...G.");
    JAGE_CHECK(hits("rect:nth-of-type(2)", mixed) == "..G..");
    JAGE_CHECK(hits("rect:nth-last-of-type(2)", mixed) == "..G..");
    JAGE_CHECK(hits("rect:nth-of-type(odd)", mixed) == ".G..G" && hits("rect:nth-of-type(2n)", mixed) == "..G..");
    JAGE_CHECK(hits("circle:nth-of-type(n+2)", mixed) == "...G.");
    JAGE_CHECK(hits("circle:only-of-type", mixed) == "....." && hits("rect:only-of-type", "<g><circle r=\"1\"/><rect/></g>") == ".G");
    JAGE_CHECK(hits("g > *:first-of-type", "<g><circle r=\"1\"/><rect/><rect/></g>") == "GG.");  // first of each type
    JAGE_CHECK(hits("rect:nth-of-type(99999999999999999999)", mixed) == ".....");
    // the type-based pseudo-classes count as pseudo-class specificity (0,1,0) + type
    JAGE_CHECK(first_fill("<style>rect:first-of-type{fill:#0f0} .x{fill:#f00}</style><rect class=\"x\" width=\"1\" height=\"1\"/>") == kGreen);
}

JAGE_TEST(svg_color, numbers_are_read_in_the_c_locale) {
    const std::string svg = svg_doc("<path d=\"M0.5 0.5 L10.25,0.5 L10.25,10.75 Z\" fill=\"hsl(120.5 50.5% 25.5%)\" opacity=\"0.5\" stroke=\"rgb(10.5 20.5 30.5 / 0.25)\" stroke-width=\"1.5\" transform=\"translate(1.5,2.5) rotate(0.5)\"/>"
                                    "<rect x=\"1.5\" y=\"2.5\" width=\"20.25\" height=\"10.5\" rx=\"2.5\" style=\"stroke-width:2.5;fill:#abc\"/>"
                                    "<circle cx=\"50.5\" cy=\"50.25\" r=\"10.75\"/><line x1=\".5\" y1=\"1.\" x2=\"2.5e1\" y2=\"3E0\" stroke=\"#000\"/>"
                                    "<defs><linearGradient id=\"g\" x1=\"0.25\" x2=\"0.75\"><stop offset=\"0.5\" stop-color=\"#f00\" stop-opacity=\"0.5\"/></linearGradient></defs><rect width=\"9.5\" height=\"9.5\" fill=\"url(#g)\"/>");
    const std::vector<std::uint8_t> reference = a::serialize_vector(parse(svg));
    JAGE_CHECK(!reference.empty());
    const char* old_cstr = std::setlocale(LC_NUMERIC, nullptr);
    const std::string old = old_cstr != nullptr ? old_cstr : "C";
    bool tried = false;
    for (const char* name : {"de_DE.UTF-8", "de_DE", "German", "fr_FR.UTF-8", "German_Germany.1252"}) {
        if (std::setlocale(LC_NUMERIC, name) == nullptr) continue;
        tried = true;
        JAGE_CHECK(a::serialize_vector(parse(svg)) == reference);  // decimals are read the same under a decimal comma
        float v = 0;
        JAGE_CHECK(a::svgx::parse_number("1.5px", v) == 3 && v == 1.5f);
        break;
    }
    (void)std::setlocale(LC_NUMERIC, old.c_str());
    if (!tried) std::puts("  (no locale with a decimal comma is installed: the locale half of this test was skipped)");
    // the parser itself, in the C locale: forms the SVG grammar allows
    float v = 0;
    JAGE_CHECK(a::svgx::parse_number("-.5e1x", v) == 5 && v == -5.0f);
    JAGE_CHECK(a::svgx::parse_number("1.", v) == 2 && v == 1.0f && a::svgx::parse_number("+2.5e-1", v) == 7 && v == 0.25f);
    JAGE_CHECK(a::svgx::parse_number(".", v) == 0 && a::svgx::parse_number("e5", v) == 0 && a::svgx::parse_number("", v) == 0 && a::svgx::parse_number("-", v) == 0);
    JAGE_CHECK(a::svgx::parse_number("1e", v) == 1 && v == 1.0f && a::svgx::parse_number("1e+", v) == 1);
    JAGE_CHECK(a::svgx::parse_number("1e999", v) == 5 && std::isinf(v) && a::svgx::parse_number("1e-999", v) == 6 && v == 0.0f);
}
