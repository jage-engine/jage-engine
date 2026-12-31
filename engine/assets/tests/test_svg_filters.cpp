#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "jage/assets/image.hpp"
#include "jage/assets/vector.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "../src/vector/svg_internal.hpp"
#include "jage/test/test.hpp"

// Filter Effects 1 on 100 x 100 documents at 100 x 100 pixels; sRGB filters unless a test is about linearRGB.

namespace a = jage::assets;

namespace {

std::string svg_doc(const std::string& body) {
    return "<svg xmlns=\"http://www.w3.org/2000/svg\" xmlns:xlink=\"http://www.w3.org/1999/xlink\" viewBox=\"0 0 100 100\">" + body + "</svg>";
}
a::VectorDocument parse(const std::string& text) {
    a::VectorDocument doc;
    std::string error;
    if (!a::parse_svg(text, doc, error)) doc = a::VectorDocument{};
    return doc;
}
a::Image render(const std::string& body) { return a::rasterize_vector(parse(svg_doc(body)), 100, 100); }
const std::uint8_t* px(const a::Image& img, std::uint32_t x, std::uint32_t y) { return img.pixels.data() + (static_cast<std::size_t>(y) * img.width + x) * 4; }
bool is(const a::Image& img, std::uint32_t x, std::uint32_t y, int r, int g, int b, int al, int tol = 1) {
    const std::uint8_t* c = px(img, x, y);
    return std::abs(c[0] - r) <= tol && std::abs(c[1] - g) <= tol && std::abs(c[2] - b) <= tol && std::abs(c[3] - al) <= tol;
}
bool empty(const a::Image& img, std::uint32_t x, std::uint32_t y) { return px(img, x, y)[3] == 0; }
bool red(const a::Image& img, std::uint32_t x, std::uint32_t y) { return is(img, x, y, 255, 0, 0, 255, 0); }

// The filter `f` over the whole viewport in sRGB, applied to `element`.
std::string filtered(const std::string& primitives, const std::string& element, const std::string& filter_attrs = "") {
    return "<defs><filter id=\"f\" filterUnits=\"userSpaceOnUse\" x=\"0\" y=\"0\" width=\"100\" height=\"100\" color-interpolation-filters=\"sRGB\" " + filter_attrs + ">" + primitives + "</filter></defs>" + element;
}
const std::string kSquare = "<rect x=\"20\" y=\"20\" width=\"20\" height=\"20\" fill=\"#f00\" filter=\"url(#f)\"/>";
const std::string kFull = "<rect width=\"100\" height=\"100\" fill=\"#f00\" filter=\"url(#f)\"/>";

}  // namespace

// ---- 9.6 feColorMatrix, 9.7 feComponentTransfer

JAGE_TEST(svg_filter, blur_edge_modes) {
    // 9.14 edgeMode: none (the initial value) extends with transparent black, duplicate with the edge pixels, wrap with the opposite edge
    const std::string left = "<rect width=\"10\" height=\"100\" fill=\"#000\" filter=\"url(#f)\"/>";
    const a::Image none = render(filtered("<feGaussianBlur stdDeviation=\"1 0\"/>", left));
    const a::Image dup = render(filtered("<feGaussianBlur stdDeviation=\"1 0\" edgeMode=\"duplicate\"/>", left));
    const a::Image wrap = render(filtered("<feGaussianBlur stdDeviation=\"1 0\" edgeMode=\"wrap\"/>", left));
    JAGE_CHECK(is(none, 0, 50, 0, 0, 0, 178) && is(dup, 0, 50, 0, 0, 0, 255) && is(wrap, 0, 50, 0, 0, 0, 178));  // the taps left of x = 0 are zero, the pixel itself, wrapped from x 97..99 (empty)
    JAGE_CHECK(empty(none, 99, 50) && empty(dup, 99, 50) && is(wrap, 99, 50, 0, 0, 0, 77));                      // wrapped: the taps 100, 101, 102 are the pixels 0, 1, 2
    JAGE_CHECK(is(wrap, 98, 50, 0, 0, 0, 15) && is(wrap, 97, 50, 0, 0, 0, 1) && empty(wrap, 96, 50));
}

JAGE_TEST(svg_filter, color_matrix_types) {
    // matrix: the 20 values are the rows R', G', B', A' of a 4x5 matrix over R G B A 1 (unpremultiplied): swapping red and blue
    const a::Image sw = render(filtered("<feColorMatrix type=\"matrix\" values=\"0 0 1 0 0  0 1 0 0 0  1 0 0 0 0  0 0 0 1 0\"/>", kSquare));
    JAGE_CHECK(is(sw, 30, 30, 0, 0, 255, 255, 0));
    // the translation column and the alpha row: R' = 0.5, A' = 0.5 A + 0.25
    const a::Image mat = render(filtered("<feColorMatrix type=\"matrix\" values=\"0 0 0 0 0.5  0 0 0 0 0  0 0 0 0 0  0 0 0 0.5 0.25\"/>", kSquare));
    JAGE_CHECK(is(mat, 30, 30, 128, 0, 0, 191, 1));  // alpha 0.75, red 0.5
    // a matrix needs 20 values, otherwise it is the identity
    JAGE_CHECK(is(render(filtered("<feColorMatrix type=\"matrix\" values=\"0 0 1\"/>", kSquare)), 30, 30, 255, 0, 0, 255, 0));
    // saturate 0 is grey with the luminance 0.213 R + 0.715 G + 0.072 B = 0.213 for red: 54; saturate 1 is the identity; 0.5 halves the distance
    JAGE_CHECK(is(render(filtered("<feColorMatrix type=\"saturate\" values=\"0\"/>", kSquare)), 30, 30, 54, 54, 54, 255, 1));
    JAGE_CHECK(is(render(filtered("<feColorMatrix type=\"saturate\" values=\"1\"/>", kSquare)), 30, 30, 255, 0, 0, 255, 0));
    JAGE_CHECK(is(render(filtered("<feColorMatrix type=\"saturate\" values=\"0.5\"/>", kSquare)), 30, 30, 154, 27, 27, 255, 1));  // R' = 0.213 + 0.787 * 0.5 = 0.6065, G' = B' = 0.213 - 0.213 * 0.5 = 0.1065
    JAGE_CHECK(is(render(filtered("<feColorMatrix type=\"saturate\"/>", kSquare)), 30, 30, 255, 0, 0, 255, 0));  // the initial value is 1
    // hueRotate 180 of red: cos = -1, sin = 0: G' = B' = 0.213 + 0.213 = 0.426 (109), R' = 0.213 - 0.787 = -0.574 clamped to 0
    JAGE_CHECK(is(render(filtered("<feColorMatrix type=\"hueRotate\" values=\"180\"/>", kSquare)), 30, 30, 0, 109, 109, 255, 1));
    JAGE_CHECK(is(render(filtered("<feColorMatrix type=\"hueRotate\" values=\"0\"/>", kSquare)), 30, 30, 255, 0, 0, 255, 0));
    // hueRotate 120: cos = -0.5, sin = 0.866: R' = 0.213 - 0.3935 - 0.1845 -> clamped 0 (a00 = 0.213 + (-0.5)(0.787) - 0.866 (0.213) = -0.3659), G' = a10 = 0.213 + 0.1065 + 0.866 * 0.143 = 0.4433 (113), B' = a20 = 0.213 + 0.1065 - 0.866 * 0.787 = -0.3622 -> 0
    JAGE_CHECK(is(render(filtered("<feColorMatrix type=\"hueRotate\" values=\"120\"/>", kSquare)), 30, 30, 0, 113, 0, 255, 1));
    // luminanceToAlpha: A' = 0.2126 R + 0.7152 G + 0.0722 B, the colour is black: red is 0.2126 (54), white is 1
    JAGE_CHECK(is(render(filtered("<feColorMatrix type=\"luminanceToAlpha\"/>", kSquare)), 30, 30, 0, 0, 0, 54, 1));
    JAGE_CHECK(is(render(filtered("<feColorMatrix type=\"luminanceToAlpha\"/>", "<rect x=\"20\" y=\"20\" width=\"20\" height=\"20\" fill=\"#fff\" filter=\"url(#f)\"/>")), 30, 30, 0, 0, 0, 255, 0));
    // the matrix works on unpremultiplied values: half transparent red keeps its colour through the identity
    JAGE_CHECK(is(render(filtered("<feColorMatrix type=\"matrix\" values=\"1 0 0 0 0  0 1 0 0 0  0 0 1 0 0  0 0 0 1 0\"/>", "<rect x=\"20\" y=\"20\" width=\"20\" height=\"20\" fill=\"#f00\" fill-opacity=\"0.5\" filter=\"url(#f)\"/>")), 30, 30, 255, 0, 0, 128, 1));
    // linearRGB (the initial value of color-interpolation-filters): the same swap, and a half grey through the identity stays itself
    const std::string lin = "<defs><filter id=\"f\" filterUnits=\"userSpaceOnUse\" x=\"0\" y=\"0\" width=\"100\" height=\"100\"><feColorMatrix type=\"matrix\" values=\"1 0 0 0 0  0 1 0 0 0  0 0 1 0 0  0 0 0 1 0\"/></filter></defs>";
    JAGE_CHECK(is(render(lin + "<rect width=\"100\" height=\"100\" fill=\"#808080\" filter=\"url(#f)\"/>"), 50, 50, 128, 128, 128, 255, 1));
    // a linearRGB saturate(0) of red: the luminance 0.213 of linear red is 0.213, which is sRGB 0.5 (124)
    const std::string lin_sat = "<defs><filter id=\"f\" filterUnits=\"userSpaceOnUse\" x=\"0\" y=\"0\" width=\"100\" height=\"100\"><feColorMatrix type=\"saturate\" values=\"0\"/></filter></defs>";
    JAGE_CHECK(is(render(lin_sat + "<rect width=\"100\" height=\"100\" fill=\"#f00\" filter=\"url(#f)\"/>"), 50, 50, 127, 127, 127, 255, 2));  // sRGB(0.213) = 1.055 * 0.213^(1/2.4) - 0.055 = 0.4986
}

JAGE_TEST(svg_filter, component_transfer_functions) {
    const std::string grey = "<rect width=\"100\" height=\"100\" fill=\"#808080\" filter=\"url(#f)\"/>";  // 128 / 255 = 0.50196
    // linear: slope C + intercept: 0.5 * 0.50196 + 0.25 = 0.501 (128); table "1 0" inverts (127); discrete "0 1" puts 0.50196 in the upper half (255)
    const a::Image img = render(filtered("<feComponentTransfer><feFuncR type=\"linear\" slope=\"0.5\" intercept=\"0.25\"/><feFuncG type=\"table\" tableValues=\"1 0\"/><feFuncB type=\"discrete\" tableValues=\"0 1\"/></feComponentTransfer>", grey));
    JAGE_CHECK(is(img, 50, 50, 128, 127, 255, 255, 1));
    // gamma: amplitude C^exponent + offset: 0.50196^2 = 0.252 (64), + 0.1
    JAGE_CHECK(is(render(filtered("<feComponentTransfer><feFuncR type=\"gamma\" amplitude=\"1\" exponent=\"2\" offset=\"0\"/><feFuncG type=\"gamma\" amplitude=\"2\" exponent=\"1\" offset=\"-0.5\"/></feComponentTransfer>", grey)), 50, 50, 64, 128, 128, 255, 1));
    // a table with three values interpolates between neighbours: C = 0.50196 lies in the second segment (1/2..1): p1 + (C - 0.5) * 2 (p2 - p1) = 0.2 + 0.00392 * 2 * 0.6 = 0.2047 (52)
    JAGE_CHECK(is(render(filtered("<feComponentTransfer><feFuncR type=\"table\" tableValues=\"0 0.2 0.8\"/></feComponentTransfer>", grey)), 50, 50, 52, 128, 128, 255, 1));
    // discrete with four values: floor(C * 4) = 2 -> the third value
    JAGE_CHECK(is(render(filtered("<feComponentTransfer><feFuncR type=\"discrete\" tableValues=\"0 0.2 0.4 0.6\"/></feComponentTransfer>", grey)), 50, 50, 102, 128, 128, 255, 1));
    // the alpha function, applied to the unpremultiplied colour: alpha 0.5 * 1 = 0.5 stays the colour
    JAGE_CHECK(is(render(filtered("<feComponentTransfer><feFuncA type=\"linear\" slope=\"0.5\"/></feComponentTransfer>", kFull)), 50, 50, 255, 0, 0, 128, 1));
    // an unknown type, or a table without values, is the identity; identity and missing functions leave the channel alone
    JAGE_CHECK(is(render(filtered("<feComponentTransfer><feFuncR type=\"bogus\"/><feFuncG type=\"table\"/><feFuncB type=\"identity\"/></feComponentTransfer>", grey)), 50, 50, 128, 128, 128, 255, 0));
    // the last function of a kind wins
    JAGE_CHECK(is(render(filtered("<feComponentTransfer><feFuncR type=\"linear\" slope=\"0\" intercept=\"1\"/><feFuncR type=\"linear\" slope=\"0\" intercept=\"0\"/></feComponentTransfer>", grey)), 50, 50, 0, 128, 128, 255, 0));
}

// ---- 9.5 feBlend (Compositing and Blending 1 section 10 and 11)

JAGE_TEST(svg_filter, blend_modes) {
    // the source colour (1, 0.2, 0) = #ff3300 over the backdrop (0.4, 0.4, 0.4) = #666666; every value worked out from the formula of its mode
    const std::string two = "<feFlood flood-color=\"#ff3300\" result=\"s\"/><feFlood flood-color=\"#666666\" result=\"b\"/>";
    auto mode = [&](const char* m) { return render(filtered(two + "<feBlend mode=\"" + m + "\" in=\"s\" in2=\"b\"/>", kSquare)); };
    JAGE_CHECK(is(mode("normal"), 30, 30, 255, 51, 0, 255, 1));
    JAGE_CHECK(is(mode("multiply"), 30, 30, 102, 20, 0, 255, 1));       // 0.4, 0.08, 0
    JAGE_CHECK(is(mode("screen"), 30, 30, 255, 133, 102, 255, 1));      // 1, 0.4 + 0.2 - 0.08 = 0.52, 0.4
    JAGE_CHECK(is(mode("overlay"), 30, 30, 204, 41, 0, 255, 1));        // backdrop 0.4 <= 0.5: multiply(source, 2 * 0.4): 0.8, 0.16, 0
    JAGE_CHECK(is(mode("darken"), 30, 30, 102, 51, 0, 255, 1));
    JAGE_CHECK(is(mode("lighten"), 30, 30, 255, 102, 102, 255, 1));
    JAGE_CHECK(is(mode("hard-light"), 30, 30, 255, 41, 0, 255, 1));     // source 1 > 0.5: screen(0.4, 1) = 1; 0.2 <= 0.5: multiply(0.4, 0.4) = 0.16; 0
    JAGE_CHECK(is(mode("soft-light"), 30, 30, 161, 65, 41, 255, 1));    // sqrt(0.4) = 0.6325; 0.4 - 0.6 * 0.4 * 0.6 = 0.256; 0.4 - 0.4 * 0.6 = 0.16
    JAGE_CHECK(is(mode("difference"), 30, 30, 153, 51, 102, 255, 1));
    JAGE_CHECK(is(mode("exclusion"), 30, 30, 153, 112, 102, 255, 1));   // 0.4 + s - 0.8 s
    JAGE_CHECK(is(mode("hue"), 30, 30, 102, 102, 102, 255, 1));         // the saturation of the backdrop is 0
    JAGE_CHECK(is(mode("saturation"), 30, 30, 102, 102, 102, 255, 1));
    JAGE_CHECK(is(mode("color"), 30, 30, 244, 49, 0, 255, 1));          // the source with the luminance 0.4 of the backdrop, clipped
    JAGE_CHECK(is(mode("luminosity"), 30, 30, 107, 107, 107, 255, 1));  // the backdrop with the luminance 0.3 + 0.59 * 0.2 = 0.418 of the source
    JAGE_CHECK(is(mode("bogus"), 30, 30, 255, 51, 0, 255, 1));          // an unknown mode is normal
    // colour dodge and burn against (0.2, 0.2, 0.2) with the source (0.4, 0, 1)
    const std::string db = "<feFlood flood-color=\"#6600ff\" result=\"s\"/><feFlood flood-color=\"#333333\" result=\"b\"/>";
    JAGE_CHECK(is(render(filtered(db + "<feBlend mode=\"color-dodge\" in=\"s\" in2=\"b\"/>", kSquare)), 30, 30, 85, 51, 255, 255, 1));  // 0.2 / 0.6, 0.2 / 1, 1
    JAGE_CHECK(is(render(filtered(db + "<feBlend mode=\"color-burn\" in=\"s\" in2=\"b\"/>", kSquare)), 30, 30, 0, 0, 51, 255, 1));    // 1 - min(1, 0.8 / 0.4), 0 for a black source, 1 - 0.8
    // with alpha: half red over opaque blue, normal: (1 - ab) cs + (1 - as) cb + as ab B = 0.5 red + 0.5 blue
    const a::Image al = render(filtered("<feFlood flood-color=\"#f00\" flood-opacity=\"0.5\" result=\"s\"/><feFlood flood-color=\"#00f\" result=\"b\"/><feBlend in=\"s\" in2=\"b\"/>", kSquare));
    JAGE_CHECK(is(al, 30, 30, 128, 0, 128, 255, 1));
    const a::Image mul = render(filtered("<feFlood flood-color=\"#f80\" flood-opacity=\"0.5\" result=\"s\"/><feFlood flood-color=\"#0ff\" flood-opacity=\"0.5\" result=\"b\"/><feBlend mode=\"multiply\" in=\"s\" in2=\"b\"/>", kSquare));
    // alpha 0.5 + 0.5 - 0.25 = 0.75; colour = 0.5 * 0.5 (0.5 s) + 0.5 * 0.5 cb + 0.25 s cb with s = (1, 0.533, 0), cb = (0, 1, 1): premult (0.25 + 0 + 0.0, 0.1333 + 0.25 + 0.1333, 0.0 + 0.25 + 0)
    JAGE_CHECK(is(mul, 30, 30, 85, 176, 85, 191, 2));  // premultiplied (0.25, 0.5167, 0.25) over 0.75: (0.3333, 0.6889, 0.3333)
}

// ---- 9.8 feComposite, 9.16 feMerge

JAGE_TEST(svg_filter, composite_operators) {
    // red at 0.5 over x 0..60 (A) and blue at 0.5 over x 40..100 (B): alone A is premultiplied (0.5, 0, 0, 0.5); in the overlap x 40..60 both
    const std::string ab = "<feFlood flood-color=\"#f00\" flood-opacity=\"0.5\" x=\"0\" y=\"0\" width=\"60\" height=\"100\" result=\"a\"/><feFlood flood-color=\"#00f\" flood-opacity=\"0.5\" x=\"40\" y=\"0\" width=\"60\" height=\"100\" result=\"b\"/>";
    auto op = [&](const char* o, const char* extra = "") { return render(filtered(ab + "<feComposite in=\"a\" in2=\"b\" operator=\"" + o + "\" " + extra + "/>", kFull)); };
    const a::Image over = op("over");
    JAGE_CHECK(is(over, 20, 50, 255, 0, 0, 128, 1) && is(over, 80, 50, 0, 0, 255, 128, 1) && is(over, 50, 50, 170, 0, 85, 191, 1));  // (0.5, 0, 0.25) over alpha 0.75
    const a::Image in = op("in");
    JAGE_CHECK(empty(in, 20, 50) && empty(in, 80, 50) && is(in, 50, 50, 255, 0, 0, 64, 1));  // Cs * ab = 0.25, alpha 0.25
    const a::Image out = op("out");
    JAGE_CHECK(is(out, 20, 50, 255, 0, 0, 128, 1) && empty(out, 80, 50) && is(out, 50, 50, 255, 0, 0, 64, 1));
    const a::Image atop = op("atop");
    JAGE_CHECK(empty(atop, 20, 50) && is(atop, 80, 50, 0, 0, 255, 128, 1) && is(atop, 50, 50, 128, 0, 128, 128, 1));  // Cs ab + Cb (1 - as) = (0.25, 0, 0.25) over alpha ab = 0.5
    const a::Image xr = op("xor");
    JAGE_CHECK(is(xr, 20, 50, 255, 0, 0, 128, 1) && is(xr, 80, 50, 0, 0, 255, 128, 1) && is(xr, 50, 50, 128, 0, 128, 128, 1));
    const a::Image lighter = op("lighter");
    JAGE_CHECK(is(lighter, 20, 50, 255, 0, 0, 128, 1) && is(lighter, 50, 50, 128, 0, 128, 255, 1));  // (0.5, 0, 0.5, 1)
    // an unknown operator is over
    JAGE_CHECK(is(op("bogus"), 50, 50, 170, 0, 85, 191, 1));
    // arithmetic: k1 i1 i2 + k2 i1 + k3 i2 + k4 on every premultiplied channel, clamped to 0..1
    const a::Image sum = op("arithmetic", "k2=\"1\" k3=\"1\"");  // A + B
    JAGE_CHECK(is(sum, 20, 50, 255, 0, 0, 128, 1) && is(sum, 50, 50, 128, 0, 128, 255, 1) && is(sum, 80, 50, 0, 0, 255, 128, 1));
    const a::Image prod = op("arithmetic", "k1=\"1\"");  // i1 i2: (0.5, 0, 0, 0.5) * (0, 0, 0.5, 0.5) = (0, 0, 0, 0.25)
    JAGE_CHECK(is(prod, 50, 50, 0, 0, 0, 64, 1) && empty(prod, 20, 50));
    const a::Image offset = op("arithmetic", "k4=\"0.25\"");  // + 0.25 everywhere, the colour limited by the alpha
    JAGE_CHECK(is(offset, 20, 50, 255, 255, 255, 64, 1) && is(offset, 99, 99, 255, 255, 255, 64, 1));  // alpha 0.25, colour 0.25 each
    const a::Image clamp = op("arithmetic", "k2=\"3\"");  // 3 * 0.5 = 1.5 clamped to 1 on red and alpha
    JAGE_CHECK(is(clamp, 20, 50, 255, 0, 0, 255, 0));
    // the default operator arithmetic coefficients are 0: nothing
    JAGE_CHECK(empty(op("arithmetic"), 50, 50));
}

// ---- 9.19 feTile, 9.17 feMorphology, 9.9 feConvolveMatrix, 9.11 feDisplacementMap, 9.21 feTurbulence

JAGE_TEST(svg_filter, drop_shadow_equals_its_expansion) {
    // 9.12: blur of the alpha, offset, flood, composite in, merge under the input
    const std::string element = "<rect x=\"20\" y=\"20\" width=\"30\" height=\"30\" fill=\"#f00\" opacity=\"1\" filter=\"url(#f)\"/>";
    for (const char* units : {"color-interpolation-filters=\"sRGB\"", "color-interpolation-filters=\"linearRGB\""}) {
        const std::string drop = std::string("<defs><filter id=\"f\" filterUnits=\"userSpaceOnUse\" x=\"0\" y=\"0\" width=\"100\" height=\"100\" ") + units + "><feDropShadow dx=\"5\" dy=\"8\" stdDeviation=\"2.5\" flood-color=\"#003\" flood-opacity=\"0.6\"/></filter></defs>" + element;
        const std::string chain = std::string("<defs><filter id=\"f\" filterUnits=\"userSpaceOnUse\" x=\"0\" y=\"0\" width=\"100\" height=\"100\" ") + units +
                                  "><feGaussianBlur in=\"SourceAlpha\" stdDeviation=\"2.5\"/><feOffset dx=\"5\" dy=\"8\" result=\"offsetblur\"/><feFlood flood-color=\"#003\" flood-opacity=\"0.6\"/><feComposite in2=\"offsetblur\" operator=\"in\"/>"
                                  "<feMerge><feMergeNode/><feMergeNode in=\"SourceGraphic\"/></feMerge></filter></defs>" + element;
        const a::Image d = render(drop), c = render(chain);
        JAGE_CHECK(d.pixels == c.pixels);
        // and it is a shadow: opaque red inside, translucent dark blue right and below, nothing far away
        JAGE_CHECK(red(d, 30, 30) && px(d, 53, 45)[3] > 40 && px(d, 53, 45)[3] < 250 && px(d, 40, 56)[3] > 40 && px(d, 90, 90)[3] == 0 && px(d, 5, 5)[3] == 0);
        JAGE_CHECK(px(d, 53, 45)[2] > px(d, 53, 45)[0]);  // the shadow is blue-ish (#003)
    }
    // the defaults: dx 2, dy 2, stdDeviation 2, black
    const a::Image def = render(filtered("<feDropShadow/>", "<rect x=\"20\" y=\"20\" width=\"30\" height=\"30\" fill=\"#f00\" filter=\"url(#f)\"/>"));
    JAGE_CHECK(red(def, 30, 30) && px(def, 51, 40)[3] > 20 && px(def, 51, 40)[0] < 20 && px(def, 70, 70)[3] == 0);
    // a deviation of 0 gives a hard shadow: exactly the offset square
    const a::Image hard = render(filtered("<feDropShadow dx=\"10\" dy=\"10\" stdDeviation=\"0\" flood-color=\"#00f\"/>", kSquare));
    JAGE_CHECK(red(hard, 25, 25) && red(hard, 35, 35) && is(hard, 45, 45, 0, 0, 255, 255, 0) && is(hard, 49, 49, 0, 0, 255, 255, 0) && empty(hard, 50, 50) && empty(hard, 45, 25));
}

JAGE_TEST(svg_filter, tile_repeats_the_input_subregion) {
    // the tile is the 20 x 20 subregion at the origin: the left half red. Tiled over the filter region (the default subregion of feTile)
    const std::string src = "<rect width=\"10\" height=\"20\" fill=\"#f00\" filter=\"url(#f)\"/>";
    const a::Image t = render(filtered("<feOffset dx=\"0\" dy=\"0\" x=\"0\" y=\"0\" width=\"20\" height=\"20\" result=\"t\"/><feTile in=\"t\"/>", src));
    JAGE_CHECK(red(t, 5, 5) && empty(t, 15, 5) && red(t, 25, 5) && empty(t, 35, 5) && red(t, 45, 45) && empty(t, 55, 45) && red(t, 85, 95) && empty(t, 95, 95) && red(t, 5, 99) && empty(t, 10, 50));
    // the origin of the tiling is the input subregion's corner, not the region's
    const a::Image o = render(filtered("<feOffset dx=\"0\" dy=\"0\" x=\"5\" y=\"0\" width=\"20\" height=\"20\" result=\"t\"/><feTile in=\"t\"/>", src));  // the tile is x 5..25: red on 5..10
    JAGE_CHECK(red(o, 6, 5) && empty(o, 12, 5) && red(o, 26, 5) && empty(o, 32, 5) && empty(o, 2, 5) && empty(o, 20, 5));
}

// ---- filter references, the filter property and CSS filter functions (section 5, 13)

JAGE_TEST(svg_filter, morphology_erode_and_dilate) {
    // a radius of 1 is a window of 3 x 3 pixels around each pixel
    const std::string dot = "<rect x=\"50\" y=\"50\" width=\"1\" height=\"1\" fill=\"#000\" filter=\"url(#f)\"/>";
    const a::Image d = render(filtered("<feMorphology operator=\"dilate\" radius=\"1\"/>", dot));
    JAGE_CHECK(is(d, 49, 49, 0, 0, 0, 255, 0) && is(d, 51, 51, 0, 0, 0, 255, 0) && is(d, 50, 50, 0, 0, 0, 255, 0) && empty(d, 48, 50) && empty(d, 52, 50) && empty(d, 50, 52));
    const a::Image d2 = render(filtered("<feMorphology operator=\"dilate\" radius=\"2 0\"/>", dot));  // 5 wide, 1 high
    JAGE_CHECK(is(d2, 48, 50, 0, 0, 0, 255, 0) && is(d2, 52, 50, 0, 0, 0, 255, 0) && empty(d2, 47, 50) && empty(d2, 50, 49));
    const a::Image e = render(filtered("<feMorphology operator=\"erode\" radius=\"1\"/>", "<rect x=\"40\" y=\"40\" width=\"3\" height=\"3\" fill=\"#000\" filter=\"url(#f)\"/>"));
    JAGE_CHECK(is(e, 41, 41, 0, 0, 0, 255, 0) && empty(e, 40, 41) && empty(e, 42, 41) && empty(e, 41, 40) && empty(e, 41, 42));
    // erode is the initial operator; a radius of zero or less is the identity (Filter Effects 1)
    JAGE_CHECK(empty(render(filtered("<feMorphology radius=\"1\"/>", dot)), 50, 50));
    JAGE_CHECK(is(render(filtered("<feMorphology operator=\"dilate\" radius=\"0\"/>", dot)), 50, 50, 0, 0, 0, 255, 0) && empty(render(filtered("<feMorphology operator=\"dilate\" radius=\"0\"/>", dot)), 49, 50));
    // the radius is in user units: scale(2) doubles it
    const a::Image sc = render("<defs><filter id=\"f\" filterUnits=\"userSpaceOnUse\" x=\"0\" y=\"0\" width=\"50\" height=\"50\" color-interpolation-filters=\"sRGB\"><feMorphology operator=\"dilate\" radius=\"1\"/></filter></defs><g transform=\"scale(2)\"><rect x=\"25\" y=\"25\" width=\"1\" height=\"1\" fill=\"#000\" filter=\"url(#f)\"/></g>");
    JAGE_CHECK(is(sc, 48, 48, 0, 0, 0, 255, 0) && is(sc, 53, 53, 0, 0, 0, 255, 0) && empty(sc, 46, 50) && empty(sc, 55, 50));
}

JAGE_TEST(svg_filter, convolve_matrix) {
    const std::string dot = "<rect x=\"50\" y=\"50\" width=\"1\" height=\"1\" fill=\"#000\" filter=\"url(#f)\"/>";
    // the identity kernel
    const a::Image id = render(filtered("<feConvolveMatrix order=\"3\" kernelMatrix=\"0 0 0 0 1 0 0 0 0\"/>", dot));
    JAGE_CHECK(is(id, 50, 50, 0, 0, 0, 255, 0) && empty(id, 49, 50) && empty(id, 51, 50));
    // a box kernel with the divisor 9 spreads one pixel to 1/9 each: 28.3
    const a::Image box = render(filtered("<feConvolveMatrix order=\"3\" kernelMatrix=\"1 1 1 1 1 1 1 1 1\"/>", dot));  // the divisor defaults to the sum of the kernel
    JAGE_CHECK(is(box, 50, 50, 0, 0, 0, 28) && is(box, 49, 49, 0, 0, 0, 28) && is(box, 51, 51, 0, 0, 0, 28) && empty(box, 48, 50));
    // the kernel is applied flipped (9.9: kernelMatrix(orderX - j - 1, orderY - i - 1)): the single 1 right of the centre moves the image right
    const a::Image right = render(filtered("<feConvolveMatrix order=\"3\" kernelMatrix=\"0 0 0 0 0 1 0 0 0\"/>", dot));
    JAGE_CHECK(is(right, 51, 50, 0, 0, 0, 255, 0) && empty(right, 50, 50) && empty(right, 49, 50));
    const a::Image down = render(filtered("<feConvolveMatrix order=\"3\" kernelMatrix=\"0 0 0 0 0 0 0 1 0\"/>", dot));
    JAGE_CHECK(is(down, 50, 51, 0, 0, 0, 255, 0) && empty(down, 50, 50));
    // targetX and targetY move the matrix: with the target at (0, 0) the centre element of a 3 x 3 kernel looks one right and one down... : the result at (x, y) reads source (x - 0 + j, y - 0 + i)
    const a::Image tgt = render(filtered("<feConvolveMatrix order=\"3\" targetX=\"0\" targetY=\"0\" kernelMatrix=\"0 0 0 0 1 0 0 0 0\"/>", dot));
    JAGE_CHECK(is(tgt, 49, 49, 0, 0, 0, 255, 0) && empty(tgt, 50, 50));
    // divisor and bias: divisor 2 halves, bias adds bias * alpha of the pixel (0 outside the dot)
    JAGE_CHECK(is(render(filtered("<feConvolveMatrix order=\"3\" kernelMatrix=\"0 0 0 0 1 0 0 0 0\" divisor=\"2\"/>", dot)), 50, 50, 0, 0, 0, 128, 1));
    // an invalid kernel (wrong number of values) gives a transparent result
    JAGE_CHECK(empty(render(filtered("<feConvolveMatrix order=\"3\" kernelMatrix=\"1 1 1\"/>", dot)), 50, 50));
    // edge modes at the border of the filter region: duplicate (the initial value) extends the edge pixels, none uses transparent black
    const std::string edge = "<rect width=\"100\" height=\"100\" fill=\"#000\" filter=\"url(#f)\"/>";
    JAGE_CHECK(is(render(filtered("<feConvolveMatrix order=\"3\" kernelMatrix=\"1 1 1 1 1 1 1 1 1\"/>", edge)), 0, 0, 0, 0, 0, 255, 0));
    JAGE_CHECK(is(render(filtered("<feConvolveMatrix order=\"3\" edgeMode=\"none\" kernelMatrix=\"1 1 1 1 1 1 1 1 1\"/>", edge)), 0, 0, 0, 0, 0, 113, 1));  // 4 of the 9 taps
    // preserveAlpha keeps the alpha and convolves the colour of the unpremultiplied pixels
    const a::Image pa = render(filtered("<feConvolveMatrix order=\"3\" preserveAlpha=\"true\" kernelMatrix=\"0 0 0 0 1 0 0 0 0\"/>", "<rect x=\"20\" y=\"20\" width=\"20\" height=\"20\" fill=\"#f00\" fill-opacity=\"0.5\" filter=\"url(#f)\"/>"));
    JAGE_CHECK(is(pa, 30, 30, 255, 0, 0, 128, 1));
}

JAGE_TEST(svg_filter, references_and_the_filter_property) {
    // a reference to something that is not a filter, or to nothing, leaves the element as it is
    JAGE_CHECK(red(render("<rect width=\"100\" height=\"100\" fill=\"#f00\" filter=\"url(#nothing)\"/>"), 50, 50));
    JAGE_CHECK(red(render("<g id=\"g\"/><rect width=\"100\" height=\"100\" fill=\"#f00\" filter=\"url(#g)\"/>"), 50, 50));
    JAGE_CHECK(red(render("<rect width=\"100\" height=\"100\" fill=\"#f00\" filter=\"none\"/>"), 50, 50));
    // a filter without primitives: the element is not rendered (Filter Effects 1, section 9.3)
    JAGE_CHECK(empty(render("<defs><filter id=\"f\" filterUnits=\"userSpaceOnUse\" x=\"0\" y=\"0\" width=\"100\" height=\"100\"/></defs><rect width=\"100\" height=\"100\" fill=\"#f00\" filter=\"url(#f)\"/>"), 50, 50));
    // a zero region disables rendering
    JAGE_CHECK(empty(render("<defs><filter id=\"f\" filterUnits=\"userSpaceOnUse\" x=\"0\" y=\"0\" width=\"0\" height=\"100\"><feOffset/></filter></defs><rect width=\"100\" height=\"100\" fill=\"#f00\" filter=\"url(#f)\"/>"), 50, 50));
    // the property from a style sheet and the style attribute
    const std::string defs = "<defs><filter id=\"f\" filterUnits=\"userSpaceOnUse\" x=\"0\" y=\"0\" width=\"100\" height=\"100\" color-interpolation-filters=\"sRGB\"><feOffset dx=\"30\"/></filter></defs>";
    JAGE_CHECK(red(render("<style>.k{filter:url(#f)}</style>" + defs + "<rect class=\"k\" width=\"20\" height=\"20\" fill=\"#f00\"/>"), 40, 10));
    JAGE_CHECK(red(render(defs + "<rect style=\"filter:url('#f')\" width=\"20\" height=\"20\" fill=\"#f00\"/>"), 40, 10));
    // the filter element inherits from its ancestors and not from the element: color-interpolation-filters
    const std::string inh = "<g color-interpolation-filters=\"sRGB\"><defs><filter id=\"f\" filterUnits=\"userSpaceOnUse\" x=\"0\" y=\"0\" width=\"100\" height=\"100\"><feColorMatrix type=\"saturate\" values=\"0\"/></filter></defs></g>";
    JAGE_CHECK(is(render(inh + "<rect width=\"100\" height=\"100\" fill=\"#f00\" filter=\"url(#f)\"/>"), 50, 50, 54, 54, 54, 255, 1));
    JAGE_CHECK(is(render("<g color-interpolation-filters=\"linearRGB\">" + inh + "<rect width=\"100\" height=\"100\" fill=\"#f00\" filter=\"url(#f)\"/></g>"), 50, 50, 54, 54, 54, 255, 1));
    // href templates: primitives and attributes come from the template
    const a::Image href = render("<defs><filter id=\"base\" filterUnits=\"userSpaceOnUse\" x=\"0\" y=\"0\" width=\"100\" height=\"100\" color-interpolation-filters=\"sRGB\"><feOffset dx=\"30\"/></filter><filter id=\"f\" xlink:href=\"#base\"/></defs><rect width=\"20\" height=\"20\" fill=\"#f00\" filter=\"url(#f)\"/>");
    JAGE_CHECK(red(href, 40, 10) && empty(href, 10, 10));
    // a filter that refers to itself through its own content is not possible; a filter on an element inside a filter-less group works
    JAGE_CHECK(red(render(defs + "<g><rect width=\"20\" height=\"20\" fill=\"#f00\" filter=\"url(#f)\"/></g>"), 40, 10));
    // a filter on an empty group draws nothing and does not fail
    JAGE_CHECK(empty(render(defs + "<g filter=\"url(#f)\"/>"), 10, 10));
    // too many primitives: the element is not rendered
    std::string many;
    for (int i = 0; i < 65; ++i) many += "<feOffset dx=\"0\"/>";
    JAGE_CHECK(empty(render(filtered(many, kFull)), 50, 50));
    std::string fine;
    for (int i = 0; i < 64; ++i) fine += "<feOffset dx=\"0\"/>";
    JAGE_CHECK(red(render(filtered(fine, kFull)), 50, 50));
}

JAGE_TEST(svg_filter, css_filter_functions) {
    const std::string sq = "<rect x=\"20\" y=\"20\" width=\"20\" height=\"20\" fill=\"#f00\" style=\"filter:";
    JAGE_CHECK(is(render(sq + "grayscale(1)\"/>"), 30, 30, 54, 54, 54, 255, 1));
    JAGE_CHECK(is(render(sq + "grayscale(100%)\"/>"), 30, 30, 54, 54, 54, 255, 1));
    JAGE_CHECK(is(render(sq + "grayscale()\"/>"), 30, 30, 54, 54, 54, 255, 1));  // the default is 100%
    JAGE_CHECK(is(render(sq + "grayscale(0)\"/>"), 30, 30, 255, 0, 0, 255, 0));
    JAGE_CHECK(is(render(sq + "sepia(1)\"/>"), 30, 30, 100, 89, 69, 255, 1));
    JAGE_CHECK(is(render(sq + "saturate(0)\"/>"), 30, 30, 54, 54, 54, 255, 1));
    JAGE_CHECK(is(render(sq + "hue-rotate(180deg)\"/>"), 30, 30, 0, 109, 109, 255, 1));
    JAGE_CHECK(is(render(sq + "hue-rotate(0.5turn)\"/>"), 30, 30, 0, 109, 109, 255, 1));
    JAGE_CHECK(is(render(sq + "invert(1)\"/>"), 30, 30, 0, 255, 255, 255, 0));
    JAGE_CHECK(is(render(sq + "invert(0.5)\"/>"), 30, 30, 128, 128, 128, 255, 1));
    JAGE_CHECK(is(render(sq + "opacity(0.5)\"/>"), 30, 30, 255, 0, 0, 128, 1));
    JAGE_CHECK(is(render(sq + "brightness(0.2)\"/>"), 30, 30, 51, 0, 0, 255, 1));
    JAGE_CHECK(is(render(sq + "brightness(2)\"/>"), 30, 30, 255, 0, 0, 255, 0));
    JAGE_CHECK(is(render("<rect x=\"20\" y=\"20\" width=\"20\" height=\"20\" fill=\"#808080\" style=\"filter:contrast(2)\"/>"), 30, 30, 129, 129, 129, 255, 1));  // 2 * 0.50196 - 0.5 = 0.5039
    JAGE_CHECK(is(render(sq + "blur(0px)\"/>"), 30, 30, 255, 0, 0, 255, 0) && empty(render(sq + "blur(0px)\"/>"), 19, 30));
    // blur(r) is a blur of standard deviation r in sRGB; the region is not the 120% box, so the blur is not cut at the box
    const a::Image b = render("<rect x=\"0\" y=\"40\" width=\"50\" height=\"20\" fill=\"#000\" style=\"filter:blur(1px)\"/>");
    JAGE_CHECK(is(b, 49, 50, 0, 0, 0, 178, 1) && is(b, 50, 50, 0, 0, 0, 77, 1) && is(b, 51, 50, 0, 0, 0, 15, 1) && is(b, 25, 50, 0, 0, 0, 255, 0));
    // drop-shadow(dx dy [blur] [colour])
    const a::Image ds = render(sq + "drop-shadow(10px 10px 0 #00f)\"/>");
    JAGE_CHECK(red(ds, 25, 25) && red(ds, 35, 35) && is(ds, 45, 45, 0, 0, 255, 255, 0) && empty(ds, 45, 25) && empty(ds, 25, 45));
    const a::Image dc = render(sq + "drop-shadow(#00f 10px 10px)\"/>");  // the colour may come first; the default blur is 0
    JAGE_CHECK(is(dc, 45, 45, 0, 0, 255, 255, 0));
    const a::Image dcc = render("<g color=\"#0f0\"><rect x=\"20\" y=\"20\" width=\"20\" height=\"20\" fill=\"#f00\" style=\"filter:drop-shadow(10px 10px)\"/></g>");  // the default colour is currentColor
    JAGE_CHECK(is(dcc, 45, 45, 0, 255, 0, 255, 0));
    // a list applies from left to right: grayscale, then invert makes 54 into 201
    JAGE_CHECK(is(render(sq + "grayscale(1) invert(1)\"/>"), 30, 30, 201, 201, 201, 255, 1));
    JAGE_CHECK(is(render(sq + "invert(1) grayscale(1)\"/>"), 30, 30, 201, 201, 201, 255, 1));  // cyan: 0.7152 + 0.0722 = 0.7874 = 201
    // url() and functions mix
    const std::string defs = "<defs><filter id=\"f\" filterUnits=\"userSpaceOnUse\" x=\"0\" y=\"0\" width=\"100\" height=\"100\" color-interpolation-filters=\"sRGB\"><feOffset dx=\"30\"/></filter></defs>";
    const a::Image mix = render(defs + sq + "url(#f) grayscale(1)\"/>");
    JAGE_CHECK(is(mix, 60, 30, 54, 54, 54, 255, 1) && empty(mix, 30, 30));
    // an invalid function drops the declaration: the element is not filtered
    JAGE_CHECK(red(render(sq + "bogus(1)\"/>"), 30, 30) && red(render(sq + "grayscale(-1)\"/>"), 30, 30) && red(render(sq + "blur(-2px)\"/>"), 30, 30));
}

JAGE_TEST(svg_filter, filter_clip_mask_and_opacity_apply_in_that_order) {
    // filter, then clip: pixel 49 keeps the blur of the whole rect (255); clipping first would give the half rect (178)
    const std::string defs = "<defs><clipPath id=\"c\"><rect width=\"50\" height=\"100\"/></clipPath><filter id=\"f\" filterUnits=\"userSpaceOnUse\" x=\"0\" y=\"0\" width=\"100\" height=\"100\" color-interpolation-filters=\"sRGB\"><feGaussianBlur stdDeviation=\"1 0\"/></filter></defs>";
    const a::Image c = render(defs + "<rect x=\"40\" y=\"0\" width=\"20\" height=\"100\" fill=\"#000\" filter=\"url(#f)\" clip-path=\"url(#c)\"/>");
    JAGE_CHECK(is(c, 49, 50, 0, 0, 0, 255, 0) && empty(c, 50, 50) && empty(c, 55, 50) && is(c, 40, 50, 0, 0, 0, 178, 1));  // the left edge of the rect: the taps 40..43 of 46
    // the opacity applies to the filtered result: a shadow of an element with opacity 0.5 is half as dark as one without
    const std::string sh = "<defs><filter id=\"f\" filterUnits=\"userSpaceOnUse\" x=\"0\" y=\"0\" width=\"100\" height=\"100\" color-interpolation-filters=\"sRGB\"><feOffset dx=\"20\"/></filter></defs>";
    const a::Image o = render(sh + "<rect x=\"10\" y=\"10\" width=\"20\" height=\"20\" fill=\"#f00\" opacity=\"0.5\" filter=\"url(#f)\"/>");
    JAGE_CHECK(is(o, 40, 20, 255, 0, 0, 128, 1) && empty(o, 20, 20));
    // the mask applies after the filter: a mask that shows x < 40 only
    const std::string mk = "<mask id=\"m\" maskUnits=\"userSpaceOnUse\" x=\"0\" y=\"0\" width=\"100\" height=\"100\"><rect width=\"40\" height=\"100\" fill=\"#fff\"/></mask>";
    const a::Image m = render(sh + "<defs>" + mk + "</defs><rect x=\"10\" y=\"10\" width=\"20\" height=\"20\" fill=\"#f00\" filter=\"url(#f)\" mask=\"url(#m)\"/>");
    JAGE_CHECK(empty(m, 45, 20) && empty(m, 20, 20));  // the filtered result (x 30..50) is cut at 40: x 30..39 stay
    JAGE_CHECK(red(m, 35, 20) && empty(m, 40, 20));
    // a group filtered as a whole: overlapping children are blurred together (one shadow, not two)
    const a::Image g = render(sh + "<g filter=\"url(#f)\"><rect x=\"10\" y=\"10\" width=\"20\" height=\"20\" fill=\"#f00\" fill-opacity=\"0.5\"/><rect x=\"20\" y=\"10\" width=\"20\" height=\"20\" fill=\"#f00\" fill-opacity=\"0.5\"/></g>");
    JAGE_CHECK(is(g, 45, 20, 255, 0, 0, 191, 1));  // the overlap, drawn as one group: 0.75 alpha at x 40..50 (the overlap 20..30 moved by 20)
}

// ---- 9.10 feDiffuseLighting, 9.19 feSpecularLighting, 11.2 to 11.4 the light sources, 9.15 feImage

namespace {
std::string base64(const std::vector<std::uint8_t>& in) {
    static const char* const kDigits = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    for (std::size_t i = 0; i < in.size(); i += 3) {
        const std::uint32_t b = (static_cast<std::uint32_t>(in[i]) << 16) | (i + 1 < in.size() ? static_cast<std::uint32_t>(in[i + 1]) << 8 : 0u) | (i + 2 < in.size() ? static_cast<std::uint32_t>(in[i + 2]) : 0u);
        out.push_back(kDigits[(b >> 18) & 63]); out.push_back(kDigits[(b >> 12) & 63]);
        out.push_back(i + 1 < in.size() ? kDigits[(b >> 6) & 63] : '='); out.push_back(i + 2 < in.size() ? kDigits[b & 63] : '=');
    }
    return out;
}
// A w x h RGBA8 picture as a PNG data URI; `pixels` are RGBA in reading order.
std::string png_uri(std::uint32_t w, std::uint32_t h, const std::vector<std::uint8_t>& pixels) {
    a::Image img;
    img.width = w; img.height = h; img.format = a::PixelFormat::RGBA8; img.pixels = pixels;
    return "data:image/png;base64," + base64(a::encode_png(img));
}
std::string fixtures_dir() { std::string d; if (jage::platform::get_env("JAGE_ASSETS_FIXTURES", d)) return d; return jage::platform::normalize(jage::platform::join(jage::platform::executable_directory(), "../../../engine/assets/tests/fixtures")); }
// The lit image of `source` (an element with the filter applied) for a lighting primitive.
a::Image lit(const std::string& primitive, const std::string& source = kFull) { return render(filtered(primitive, source)); }
const std::string kBlack = "<rect width=\"100\" height=\"100\" fill=\"#000\" filter=\"url(#f)\"/>";
}  // namespace

JAGE_TEST(svg_filter, diffuse_lighting_with_a_distant_light) {
    // flat surface N = (0, 0, 1), distant light at elevation 30: N.L = 0.5, white light 127.5 (.5 rounds up), opaque
    const a::Image flat = lit("<feDiffuseLighting in=\"SourceAlpha\"><feDistantLight azimuth=\"0\" elevation=\"30\"/></feDiffuseLighting>");
    JAGE_CHECK(is(flat, 50, 50, 128, 128, 128, 255) && is(flat, 0, 0, 128, 128, 128, 255) && is(flat, 99, 99, 128, 128, 128, 255));
    // kd scales (diffuseConstant 2 gives 1.0), the colour of the light is lighting-color, and the unit vector is normalised
    const a::Image red = lit("<feDiffuseLighting in=\"SourceAlpha\" diffuseConstant=\"2\" lighting-color=\"#f00\"><feDistantLight elevation=\"30\"/></feDiffuseLighting>");
    JAGE_CHECK(is(red, 50, 50, 255, 0, 0, 255));
    // elevation 90 degrees: L = (0, 0, 1), N.L = 1 on a flat surface; N.L is clamped at 0 (a light below the surface)
    JAGE_CHECK(is(lit("<feDiffuseLighting in=\"SourceAlpha\"><feDistantLight elevation=\"90\"/></feDiffuseLighting>"), 10, 10, 255, 255, 255, 255));
    JAGE_CHECK(is(lit("<feDiffuseLighting in=\"SourceAlpha\"><feDistantLight elevation=\"-30\"/></feDiffuseLighting>"), 10, 10, 0, 0, 0, 255));
    // alpha step at x = 50: N = (-1, 0, 1) / sqrt 2; light from the left (azimuth 180, elevation 45) gives N.L = 1
    const std::string step = "<rect x=\"50\" width=\"50\" height=\"100\" fill=\"#000\" filter=\"url(#f)\"/>";
    const a::Image ramp = lit("<feDiffuseLighting in=\"SourceAlpha\"><feDistantLight azimuth=\"180\" elevation=\"45\"/></feDiffuseLighting>", step);
    JAGE_CHECK(is(ramp, 49, 40, 255, 255, 255, 255) && is(ramp, 50, 40, 255, 255, 255, 255) && is(ramp, 48, 40, 180, 180, 180, 255) && is(ramp, 51, 40, 180, 180, 180, 255) && is(ramp, 49, 0, 255, 255, 255, 255) && is(ramp, 50, 99, 255, 255, 255, 255));
    // surfaceScale 2: N = (-2, 0, 1) / sqrt 5, N.L = (2 * .7071 + .7071) / 2.2361 = .9487 = 242
    const a::Image scale2 = lit("<feDiffuseLighting in=\"SourceAlpha\" surfaceScale=\"2\"><feDistantLight azimuth=\"180\" elevation=\"45\"/></feDiffuseLighting>", step);
    JAGE_CHECK(is(scale2, 49, 40, 242, 242, 242, 255) && is(scale2, 48, 40, 180, 180, 180, 255));
    // the light from the right sees the same edge from behind: N.L = (-1 * .7071 + .7071) / sqrt 2 = 0
    JAGE_CHECK(is(lit("<feDiffuseLighting in=\"SourceAlpha\"><feDistantLight azimuth=\"0\" elevation=\"45\"/></feDiffuseLighting>", step), 49, 40, 0, 0, 0, 255));
    // no light source, a negative constant: a transparent result
    JAGE_CHECK(empty(lit("<feDiffuseLighting in=\"SourceAlpha\"/>"), 50, 50));
    JAGE_CHECK(empty(lit("<feDiffuseLighting in=\"SourceAlpha\" diffuseConstant=\"-1\"><feDistantLight/></feDiffuseLighting>"), 50, 50));
}

JAGE_TEST(svg_filter, diffuse_lighting_with_point_and_spot_lights) {
    // point light at (50, 50, 30), flat surface: (50, 50) is 255, (90, 50) N.L = .6 = 153, (50, 70) N.L = .832 = 212
    const std::string point = "<feDiffuseLighting in=\"SourceAlpha\" surfaceScale=\"0\"><fePointLight x=\"50\" y=\"50\" z=\"30\"/></feDiffuseLighting>";
    const a::Image pl = lit(point);
    JAGE_CHECK(is(pl, 50, 50, 255, 255, 255, 255) && is(pl, 90, 50, 153, 153, 153, 255) && is(pl, 50, 70, 212, 212, 212, 255));
    // the surface height moves the light: with surfaceScale 1 and alpha 1 the surface point is at z = 1, L = (-40, 0, 29) / 49.406 = .587 = 150
    JAGE_CHECK(is(lit("<feDiffuseLighting in=\"SourceAlpha\" surfaceScale=\"1\"><fePointLight x=\"50\" y=\"50\" z=\"30\"/></feDiffuseLighting>"), 90, 50, 150, 150, 150, 255));
    // the light position is in user space, through the matrix of the filtered element: scale(2) puts the light at (100, 100) pixels, z scaled by sqrt(det) = 2
    const a::Image moved = render("<defs><filter id=\"f\" filterUnits=\"userSpaceOnUse\" x=\"0\" y=\"0\" width=\"50\" height=\"50\" color-interpolation-filters=\"sRGB\"><feDiffuseLighting in=\"SourceAlpha\" surfaceScale=\"0\"><fePointLight x=\"25\" y=\"25\" z=\"15\"/></feDiffuseLighting></filter></defs><g transform=\"scale(2)\"><rect width=\"50\" height=\"50\" fill=\"#000\" filter=\"url(#f)\"/></g>");
    JAGE_CHECK(is(moved, 50, 50, 255, 255, 255, 255) && is(moved, 90, 50, 153, 153, 153, 255));
    // spot light at (50, 50, 40) pointing down, exponent 2: at (80, 50) -L.S = .8, N.L = .8, .64 * .8 = .512 = 131
    const std::string spot = "<feDiffuseLighting in=\"SourceAlpha\" surfaceScale=\"0\"><feSpotLight x=\"50\" y=\"50\" z=\"40\" pointsAtX=\"50\" pointsAtY=\"50\" pointsAtZ=\"0\" specularExponent=\"2\"/></feDiffuseLighting>";
    const a::Image sl = lit(spot);
    JAGE_CHECK(is(sl, 50, 50, 255, 255, 255, 255) && is(sl, 80, 50, 131, 131, 131, 255));
    // limitingConeAngle 30 (cos .866): (80, 50) at -L.S = .8 is black, (60, 50) at .9701 is lit: .9411 = 240
    const std::string cone = "<feDiffuseLighting in=\"SourceAlpha\" surfaceScale=\"0\"><feSpotLight x=\"50\" y=\"50\" z=\"40\" pointsAtX=\"50\" pointsAtY=\"50\" pointsAtZ=\"0\" limitingConeAngle=\"30\"/></feDiffuseLighting>";
    const a::Image cl = lit(cone);
    JAGE_CHECK(is(cl, 80, 50, 0, 0, 0, 255) && is(cl, 60, 50, 240, 240, 240, 255));
    // a light below the spot axis direction (the point is behind the light: -L.S < 0) gives no light
    const std::string behind = "<feDiffuseLighting in=\"SourceAlpha\" surfaceScale=\"0\"><feSpotLight x=\"50\" y=\"50\" z=\"40\" pointsAtX=\"50\" pointsAtY=\"50\" pointsAtZ=\"100\"/></feDiffuseLighting>";
    JAGE_CHECK(is(lit(behind), 50, 50, 0, 0, 0, 255));
    // primitiveUnits objectBoundingBox: the light is in fractions of the bounding box (z of the diagonal sqrt((w2 + h2) / 2) = 100 here)
    const a::Image bbox = render("<defs><filter id=\"f\" filterUnits=\"userSpaceOnUse\" x=\"0\" y=\"0\" width=\"100\" height=\"100\" primitiveUnits=\"objectBoundingBox\" color-interpolation-filters=\"sRGB\"><feDiffuseLighting in=\"SourceAlpha\" surfaceScale=\"0\"><fePointLight x=\"0.5\" y=\"0.5\" z=\"0.3\"/></feDiffuseLighting></filter></defs><rect width=\"100\" height=\"100\" fill=\"#000\" filter=\"url(#f)\"/>");
    JAGE_CHECK(is(bbox, 50, 50, 255, 255, 255, 255) && is(bbox, 90, 50, 153, 153, 153, 255));
}

JAGE_TEST(svg_filter, specular_lighting_is_premultiplied_with_the_alpha_of_the_brightest_channel) {
    // light straight on: N.H = 1, Sa = max channel; ks .5 gives white at alpha 128, red light gives (255, 0, 0, 128)
    const a::Image a1 = lit("<feSpecularLighting in=\"SourceAlpha\" specularConstant=\"0.5\"><feDistantLight elevation=\"90\"/></feSpecularLighting>");
    JAGE_CHECK(is(a1, 50, 50, 255, 255, 255, 128));
    const a::Image a2 = lit("<feSpecularLighting in=\"SourceAlpha\" specularConstant=\"0.5\" lighting-color=\"#f00\"><feDistantLight elevation=\"90\"/></feSpecularLighting>");
    JAGE_CHECK(is(a2, 50, 50, 255, 0, 0, 128));
    // elevation 60 degrees, azimuth 0: L = (.5, 0, .866), H = (.5, 0, 1.866) / 1.9319 = (.2588, 0, .9659), N.H = .9659; exponent 4 gives .8705 = 222
    JAGE_CHECK(is(lit("<feSpecularLighting in=\"SourceAlpha\" specularExponent=\"4\"><feDistantLight azimuth=\"0\" elevation=\"60\"/></feSpecularLighting>"), 50, 50, 255, 255, 255, 222));
    // on the step (surfaceScale 2), light from the left at 45 degrees: N.H = .7555, squared .5707 = 146; flat 218
    const std::string step = "<rect x=\"50\" width=\"50\" height=\"100\" fill=\"#000\" filter=\"url(#f)\"/>";
    const a::Image e1 = lit("<feSpecularLighting in=\"SourceAlpha\" surfaceScale=\"2\" specularExponent=\"2\"><feDistantLight azimuth=\"180\" elevation=\"45\"/></feSpecularLighting>", step);
    JAGE_CHECK(is(e1, 49, 40, 255, 255, 255, 146) && is(e1, 20, 40, 255, 255, 255, 218));
    // specularExponent is clamped to 1..128 and a negative constant is a transparent result
    JAGE_CHECK(is(lit("<feSpecularLighting in=\"SourceAlpha\" specularExponent=\"1000\"><feDistantLight elevation=\"90\"/></feSpecularLighting>"), 50, 50, 255, 255, 255, 255));
    JAGE_CHECK(empty(lit("<feSpecularLighting in=\"SourceAlpha\" specularConstant=\"-2\"><feDistantLight elevation=\"90\"/></feSpecularLighting>"), 50, 50));
}

JAGE_TEST(svg_filter, image_shows_an_element_of_the_document_in_the_user_space_of_the_filtered_element) {
    const std::string src = "<defs><rect id=\"src\" x=\"30\" y=\"30\" width=\"20\" height=\"20\" fill=\"#00f\"/></defs>";
    // the element is rendered like `use`: in the user space of the filtered element; the filtered element itself does not show
    const a::Image img = render(src + filtered("<feImage href=\"#src\"/>", kSquare));
    JAGE_CHECK(is(img, 30, 30, 0, 0, 255, 255, 0) && is(img, 49, 49, 0, 0, 255, 255, 0) && empty(img, 29, 40) && empty(img, 50, 40) && empty(img, 25, 25));
    // under a transform of the filtered element the picture moves and scales with it
    const a::Image moved = render(src + filtered("<feImage href=\"#src\"/>", "<g transform=\"translate(10 0)\">" + kSquare + "</g>"));
    JAGE_CHECK(is(moved, 40, 30, 0, 0, 255, 255, 0) && is(moved, 59, 49, 0, 0, 255, 255, 0) && empty(moved, 39, 40) && empty(moved, 60, 40));
    // the subregion cuts it
    const a::Image cut = render(src + filtered("<feImage href=\"#src\" x=\"40\" y=\"0\" width=\"100\" height=\"100\"/>", kSquare));
    JAGE_CHECK(is(cut, 40, 30, 0, 0, 255, 255, 0) && empty(cut, 39, 30) && is(cut, 49, 49, 0, 0, 255, 255, 0));
    // primitiveUnits objectBoundingBox: the element's user space is the unit square of the bounding box of the filtered element (20, 20, 40, 40)
    const a::Image bbox = render("<defs><rect id=\"u\" x=\"0.25\" y=\"0.25\" width=\"0.5\" height=\"0.5\" fill=\"#0f0\"/></defs>" + filtered("<feImage href=\"#u\"/>", "<rect x=\"20\" y=\"20\" width=\"40\" height=\"40\" fill=\"#f00\" filter=\"url(#f)\"/>", "primitiveUnits=\"objectBoundingBox\""));
    JAGE_CHECK(is(bbox, 30, 30, 0, 255, 0, 255, 0) && is(bbox, 49, 49, 0, 255, 0, 255, 0) && empty(bbox, 29, 30) && empty(bbox, 50, 50));
    // a reference to nothing, to the filtered element itself or a cycle through the filter: transparent black, nothing breaks
    JAGE_CHECK(empty(render(filtered("<feImage href=\"#nothing\"/>", kSquare)), 30, 30));
    JAGE_CHECK(empty(render("<defs><filter id=\"g\" filterUnits=\"userSpaceOnUse\" x=\"0\" y=\"0\" width=\"100\" height=\"100\"><feImage href=\"#loop\"/></filter></defs><rect id=\"loop\" width=\"50\" height=\"50\" fill=\"#f00\" filter=\"url(#g)\"/>"), 10, 10));
    JAGE_CHECK(render("<defs><rect id=\"a\" width=\"50\" height=\"50\" fill=\"#f00\" filter=\"url(#f)\"/><filter id=\"f\" filterUnits=\"userSpaceOnUse\" x=\"0\" y=\"0\" width=\"100\" height=\"100\"><feImage href=\"#a\"/></filter></defs><rect width=\"10\" height=\"10\" filter=\"url(#f)\"/>").width == 100);
}

JAGE_TEST(svg_filter, image_decodes_a_data_uri_and_fits_it_with_preserve_aspect_ratio) {
    // a 2 x 2 picture in the subregion (20, 20, 40, 40), bilinear with held edges: (29, 29) red, (50, 29) green
    const std::string uri = png_uri(2, 2, {255, 0, 0, 255, 0, 255, 0, 255, 0, 0, 255, 255, 255, 255, 255, 255});
    const std::string sub = " x=\"20\" y=\"20\" width=\"40\" height=\"40\"";
    const a::Image img = render(filtered("<feImage href=\"" + uri + "\"" + sub + "/>", kSquare));
    JAGE_CHECK(is(img, 29, 29, 255, 0, 0, 255) && is(img, 50, 29, 0, 255, 0, 255) && is(img, 29, 50, 0, 0, 255, 255) && is(img, 50, 50, 255, 255, 255, 255));
    JAGE_CHECK(empty(img, 19, 30) && empty(img, 60, 30) && empty(img, 30, 19) && empty(img, 30, 60));
    // between two pixel centres the colours interpolate: device pixel (39, 29) is at picture x = .975, .475 of the way from red to green
    JAGE_CHECK(is(img, 39, 29, 134, 121, 0, 255, 1));
    // xlink:href works, href wins over it; an href that is no picture (bad base64, wrong bytes, a file name) paints nothing
    JAGE_CHECK(is(render(filtered("<feImage xlink:href=\"" + uri + "\"" + sub + "/>", kSquare)), 29, 29, 255, 0, 0, 255));
    JAGE_CHECK(is(render(filtered("<feImage href=\"" + uri + "\" xlink:href=\"#nothing\"" + sub + "/>", kSquare)), 29, 29, 255, 0, 0, 255));
    JAGE_CHECK(empty(render(filtered("<feImage href=\"data:image/png;base64,AAAA\"" + sub + "/>", kSquare)), 29, 29));
    JAGE_CHECK(empty(render(filtered("<feImage href=\"data:image/png;base64,!!!!\"" + sub + "/>", kSquare)), 29, 29));
    JAGE_CHECK(empty(render(filtered("<feImage href=\"picture.png\"" + sub + "/>", kSquare)), 29, 29));
    // preserveAspectRatio as for `image`: meet fits 2 x 1 into 40 x 20 at y 30..50, slice 80 x 40, none stretches
    const std::string wide = png_uri(2, 1, {255, 0, 0, 255, 0, 255, 0, 255});
    const a::Image meet = render(filtered("<feImage href=\"" + wide + "\"" + sub + "/>", kSquare));
    JAGE_CHECK(is(meet, 25, 40, 255, 0, 0, 255) && is(meet, 55, 40, 0, 255, 0, 255) && empty(meet, 25, 25) && empty(meet, 25, 55));
    const a::Image top = render(filtered("<feImage href=\"" + wide + "\" preserveAspectRatio=\"xMinYMin meet\"" + sub + "/>", kSquare));
    JAGE_CHECK(is(top, 25, 25, 255, 0, 0, 255) && empty(top, 25, 45));
    const a::Image slice = render(filtered("<feImage href=\"" + wide + "\" preserveAspectRatio=\"xMidYMid slice\"" + sub + "/>", kSquare));
    JAGE_CHECK(is(slice, 20, 40, 252, 3, 0, 255) && is(slice, 59, 40, 3, 252, 0, 255) && is(slice, 20, 22, 252, 3, 0, 255) && empty(slice, 19, 40) && empty(slice, 60, 40));
    const a::Image none = render(filtered("<feImage href=\"" + wide + "\" preserveAspectRatio=\"none\"" + sub + "/>", kSquare));
    JAGE_CHECK(is(none, 25, 22, 255, 0, 0, 255) && is(none, 25, 57, 255, 0, 0, 255) && is(none, 55, 22, 0, 255, 0, 255));
    // the colour of the picture is not touched by color-interpolation-filters, and a half transparent pixel is composited as it is: (255, 0, 0, 128)
    const std::string half = png_uri(1, 1, {255, 0, 0, 128});
    JAGE_CHECK(is(render(filtered("<feImage href=\"" + half + "\"" + sub + "/>", kSquare, "")), 40, 40, 255, 0, 0, 128));
    JAGE_CHECK(is(render("<defs><filter id=\"f\" filterUnits=\"userSpaceOnUse\" x=\"0\" y=\"0\" width=\"100\" height=\"100\" color-interpolation-filters=\"linearRGB\"><feImage href=\"" + half + "\"" + sub + "/></filter></defs>" + kSquare), 40, 40, 255, 0, 0, 128));
}

JAGE_TEST(svg_filter, image_decodes_a_jpeg_and_refuses_what_is_too_big) {
    // a baseline JPEG from the texture tests (48 x 40) shown one to one: the pixels equal the decoder's output
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(jage::platform::read_file(jage::platform::join(fixtures_dir(), "baseline444.jpg"), bytes));
    a::Image ref;
    std::string error;
    JAGE_CHECK(a::decode_image(bytes, ref, error) && ref.width == 48 && ref.height == 40);
    const std::string jpg = "data:image/jpeg;base64," + base64(bytes);
    const a::Image img = render(filtered("<feImage href=\"" + jpg + "\" x=\"10\" y=\"10\" width=\"48\" height=\"40\"/>", kSquare));
    bool same = img.width == 100 && ref.pixels.size() == 48 * 40 * 4;
    for (std::uint32_t y = 0; y < 40 && same; ++y) for (std::uint32_t x = 0; x < 48 && same; ++x) {
        const std::uint8_t* want = ref.pixels.data() + (static_cast<std::size_t>(y) * 48 + x) * 4;
        same = is(img, 10 + x, 10 + y, want[0], want[1], want[2], 255, 1);
    }
    JAGE_CHECK(same);
    // a PNG header that claims 60000 x 60000 pixels is refused before anything is allocated
    std::vector<std::uint8_t> big = {137, 'P', 'N', 'G', 13, 10, 26, 10, 0, 0, 0, 13, 'I', 'H', 'D', 'R', 0, 0, 0xEA, 0x60, 0, 0, 0xEA, 0x60, 8, 6, 0, 0, 0};
    JAGE_CHECK(empty(render(filtered("<feImage href=\"data:image/png;base64," + base64(big) + "\"/>", kSquare)), 30, 30));
}

JAGE_TEST(svg_filter, image_survives_the_intermediate_round_trip) {
    const std::string uri = png_uri(1, 1, {0, 0, 255, 255});
    const a::VectorDocument doc = parse(svg_doc("<defs><rect id=\"src\" width=\"20\" height=\"20\" fill=\"#0f0\"/></defs>" + filtered("<feImage href=\"" + uri + "\" x=\"60\" y=\"60\" width=\"20\" height=\"20\"/><feImage href=\"#src\" x=\"0\" y=\"0\" width=\"20\" height=\"20\"/><feMerge><feMergeNode in=\"SourceGraphic\"/></feMerge>", kSquare)));
    a::VectorDocument back;
    JAGE_CHECK(a::deserialize_vector(a::serialize_vector(doc), back));
    JAGE_CHECK(back.filters.size() == 1 && back.filters[0].primitives.size() >= 2 && !back.filters[0].primitives[0].data.empty() && back.filters[0].primitives[1].content >= 0 && back.filters[0].primitives[1].content < static_cast<std::int32_t>(back.masks.size()));
    const a::Image before = a::rasterize_vector(doc, 100, 100), after = a::rasterize_vector(back, 100, 100);
    JAGE_CHECK(before.pixels == after.pixels);
    // the lighting primitives round-trip too
    const a::VectorDocument lighting = parse(svg_doc(filtered("<feDiffuseLighting in=\"SourceAlpha\"><feSpotLight x=\"1\" y=\"2\" z=\"3\" limitingConeAngle=\"20\"/></feDiffuseLighting>", kSquare)));
    a::VectorDocument lback;
    JAGE_CHECK(a::deserialize_vector(a::serialize_vector(lighting), lback) && a::rasterize_vector(lighting, 100, 100).pixels == a::rasterize_vector(lback, 100, 100).pixels);
}

// ---- the input subregion of feMorphology, the colour space of feDisplacementMap, percentages of a subregion, the temporaries of the blur

JAGE_TEST(svg_filter, displacement_map_keeps_the_colour_space_of_its_input) {
    // 9.11: color-interpolation-filters applies to in2 only; `in` and the result keep their space; scale 0 moves nothing
    const std::string grey = "<rect width=\"100\" height=\"100\" fill=\"#808080\" filter=\"url(#f)\"/>";
    const std::string def = "<defs><filter id=\"f\" filterUnits=\"userSpaceOnUse\" x=\"0\" y=\"0\" width=\"100\" height=\"100\"><feFlood flood-color=\"#808080\" result=\"map\" color-interpolation-filters=\"sRGB\"/><feDisplacementMap in=\"SourceGraphic\" in2=\"map\" scale=\"0\" color-interpolation-filters=\"linearRGB\"/></filter></defs>";
    JAGE_CHECK(is(render(def + grey), 50, 50, 128, 128, 128, 255, 0));
    // the map is read in the primitive's space: #808080 is .5016 in sRGB (shift 0) and .2158 in linearRGB (shift -28)
    const std::string stripes = "<rect width=\"50\" height=\"100\" fill=\"#f00\"/><rect x=\"50\" width=\"50\" height=\"100\" fill=\"#00f\"/>";
    auto displaced = [&](const char* space) {
        return render("<defs><filter id=\"f\" filterUnits=\"userSpaceOnUse\" x=\"0\" y=\"0\" width=\"100\" height=\"100\" color-interpolation-filters=\"sRGB\"><feFlood flood-color=\"#808080\" result=\"map\"/><feDisplacementMap in=\"SourceGraphic\" in2=\"map\" scale=\"100\" xChannelSelector=\"R\" yChannelSelector=\"G\" color-interpolation-filters=\"" + std::string(space) + "\"/></filter></defs><g filter=\"url(#f)\">" + stripes + "</g>");
    };
    const a::Image s = displaced("sRGB"), l = displaced("linearRGB");
    JAGE_CHECK(is(s, 49, 50, 255, 0, 0, 255) && is(s, 50, 50, 0, 0, 255, 255));    // not moved
    JAGE_CHECK(is(l, 77, 50, 255, 0, 0, 255) && is(l, 78, 50, 0, 0, 255, 255));    // the pixel at x takes the source at x - 28: the edge moves from 50 to 78
}

JAGE_TEST(svg_filter, the_temporaries_of_a_blur_are_charged_to_the_byte_budget) {
    // An 8192 x 4 strip: the least byte budget that still draws grows with sigma by 128 * 3 * 1874 = 719616 bytes
    auto strip = [](int sigma) {
        return parse("<svg xmlns=\"http://www.w3.org/2000/svg\" viewBox=\"0 0 8192 4\"><defs><filter id=\"f\" filterUnits=\"userSpaceOnUse\" x=\"0\" y=\"0\" width=\"8192\" height=\"4\" color-interpolation-filters=\"sRGB\"><feGaussianBlur stdDeviation=\"" + std::to_string(sigma) + " 0\"/></filter></defs><rect width=\"8192\" height=\"4\" fill=\"#000\" filter=\"url(#f)\"/></svg>");
    };
    auto smallest = [&](const a::VectorDocument& doc) {
        std::uint64_t lo = 0, hi = std::uint64_t{1} << 30;
        while (lo + 1 < hi) {
            const std::uint64_t mid = lo + (hi - lo) / 2;
            const a::Image img = a::svgx::rasterize_vector_limited(doc, 8192, 4, std::uint64_t{1} << 40, mid);
            if (px(img, 4000, 2)[3] > 0) hi = mid; else lo = mid;
        }
        return hi;
    };
    const std::uint64_t small = smallest(strip(3)), big = smallest(strip(1000));
    JAGE_CHECK(big > small && big - small >= 700000);
}
