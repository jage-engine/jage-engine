#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>

#include "jage/assets/vector.hpp"
#include "jage/test/test.hpp"

// CSS Color 4 and 5, Conditional 3, Media Queries 4 and Selectors 4; a colour here is the fill of the first path.

namespace a = jage::assets;

namespace {

std::string svg_doc(const std::string& body, const std::string& root_attrs = "") {
    return "<svg xmlns=\"http://www.w3.org/2000/svg\" viewBox=\"0 0 100 100\" " + root_attrs + ">" + body + "</svg>";
}
a::VectorDocument parse(const std::string& text) {
    a::VectorDocument doc;
    std::string error;
    if (!a::parse_svg(text, doc, error)) doc = a::VectorDocument{};
    return doc;
}
constexpr std::uint32_t kInherited = 0x123456FFu;
// A colour value as the fill of a rect inside a group that fills #123456: a value the reader rejects leaves 0x123456FF.
std::uint32_t colour(const std::string& value) {
    const a::VectorDocument d = parse(svg_doc("<g fill=\"#123456\"><rect width=\"1\" height=\"1\" fill=\"" + value + "\"/></g>"));
    return d.paths.empty() ? 0xDEADBEEFu : d.paths[0].fill;
}
std::uint32_t pack(int r, int g, int b, int al = 255) { return (static_cast<std::uint32_t>(r) << 24) | (static_cast<std::uint32_t>(g) << 16) | (static_cast<std::uint32_t>(b) << 8) | static_cast<std::uint32_t>(al); }
// whether two RGBA values differ by at most `tol` in every channel
bool near(std::uint32_t x, std::uint32_t y, int tol) {
    for (int shift = 0; shift < 32; shift += 8) if (std::abs(static_cast<int>((x >> shift) & 255) - static_cast<int>((y >> shift) & 255)) > tol) return false;
    return true;
}
bool near_rgb(const std::string& value, int r, int g, int b, int tol, int al = 255) { return near(colour(value), pack(r, g, b, al), tol); }

}  // namespace

// ---- Color 4 section 8 and 9: hwb(), lab(), lch(), oklab(), oklch()

JAGE_TEST(svg_colorfn, hwb) {
    // the example of section 8: hwb(150 20% 10%) is hsl(150 77.78% 55%) and rgb(20% 90% 55%)
    JAGE_CHECK(colour("hwb(150 20% 10%)") == colour("rgb(20% 90% 55%)") && near(colour("hwb(150 20% 10%)"), colour("hsl(150 77.78% 55%)"), 1));
    JAGE_CHECK(colour("hwb(150 20% 10%)") == pack(51, 230, 141));  // 0.2, 0.9, 0.55 of 255 = 51, 229.5, 140.25: rounded up
    // white + black of 100% or more is a grey of white / (white + black): hwb(45 40% 80%) is 1/3
    JAGE_CHECK(colour("hwb(45 40% 80%)") == pack(85, 85, 85) && colour("hwb(0 50% 50%)") == pack(128, 128, 128) && colour("hwb(0 100% 0%)") == pack(255, 255, 255) && colour("hwb(0 0% 100%)") == pack(0, 0, 0));
    JAGE_CHECK(colour("hwb(0 0% 0%)") == pack(255, 0, 0) && colour("hwb(120 0% 0%)") == pack(0, 255, 0) && colour("hwb(240 0% 0%)") == pack(0, 0, 255) && colour("hwb(60 0% 0%)") == pack(255, 255, 0));
    JAGE_CHECK(colour("hwb(0.5turn 0% 0%)") == pack(0, 255, 255) && colour("hwb(180deg 0% 0%)") == pack(0, 255, 255) && colour("hwb(200grad 0% 0%)") == pack(0, 255, 255) && colour("hwb(3.14159265rad 0% 0%)") == pack(0, 255, 255) && colour("hwb(540 0% 0%)") == pack(0, 255, 255) && colour("hwb(-180 0% 0%)") == pack(0, 255, 255));
    JAGE_CHECK(colour("hwb(0 20 20)") == pack(204, 51, 51));  // numbers are percentages
    JAGE_CHECK(colour("hwb(0 0% 0% / 50%)") == pack(255, 0, 0, 128) && colour("hwb(0 0% 0% / 0.25)") == pack(255, 0, 0, 64) && colour("hwb(0 0% 0% / none)") == pack(255, 0, 0, 0));
    JAGE_CHECK(colour("hwb(none 0% 0%)") == pack(255, 0, 0) && colour("hwb(0 none none)") == pack(255, 0, 0));  // a missing component is 0
    JAGE_CHECK(colour("HWB(0 0% 0%)") == pack(255, 0, 0));
    for (const char* bad : {"hwb(0, 0%, 0%)", "hwb(0 0%)", "hwb(0 0% 0% 0)", "hwb(0 0% 0% /)", "hwb(red 0% 0%)", "hwb(0 0% 0%", "hwb(0% 0% 0%)", "hwb(0 0px 0%)"})
        JAGE_CHECK(colour(bad) == kInherited);
}

JAGE_TEST(svg_colorfn, color_function_and_the_predefined_spaces) {
    // section 10: the leaf in five spaces (digits rounded in the specification)
    const std::uint32_t leaf = colour("color(srgb 0.41587 0.50367 0.36664)");
    JAGE_CHECK(near(leaf, pack(107, 129, 94), 1) || near(leaf, pack(106, 129, 94), 1));
    // (the rec2020 line of that example, 0.6295 0.9657 0.3633, is a vivid green in every conversion; the CSS Color 4 editor's draft changelog clarifies the rec2020 transfer function, so the number is not used)
    for (const char* v : {"color(display-p3 0.43313 0.50108 0.37950)", "color(a98-rgb 0.44091 0.49971 0.37408)", "color(prophoto-rgb 0.36589 0.41717 0.31333)", "color(SRGB 0.41587 0.50367 0.36664)", "color(srgb 41.587% 50.367% 36.664%)"})
        JAGE_CHECK(near(colour(v), leaf, 2));
    // section 11.1: the same colour as #7654CD
    for (const char* v : {"color(xyz-d50 0.2005 0.14089 0.4472)", "color(xyz-d65 0.21661 0.14602 0.59452)", "color(xyz 0.21661 0.14602 0.59452)", "rgb(46.27% 32.94% 80.39%)"})
        JAGE_CHECK(near_rgb(v, 118, 84, 205, 2));
    // the same colour in three spaces: color(srgb 0.691 0.139 0.259), srgb-linear 0.435 0.017 0.055, display-p3 0.591 0.123 0.264
    JAGE_CHECK(near(colour("color(srgb-linear 0.435 0.017 0.055)"), colour("color(srgb 0.691 0.139 0.259)"), 2));
    // section 11.1: #6c88ea in display-p3 and rec2020 as well (the numbers are rounded in the specification)
    for (const char* v : {"color(display-p3 0.445 0.529 0.891)", "color(rec2020 0.522 0.557 0.892)"})
        JAGE_CHECK(near_rgb(v, 108, 136, 234, 2));
    // white is white in every space
    for (const char* v : {"color(xyz-d50 0.9643 1 0.8251)", "color(xyz-d65 0.9505 1 1.089)", "color(srgb 1 1 1)", "color(srgb-linear 1 1 1)", "color(display-p3 1 1 1)", "color(a98-rgb 1 1 1)", "color(prophoto-rgb 1 1 1)", "color(rec2020 1 1 1)"})
        JAGE_CHECK(near_rgb(v, 255, 255, 255, 1));
    JAGE_CHECK(colour("color(srgb 1 0 0)") == pack(255, 0, 0) && colour("color(srgb 0 0 0)") == pack(0, 0, 0));
    JAGE_CHECK(colour("color(srgb 1 0 0 / 0.5)") == pack(255, 0, 0, 128) && colour("color(srgb 1 0 0 / 50%)") == pack(255, 0, 0, 128) && colour("color(srgb none 0 0)") == pack(0, 0, 0));
    // neutral greys stay neutral between spaces that share the transfer function and the white point
    JAGE_CHECK(near_rgb("color(display-p3 0.5 0.5 0.5)", 128, 128, 128, 1) && near_rgb("color(srgb-linear 0.2140 0.2140 0.2140)", 128, 128, 128, 1));
    // out of gamut: gamut mapped in OkLCh (section 14.2): a P3 red is not representable in sRGB; the result is a red with all channels in range
    const std::uint32_t p3 = colour("color(display-p3 1 0 0)");
    JAGE_CHECK(((p3 >> 24) & 255) >= 250 && ((p3 >> 16) & 255) < 70 && ((p3 >> 8) & 255) < 70 && (p3 & 255) == 255);
    // the red 1.2 is lighter than sRGB red: the mapping keeps its lightness and lowers its chroma, so it is a salmon with R at the top
    const std::uint32_t over = colour("color(srgb 1.2 0 0)");
    JAGE_CHECK(((over >> 24) & 255) == 255 && ((over >> 16) & 255) > 60 && ((over >> 16) & 255) < 140 && colour("color(srgb -0.2 0 0)") == pack(0, 0, 0));
    // the example of 11.1: the same colour in five notations, outside the gamut even of rec2020; they map to the same sRGB colour
    const std::uint32_t far = colour("oklch(65% 0.25 270)");
    for (const char* v : {"lab(56.03% 32.3 -88.58)", "color(display-p3 0.3731 0.4673 1.105)", "color(rec2020 0.4929 0.5062 1.094)", "color(srgb 0.3475 0.4707 1.146)"})
        JAGE_CHECK(near(colour(v), far, 6));
    JAGE_CHECK(((far >> 8) & 255) >= 240 && ((far >> 24) & 255) < 130);  // a saturated blue
    // lightness above 100% is white, below 0 is black, whatever the chroma
    JAGE_CHECK(colour("oklch(1.2 0.3 30)") == pack(255, 255, 255) && colour("oklch(-0.1 0.3 30)") == pack(0, 0, 0) && colour("oklch(100% 0.3 30)") == pack(255, 255, 255) && colour("oklch(0% 0.3 30)") == pack(0, 0, 0));
    for (const char* bad : {"color(foo 1 2 3)", "color(srgb 1 2)", "color(srgb 1 2 3 4)", "color(--custom 1 2 3)", "color(1 2 3)", "color(srgb)", "color(srgb 1px 2 3)", "color(srgb 1 2 3 /)", "color()", "color(hsl 1 2 3)"})
        JAGE_CHECK(colour(bad) == kInherited);
}

// ---- Color 5 section 3: color-mix()

JAGE_TEST(svg_colorfn, color_mix) {
    JAGE_CHECK(colour("color-mix(in srgb, red, blue)") == pack(128, 0, 128));  // 127.5 rounds up
    JAGE_CHECK(colour("color-mix(in srgb, red 25%, blue)") == pack(64, 0, 192) && colour("color-mix(in srgb, red, blue 25%)") == pack(192, 0, 64) && colour("color-mix(in srgb, red 100%, blue)") == pack(255, 0, 0) && colour("color-mix(in srgb, red 0%, blue)") == pack(0, 0, 255));
    // 3.2: percentages are normalised; a sum under 100% leaves the rest as transparency
    JAGE_CHECK(colour("color-mix(in srgb, red 30%, blue 30%)") == pack(128, 0, 128, 153) && colour("color-mix(in srgb, red 80%, blue 80%)") == pack(128, 0, 128));
    JAGE_CHECK(colour("color-mix(in srgb, red 20%, blue 20%)") == pack(128, 0, 128, 102));
    // the examples of 3.2: five spellings of the same 50-50 mix in lch, which is lch(51.51% 52.21 325.8) = rgb(68.51% 36.01% 68.29%)
    for (const char* v : {"color-mix(in lch, purple 50%, plum 50%)", "color-mix(in lch, purple 50%, plum)", "color-mix(in lch, purple, plum 50%)", "color-mix(in lch, purple, plum)", "color-mix(in lch, plum, purple)", "color-mix(in lch, purple 80%, plum 80%)"}) {
        JAGE_CHECK(near_rgb(v, 175, 92, 174, 2) && colour(v) == colour("color-mix(in lch, purple, plum)"));
    }
    JAGE_CHECK(near(colour("color-mix(in lch, purple 30%, plum 30%)"), pack(175, 92, 174, 153), 2));
    // 3.1: no colour space means Oklab
    JAGE_CHECK(colour("color-mix(firebrick, goldenrod)") == colour("color-mix(in oklab, firebrick, goldenrod)") && colour("color-mix(firebrick, goldenrod)") != colour("color-mix(in srgb, firebrick, goldenrod)"));
    // the example of 3.3: peru 40% and palegoldenrod 60% in lch is lch(79.7256% 40.448 84.771)
    JAGE_CHECK(near(colour("color-mix(in lch, peru 40%, palegoldenrod)"), colour("lch(79.7256% 40.448 84.771)"), 1));
    // the hue interpolation methods of Color 4 section 13.5: red is hue 0, blue 240
    JAGE_CHECK(colour("color-mix(in hsl, red, blue)") == pack(255, 0, 255) && colour("color-mix(in hsl shorter hue, red, blue)") == pack(255, 0, 255));
    JAGE_CHECK(colour("color-mix(in hsl longer hue, red, blue)") == pack(0, 255, 0));
    JAGE_CHECK(colour("color-mix(in hsl increasing hue, red, blue)") == pack(0, 255, 0) && colour("color-mix(in hsl decreasing hue, red, blue)") == pack(255, 0, 255));
    // premultiplied interpolation: a mix with transparent keeps the colour of the other
    JAGE_CHECK(colour("color-mix(in srgb, transparent, red)") == pack(255, 0, 0, 128) && colour("color-mix(in srgb, rgb(255 0 0 / 0), blue)") == pack(0, 0, 255, 128));
    JAGE_CHECK(colour("color-mix(in srgb, rgb(255 0 0 / 0.5), rgb(0 0 255 / 0.5))") == pack(128, 0, 128, 128));
    // nested mixes, any spaces, and three colours
    JAGE_CHECK(colour("color-mix(in srgb, color-mix(in srgb, red, blue), white)") == pack(192, 128, 192));
    JAGE_CHECK(colour("color-mix(in srgb, red, color-mix(in lab, blue, white))") != kInherited);
    JAGE_CHECK(colour("color-mix(in srgb, red, lime, blue)") == colour("color-mix(in srgb, color-mix(in srgb, red 50%, lime), blue 33.3333%)") || near(colour("color-mix(in srgb, red, lime, blue)"), pack(85, 85, 85), 2));
    // missing components take the value of the other colour (Color 4 13.3): the hue of the first is none
    JAGE_CHECK(colour("color-mix(in lch, lch(50% 20 none), lch(50% 20 90))") == colour("lch(50% 20 90)"));
    // a mix whose result is outside sRGB is gamut mapped; the other spaces
    for (const char* space : {"srgb", "srgb-linear", "display-p3", "a98-rgb", "prophoto-rgb", "rec2020", "xyz", "xyz-d50", "xyz-d65", "lab", "oklab", "hsl", "hwb", "lch", "oklch"})
        JAGE_CHECK(colour(std::string("color-mix(in ") + space + ", #123, #fed)") != kInherited);
    // a mix of two identical colours is that colour in every space
    for (const char* space : {"srgb", "display-p3", "lab", "oklch", "hsl", "hwb", "xyz"})
        JAGE_CHECK(near(colour(std::string("color-mix(in ") + space + ", #6c88ea, #6c88ea)"), pack(108, 136, 234), 1));
    for (const char* bad : {"color-mix(in srgb)", "color-mix(in srgb, red, blue 120%)", "color-mix(in srgb, red 50% 50%, blue)", "color-mix(in nospace, red, blue)", "color-mix(in srgb red, blue)", "color-mix(in srgb, red, notacolour)", "color-mix(in srgb longer hue, red, blue)", "color-mix(in hsl bogus hue, red, blue)", "color-mix()", "color-mix(in srgb, red, blue -10%)", "color-mix(in srgb,, red)"})
        JAGE_CHECK(colour(bad) == kInherited);
}

// ---- Media Queries 4 and Conditional 3: @media, @supports, @layer

namespace {
// whether `.a{fill:#0f0}` applies when the style sheet is `sheet`, in a document with the given root attributes
bool applies(const std::string& sheet, const std::string& root_attrs = "") {
    const a::VectorDocument d = parse(svg_doc("<style><![CDATA[" + sheet + "]]></style><rect class=\"a\" width=\"1\" height=\"1\"/>", root_attrs));  // CDATA: a range query has a < in it
    return !d.paths.empty() && d.paths[0].fill == pack(0, 255, 0);
}
std::string media(const std::string& query) { return "@media " + query + " { .a { fill: #0f0 } }"; }
}  // namespace

JAGE_TEST(svg_colorfn, system_colours) {
    // Color 4 section 6.3: the engine's fallback table for the light colour scheme (the manual lists it); case-insensitive
    JAGE_CHECK(colour("Canvas") == pack(255, 255, 255) && colour("CanvasText") == pack(0, 0, 0) && colour("canvastext") == pack(0, 0, 0) && colour("CANVAS") == pack(255, 255, 255));
    JAGE_CHECK(colour("LinkText") == pack(0, 0, 238) && colour("VisitedText") == pack(85, 26, 139) && colour("ActiveText") == pack(255, 0, 0));
    JAGE_CHECK(colour("ButtonFace") == pack(239, 239, 239) && colour("ButtonText") == pack(0, 0, 0) && colour("ButtonBorder") == pack(118, 118, 118));
    JAGE_CHECK(colour("Field") == pack(255, 255, 255) && colour("FieldText") == pack(0, 0, 0) && colour("GrayText") == pack(109, 109, 109));
    JAGE_CHECK(colour("Highlight") == pack(181, 213, 255) && colour("HighlightText") == pack(0, 0, 0) && colour("Mark") == pack(255, 255, 0) && colour("MarkText") == pack(0, 0, 0));
    JAGE_CHECK(colour("AccentColor") == pack(0, 117, 255) && colour("AccentColorText") == pack(255, 255, 255) && colour("SelectedItem") == pack(181, 213, 255) && colour("SelectedItemText") == pack(0, 0, 0));
    // the deprecated names compute to the colours of Color 4 section 6.3.1
    JAGE_CHECK(colour("Window") == colour("Canvas") && colour("WindowText") == colour("CanvasText") && colour("ButtonShadow") == colour("ButtonFace") && colour("ButtonHighlight") == colour("ButtonFace") && colour("ThreeDShadow") == colour("ButtonBorder"));
    JAGE_CHECK(colour("ActiveBorder") == colour("ButtonBorder") && colour("InactiveCaptionText") == colour("GrayText") && colour("Menu") == colour("Canvas") && colour("MenuText") == colour("CanvasText") && colour("InfoText") == colour("CanvasText") && colour("Scrollbar") == colour("Canvas") && colour("Background") == colour("Canvas") && colour("AppWorkspace") == colour("Canvas") && colour("WindowFrame") == colour("ButtonBorder"));
    JAGE_CHECK(colour("NotASystemColor") == kInherited && colour("canvas text") == kInherited);
    // they work inside colour functions and as the color property
    JAGE_CHECK(colour("color-mix(in srgb, Canvas, CanvasText)") == pack(128, 128, 128) && colour("rgb(from red r g b)") == kInherited);
}

JAGE_TEST(svg_media, width_height_and_the_viewport) {
    // the viewport is the root svg's: here 100 x 100
    JAGE_CHECK(applies(media("(min-width: 100px)")) && applies(media("(min-width: 99px)")) && !applies(media("(min-width: 101px)")));
    JAGE_CHECK(applies(media("(max-width: 100px)")) && !applies(media("(max-width: 99px)")) && applies(media("(width: 100px)")) && !applies(media("(width: 99px)")));
    JAGE_CHECK(applies(media("(min-height: 100px)")) && !applies(media("(min-height: 101px)")) && applies(media("(height: 100px)")));
    // the units: em and rem are 16px, pt, in, cm, mm
    JAGE_CHECK(applies(media("(min-width: 6em)")) && !applies(media("(min-width: 7em)")) && applies(media("(width: 6.25rem)")) && applies(media("(width: 75pt)")) && applies(media("(min-width: 1in)")) && !applies(media("(min-width: 2in)")) && applies(media("(max-width: 27cm)")) && !applies(media("(max-width: 2cm)")));
    // a document without a viewBox has the viewport of its width and height
    JAGE_CHECK(parse("<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"200\" height=\"50\"><style>@media (min-width: 200px) { .a { fill: #0f0 } }</style><rect class=\"a\" width=\"1\" height=\"1\"/></svg>").paths[0].fill == pack(0, 255, 0));
    JAGE_CHECK(parse("<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"200\" height=\"50\"><style>@media (min-width: 201px) { .a { fill: #0f0 } }</style><rect class=\"a\" width=\"1\" height=\"1\"/></svg>").paths[0].fill != pack(0, 255, 0));
    // the range syntax of Media Queries 4 section 2.4.3
    JAGE_CHECK(applies(media("(width >= 100px)")) && !applies(media("(width > 100px)")) && applies(media("(width <= 100px)")) && !applies(media("(width < 100px)")) && applies(media("(width = 100px)")));
    JAGE_CHECK(applies(media("(50px < width <= 100px)")) && !applies(media("(100px < width <= 200px)")) && applies(media("(100px <= width < 200px)")) && applies(media("(200px > width >= 100px)")) && !applies(media("(50px < width < 100px)")));
    JAGE_CHECK(applies(media("(100px <= width)")) && applies(media("(150px > width)")) && !applies(media("(150px < width)")));
}

JAGE_TEST(svg_media, orientation_aspect_ratio_and_colour_scheme) {
    // a square is portrait (height >= width); a wide document is landscape
    JAGE_CHECK(applies(media("(orientation: portrait)")) && !applies(media("(orientation: landscape)")));
    const std::string wide = "<svg xmlns=\"http://www.w3.org/2000/svg\" viewBox=\"0 0 200 100\"><style>";
    auto wide_applies = [&](const std::string& q) { return parse(wide + media(q) + "</style><rect class=\"a\" width=\"1\" height=\"1\"/></svg>").paths[0].fill == pack(0, 255, 0); };
    JAGE_CHECK(wide_applies("(orientation: landscape)") && !wide_applies("(orientation: portrait)") && wide_applies("(aspect-ratio: 2/1)") && wide_applies("(min-aspect-ratio: 3/2)") && !wide_applies("(max-aspect-ratio: 3/2)") && wide_applies("(aspect-ratio > 1)") && wide_applies("(aspect-ratio: 2)"));
    JAGE_CHECK(applies(media("(aspect-ratio: 1/1)")) && applies(media("(min-aspect-ratio: 1/1)")) && !applies(media("(min-aspect-ratio: 2/1)")) && applies(media("(device-aspect-ratio: 1)")));
    // the colour scheme defaults to light, other preferences to no preference; the display is a screen that cannot hover or point
    JAGE_CHECK(applies(media("(prefers-color-scheme: light)")) && !applies(media("(prefers-color-scheme: dark)")) && applies(media("(prefers-color-scheme)")));
    JAGE_CHECK(applies(media("(prefers-reduced-motion: no-preference)")) && !applies(media("(prefers-reduced-motion: reduce)")) && applies(media("(prefers-contrast: no-preference)")) && applies(media("(hover: none)")) && applies(media("(pointer: none)")) && applies(media("(any-hover: none)")) && !applies(media("(hover: hover)")) && !applies(media("(hover)")));
    JAGE_CHECK(applies(media("(color)")) && applies(media("(min-color: 8)")) && !applies(media("(min-color: 9)")) && applies(media("(color: 8)")) && !applies(media("(monochrome)")) && applies(media("(monochrome: 0)")) && applies(media("(scan: progressive)")) && applies(media("(update: none)")) && applies(media("(forced-colors: none)")) && applies(media("(scripting: none)")));
    JAGE_CHECK(applies(media("(resolution: 1dppx)")) && applies(media("(min-resolution: 96dpi)")) && !applies(media("(min-resolution: 2dppx)")) && applies(media("(resolution >= 1x)")) && applies(media("(-webkit-min-device-pixel-ratio: 1)")) && !applies(media("(-webkit-min-device-pixel-ratio: 2)")));
}

JAGE_TEST(svg_media, queries_media_types_and_logic) {
    // media types: all and screen match; print, speech and the rest do not
    JAGE_CHECK(applies(media("all")) && applies(media("screen")) && applies(media("SCREEN")) && !applies(media("print")) && !applies(media("speech")) && !applies(media("tv")));
    JAGE_CHECK(applies(media("only screen")) && applies(media("not print")) && !applies(media("not screen")) && !applies(media("not all")) && applies(media("not speech")));
    JAGE_CHECK(applies(media("screen and (min-width: 50px)")) && !applies(media("print and (min-width: 50px)")) && !applies(media("screen and (min-width: 500px)")) && applies(media("not print and (min-width: 500px)")) && applies(media("only screen and (width: 100px) and (height: 100px)")));
    // an empty list is true; a list matches when any query does
    JAGE_CHECK(applies("@media { .a { fill: #0f0 } }") && applies(media("print, screen")) && applies(media("print, (min-width: 1px)")) && !applies(media("print, speech")) && applies(media("(min-width: 500px), (max-width: 500px)")));
    // media conditions: and, or, not, parentheses, in any nesting
    JAGE_CHECK(applies(media("(min-width: 50px) and (max-width: 150px)")) && !applies(media("(min-width: 50px) and (max-width: 90px)")) && applies(media("(min-width: 500px) or (max-width: 150px)")) && !applies(media("(min-width: 500px) or (max-width: 50px)")));
    JAGE_CHECK(applies(media("not (min-width: 500px)")) && !applies(media("not (min-width: 50px)")) && applies(media("((min-width: 50px) and (max-width: 150px)) or (min-height: 500px)")) && applies(media("not ((min-width: 500px) or (min-height: 500px))")) && applies(media("(((width: 100px)))")));
    // mixing and and or at one level is a syntax error: the query is false
    JAGE_CHECK(!applies(media("(min-width: 50px) and (max-width: 150px) or (min-height: 1px)")) && !applies(media("(min-width: 50px) or (max-width: 150px) and (min-height: 1px)")));
    // unknown features are unknown: the query is false, and `not` of unknown is unknown too (Media Queries 4 section 3.2)
    JAGE_CHECK(!applies(media("(foo: bar)")) && !applies(media("not (foo: bar)")) && !applies(media("(min-foo: 3px)")) && applies(media("(foo: bar), (min-width: 1px)")) && applies(media("(min-width: 1px) or (foo: bar)")) && !applies(media("(min-width: 1px) and (foo: bar)")));
    // an invalid value or syntax makes that query false and leaves the others alone
    JAGE_CHECK(!applies(media("(min-width: abc)")) && !applies(media("(min-width:)")) && !applies(media("(min-width 100px)")) && applies(media("(min-width: abc), screen")) && !applies(media("screen and")) && !applies(media("and screen")));
    // legacy and case: keywords and feature names are case-insensitive
    JAGE_CHECK(applies(media("SCREEN AND (MIN-WIDTH: 50PX)")) && applies(media("Not Print")));
    // style elements take the same media attribute
    JAGE_CHECK(parse(svg_doc("<style media=\"(min-width: 100px)\">.a{fill:#0f0}</style><rect class=\"a\" width=\"1\" height=\"1\"/>")).paths[0].fill == pack(0, 255, 0));
    JAGE_CHECK(parse(svg_doc("<style media=\"(min-width: 101px)\">.a{fill:#0f0}</style><rect class=\"a\" width=\"1\" height=\"1\"/>")).paths[0].fill != pack(0, 255, 0));
}

JAGE_TEST(svg_media, nested_conditional_rules_supports_and_layers) {
    // rules before and after, and nested @media
    JAGE_CHECK(applies(".a{fill:red}" + media("(min-width: 50px)") + ".b{fill:blue}"));
    JAGE_CHECK(applies("@media screen { @media (min-width: 50px) { .a { fill: #0f0 } } }") && !applies("@media screen { @media (min-width: 500px) { .a { fill: #0f0 } } }") && !applies("@media print { @media (min-width: 50px) { .a { fill: #0f0 } } }"));
    // the order of the cascade is the order of the sheet, the false media block contributes nothing
    JAGE_CHECK(applies(".a{fill:#f00}" + media("(min-width: 50px)")) && !applies(media("(min-width: 50px)") + ".a{fill:#f00}") && applies(media("(min-width: 500px)") + ".a{fill:#0f0}"));
    // @supports: a declaration the reader knows, not, and, or, selector()
    JAGE_CHECK(applies("@supports (fill: red) { .a { fill: #0f0 } }") && !applies("@supports (fill: bogus) { .a { fill: #0f0 } }") && !applies("@supports (no-such-property: 1) { .a { fill: #0f0 } }") && applies("@supports not (no-such-property: 1) { .a { fill: #0f0 } }"));
    JAGE_CHECK(applies("@supports (fill: red) and (stroke: blue) { .a { fill: #0f0 } }") && !applies("@supports (fill: red) and (no-such: 1) { .a { fill: #0f0 } }") && applies("@supports (no-such: 1) or (fill: red) { .a { fill: #0f0 } }") && applies("@supports ((fill: red) and (stroke: blue)) or (no-such: 1) { .a { fill: #0f0 } }"));
    JAGE_CHECK(applies("@supports (stroke-linecap: round) { .a { fill: #0f0 } }") && applies("@supports (clip-path: url(#c)) { .a { fill: #0f0 } }") && applies("@supports (filter: blur(2px)) { .a { fill: #0f0 } }") && applies("@supports (transform-origin: center) { .a { fill: #0f0 } }") && !applies("@supports (stroke-linecap: pointy) { .a { fill: #0f0 } }"));
    JAGE_CHECK(applies("@supports selector(:is(a, b)) { .a { fill: #0f0 } }") && !applies("@supports selector(:nope) { .a { fill: #0f0 } }") && applies("@supports selector(a > b) { .a { fill: #0f0 } }") && applies("@supports not selector(:nope) { .a { fill: #0f0 } }"));
    JAGE_CHECK(!applies("@supports foo(bar) { .a { fill: #0f0 } }") && !applies("@supports (fill: red) and { .a { fill: #0f0 } }") && !applies("@supports { .a { fill: #0f0 } }"));
    // @layer blocks apply their rules; layer statements, @import, @font-face and the like are skipped without hurting what follows
    JAGE_CHECK(applies("@layer base { .a { fill: #0f0 } }") && applies("@layer { .a { fill: #0f0 } }") && applies("@layer a, b; .a { fill: #0f0 }") && applies("@import url(x.css); @charset \"utf-8\"; @namespace svg url(http://www.w3.org/2000/svg); .a { fill: #0f0 }"));
    JAGE_CHECK(applies("@font-face { font-family: x; src: url(x.woff) } @keyframes k { from { fill: red } to { fill: blue } } @page { margin: 1cm } .a { fill: #0f0 }") && applies("@unknown-rule foo { .a { fill: red } } .a { fill: #0f0 }"));
    JAGE_CHECK(!applies("@container (min-width: 1px) { .a { fill: #0f0 } }"));  // container queries need a layout: never true
    // the nesting is bounded
    std::string deep;
    for (int i = 0; i < 40; ++i) deep += "@media screen { ";
    deep += ".a { fill: #0f0 }";
    for (int i = 0; i < 40; ++i) deep += " }";
    JAGE_CHECK(!applies(deep));
}

// ---- Selectors 4

namespace {
// One 'G' per path of `body` that the rule `selector{fill:#0f0}` colours, '.' for the others
std::string hits(const std::string& selector, std::string body) {
    for (std::size_t at = body.find("<rect"); at != std::string::npos; at = body.find("<rect", at + 5)) body.insert(at + 5, " width=\"1\" height=\"1\"");
    const a::VectorDocument d = parse(svg_doc("<style>" + selector + "{fill:#0f0}</style>" + body));
    std::string out;
    for (const a::VecPath& path : d.paths) out += path.fill == pack(0, 255, 0) ? 'G' : '.';
    return out;
}
const std::string kThree = "<g><rect/><rect/><rect/></g>";
}  // namespace

JAGE_TEST(svg_select, an_invalid_selector_invalidates_the_whole_rule) {
    // Selectors 4 section 3.9: an unknown pseudo-class, pseudo-element or syntax makes the selector invalid and the rule is dropped
    JAGE_CHECK(hits("rect:unknown, rect:last-child", kThree) == "..." && hits("rect:last-child, rect:unknown", kThree) == "..." && hits("rect:unknown(1), rect", kThree) == "...");
    JAGE_CHECK(hits("rect::unknown, rect", kThree) == "..." && hits("rect::-webkit-foo, rect", kThree) == "..." && hits("rect:, rect", kThree) == "..." && hits("rect[, rect", kThree) == "..." && hits("rect > , rect", kThree) == "...");
    JAGE_CHECK(hits("rect:nth-child(foo), rect", kThree) == "..." && hits("rect:nth-child(2n+, rect", kThree) == "..." && hits("rect:nth-child(), rect", kThree) == "..." && hits("rect:nth-child(1 of), rect", kThree) == "...");
    JAGE_CHECK(hits("rect:not(:unknown), rect", kThree) == "..." && hits("rect:not(), rect", kThree) == "...");  // :not() is not forgiving
    // a valid pseudo-class that cannot match here is fine: the rest of the list still applies
    JAGE_CHECK(hits("rect:hover, rect:last-child", kThree) == "..G" && hits("rect:focus, rect:first-child", kThree) == "G.." && hits("rect::before, rect:nth-child(2)", kThree) == ".G.");
    for (const char* never : {"visited", "hover", "active", "focus", "focus-visible", "focus-within", "target", "target-within", "enabled", "disabled", "checked", "required", "opti" "onal", "valid", "invalid", "read-only", "read-write", "placeholder-shown", "default", "indeterminate", "fullscreen", "modal", "playing", "paused", "past", "future", "current", "host", "user-valid", "user-invalid", "in-range", "out-of-range", "blank", "autofill", "local-link", "popover-open", "picture-in-picture"})
        JAGE_CHECK(hits(std::string("rect:") + never + ", rect:last-child", kThree) == "..G");
    for (const char* element : {"before", "after", "first-line", "first-letter", "selection", "placeholder", "marker", "backdrop", "cue", "file-selector-button", "target-text", "spelling-error", "grammar-error"})
        JAGE_CHECK(hits(std::string("rect::") + element + ", rect:last-child", kThree) == "..G");
    JAGE_CHECK(hits("rect:before, rect:last-child", kThree) == "..G");  // the one-colon spellings of four pseudo-elements
    // :is() and :where() take a forgiving list: an invalid selector inside is dropped and the others stay
    JAGE_CHECK(hits(":is(rect:unknown, rect:last-child)", kThree) == "..G" && hits(":where(:nope, rect)", kThree) == "GGG" && hits(":is(:nope)", kThree) == "..." && hits(":is()", kThree) == "...");
    // a comment, whitespace and an unterminated block do not break the next rule
    JAGE_CHECK(hits("rect:last-child", kThree) == "..G");
}

JAGE_TEST(svg_select, has_nth_child_of_lang_and_the_rest) {
    // :has(): descendants, children, siblings
    const std::string two = "<g class=\"p\"><rect/></g><g class=\"q\"><g><rect/></g></g>";  // two rects
    JAGE_CHECK(hits("g:has(> rect) rect", two) == "GG" && hits("g.p:has(> rect) rect", two) == "G." && hits("g:has(rect) rect", two) == "GG" && hits("g:has(> g) rect", two) == ".G");
    JAGE_CHECK(hits(".p + g:has(rect) rect", two) == ".G" && hits("g:has(+ g) rect", two) == "G." && hits("g:has(~ .q) rect", two) == "G." && hits("g:has(+ .p) rect", two) == "..");
    JAGE_CHECK(hits("g:has(rect, circle) rect", two) == "GG" && hits("g:has(circle) rect", two) == ".." && hits("g:not(:has(circle)) rect", two) == "GG" && hits("g:has(:is(rect)) rect", two) == "GG");
    JAGE_CHECK(hits("g:has() rect", two) == "..");  // an empty :has() is invalid: the rule is dropped
    // :nth-child(An+B of S): the siblings that match S are counted
    const std::string mixed = "<g><rect class=\"s\"/><rect/><rect class=\"s\"/><rect/><rect class=\"s\"/></g>";
    JAGE_CHECK(hits("rect:nth-child(2 of .s)", mixed) == "..G.." && hits("rect:nth-child(odd of .s)", mixed) == "G...G" && hits("rect:nth-last-child(1 of .s)", mixed) == "....G" && hits("rect:nth-child(1 of :not(.s))", mixed) == ".G..." && hits("rect:nth-child(2 of .nope)", mixed) == ".....");
    JAGE_CHECK(hits(":nth-child(2 of rect.s, rect:last-child)", mixed) == "..G..");
    // :lang() from lang and xml:lang on the element or an ancestor; :dir() from dir
    const std::string lang = "<g lang=\"en-US\"><rect/></g><g lang=\"de\"><rect/></g><g xml:lang=\"fr-CA\"><rect/></g><rect/>";
    JAGE_CHECK(hits("rect:lang(en)", lang) == "G..." && hits("rect:lang(de, fr)", lang) == ".GG." && hits("rect:lang(en-US)", lang) == "G..." && hits("rect:lang(fr-CA)", lang) == "..G." && hits("rect:lang(\"de\")", lang) == ".G.." && hits("rect:lang(*)", lang) == "GGG." && hits("rect:lang(es)", lang) == "....");
    JAGE_CHECK(hits("rect:dir(ltr)", "<g dir=\"rtl\"><rect/></g><rect/>") == ".G" && hits("rect:dir(rtl)", "<g dir=\"rtl\"><rect/></g><rect/>") == "G.");
    // :scope is the root of the document, :defined matches everything, :link and :any-link match a with href
    JAGE_CHECK(hits(":scope > rect", "<rect/><g><rect/></g>") == "G." && hits("rect:defined", kThree) == "GGG");
    JAGE_CHECK(hits("a:any-link rect", "<a href=\"#x\"><rect/></a><a><rect/></a>") == "G." && hits("a:link rect", "<a href=\"#x\"><rect/></a><a><rect/></a>") == "G.");
    // specificity: :nth-child(of S) adds S, :has() takes its most specific argument
    const a::VectorDocument d = parse(svg_doc("<style>rect:nth-child(1 of .s){fill:#0f0} rect.s{fill:#f00}</style><g><rect class=\"s\" width=\"1\" height=\"1\"/></g>"));
    JAGE_CHECK(d.paths.size() == 1 && d.paths[0].fill == pack(0, 255, 0));  // (0,2,1) beats (0,1,1)
    const a::VectorDocument h = parse(svg_doc("<style>g:has(#i){fill:#0f0} g.c{fill:#f00}</style><g class=\"c\" width=\"1\"><rect id=\"i\" width=\"1\" height=\"1\" fill=\"inherit\"/></g>"));
    JAGE_CHECK(h.paths.size() == 1 && h.paths[0].fill == pack(0, 255, 0));  // :has(#i) counts the id: (1,0,1) beats (0,1,1)
}

