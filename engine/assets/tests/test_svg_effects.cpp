#include <cmath>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <vector>

#include "jage/assets/vector.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/test/test.hpp"
#include "../src/vector/svg_internal.hpp"

// The JAGEVEC5 intermediate (stroke, clip paths, masks, filters, layers), hostile-document bounds and an exported icon.

namespace a = jage::assets;
namespace p = jage::platform;

namespace {

std::string svg_doc(const std::string& body, const std::string& root_attrs = "") {
    return "<svg xmlns=\"http://www.w3.org/2000/svg\" xmlns:xlink=\"http://www.w3.org/1999/xlink\" viewBox=\"0 0 100 100\" " + root_attrs + ">" + body + "</svg>";
}
a::VectorDocument parse(const std::string& text) {
    a::VectorDocument doc;
    std::string error;
    if (!a::parse_svg(text, doc, error)) doc = a::VectorDocument{};
    return doc;
}
const std::uint8_t* px(const a::Image& img, std::uint32_t x, std::uint32_t y) { return img.pixels.data() + (static_cast<std::size_t>(y) * img.width + x) * 4; }
bool load(const std::string& text, a::VectorDocument& out) { return a::deserialize_vector(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(text.data()), text.size()), out); }
bool loads(const a::VectorDocument& doc) {
    const std::vector<std::uint8_t> bytes = a::serialize_vector(doc);
    a::VectorDocument out;
    return a::deserialize_vector(bytes, out);
}
std::string fixtures_dir() { std::string d; if (p::get_env("JAGE_ASSETS_FIXTURES", d)) return d; return p::normalize(p::join(p::executable_directory(), "../../../engine/assets/tests/fixtures")); }

// Every table the format has: dashed stroke, nested clip paths, a mask, a filter chain and a clipped pattern.
const std::string kEverything =
    "<defs><clipPath id=\"c\" clip-path=\"url(#d)\"><rect width=\"80\" height=\"80\"/></clipPath><clipPath id=\"d\"><rect width=\"90\" height=\"90\"/></clipPath>"
    "<mask id=\"m\" maskUnits=\"userSpaceOnUse\" x=\"0\" y=\"0\" width=\"100\" height=\"100\"><rect width=\"50\" height=\"100\" fill=\"#fff\"/></mask>"
    "<filter id=\"f\" filterUnits=\"userSpaceOnUse\" x=\"0\" y=\"0\" width=\"100\" height=\"100\"><feGaussianBlur stdDeviation=\"1\"/><feOffset dx=\"5\"/></filter>"
    "<pattern id=\"p\" patternUnits=\"userSpaceOnUse\" width=\"10\" height=\"10\"><rect width=\"10\" height=\"10\" fill=\"#0f0\" clip-path=\"url(#d)\"/></pattern></defs>"
    "<g mask=\"url(#m)\" filter=\"url(#f) blur(1px)\" clip-path=\"url(#c)\"><path d=\"M10 10 H50 V40\" stroke=\"#000\" stroke-width=\"4\" stroke-dasharray=\"4 2\" stroke-dashoffset=\"1\" stroke-linecap=\"round\" stroke-linejoin=\"bevel\" stroke-miterlimit=\"2\" fill=\"none\"/></g>"
    "<rect x=\"60\" y=\"60\" width=\"30\" height=\"30\" fill=\"url(#p)\"/>";

}  // namespace

JAGE_TEST(svg_effects, the_intermediate_round_trips_and_is_version_five) {
    const a::VectorDocument doc = parse(svg_doc(kEverything));
    JAGE_CHECK(doc.clip_paths.size() == 3 && doc.masks.size() == 1 && doc.filters.size() == 2 && doc.layers.size() == 2 && doc.patterns.size() == 1 && doc.paths.size() == 2);
    JAGE_CHECK(doc.paths[0].cap == a::VecCap::Round && doc.paths[0].join == a::VecJoin::Bevel && doc.paths[0].miter_limit == 2.0f && doc.paths[0].dashes.size() == 2 && doc.paths[0].dashes[0] == 4.0f && doc.paths[0].dash_offset == 1.0f);
    // two filters make two layers over the same path, the first filter in the innermost one; the clip, mask and opacity sit on the outer one
    JAGE_CHECK(doc.layers[0].first == 0 && doc.layers[0].count == 1 && doc.layers[1].first == 0 && doc.layers[1].count == 1 && doc.layers[0].filter == 1 && doc.layers[0].mask == 0 && doc.layers[0].clip_paths.size() == 1 && doc.layers[1].filter == 0 && doc.layers[1].mask == -1 && doc.layers[1].clip_paths.empty());
    const std::vector<std::uint8_t> bytes = a::serialize_vector(doc);
    JAGE_CHECK(bytes.size() > 8 && std::memcmp(bytes.data(), "JAGEVEC5", 8) == 0);
    a::VectorDocument back;
    JAGE_CHECK(a::deserialize_vector(bytes, back));
    JAGE_CHECK(back.clip_paths.size() == doc.clip_paths.size() && back.masks.size() == 1 && back.filters.size() == 2 && back.layers.size() == 2 && back.paths.size() == 2 && back.patterns.size() == 1);
    JAGE_CHECK(back.paths[0].cap == a::VecCap::Round && back.paths[0].join == a::VecJoin::Bevel && back.paths[0].miter_limit == 2.0f && back.paths[0].dashes == doc.paths[0].dashes && back.paths[0].dash_offset == 1.0f && back.paths[0].clip_paths == doc.paths[0].clip_paths);
    JAGE_CHECK(back.filters[0].primitives.size() == 2 && back.filters[0].primitives[0].op == a::VecFilterOp::Blur && back.filters[0].primitives[0].v == doc.filters[0].primitives[0].v && back.filters[0].primitives[1].op == a::VecFilterOp::Offset && back.filters[0].width == 100.0f);
    JAGE_CHECK(back.layers[0].filter == 1 && back.layers[0].mask == 0 && back.layers[0].clip_paths == doc.layers[0].clip_paths && back.masks[0].paths.size() == 1);
    JAGE_CHECK(back.clip_paths[1].clip_paths.size() == 1 && back.clip_paths[1].clip_paths[0] == 0);  // the clipPath refined by another
    // identical pixels after the round trip, and a second serialisation byte for byte the same
    JAGE_CHECK(a::rasterize_vector(doc, 100, 100).pixels == a::rasterize_vector(back, 100, 100).pixels && a::serialize_vector(back) == bytes);
    bool painted = false;
    const a::Image img = a::rasterize_vector(doc, 100, 100);
    for (std::uint32_t i = 3; i < img.pixels.size(); i += 4) if (img.pixels[i] != 0) painted = true;
    JAGE_CHECK(painted);
}

JAGE_TEST(svg_effects, a_stored_stroke_keeps_its_caps_and_one_from_svg_has_butt_caps) {
    const std::string text = "JAGEVEC5{\"width\":20,\"height\":20,\"gradients\":[],\"clips\":[],\"clip_paths\":[],\"patterns\":[],\"filters\":[],\"masks\":[],\"layers\":[],\"paths\":["
                           "{\"fill\":0,\"stroke\":255,\"stroke_width\":6,\"even_odd\":false,\"opacity\":1,\"fill_gradient\":-1,\"stroke_gradient\":-1,\"fill_gradient_opacity\":1,\"stroke_gradient_opacity\":1,\"fill_pattern\":-1,\"stroke_pattern\":-1,\"clip\":-1,\"cap\":1,\"join\":2,\"miter_limit\":4,\"dash_offset\":0,\"dashes\":[],\"clip_paths\":[],"
                           "\"contours\":[{\"closed\":false,\"start\":[5,10],\"kinds\":\"L\",\"points\":[15,10]}]}]}";
    a::VectorDocument d4;
    JAGE_CHECK(load(text, d4) && d4.paths.size() == 1 && d4.paths[0].cap == a::VecCap::Round && d4.paths[0].join == a::VecJoin::Round && d4.layers.empty() && d4.clip_paths.empty());
    const a::Image img = a::rasterize_vector(d4, 20, 20);
    JAGE_CHECK(px(img, 3, 10)[3] == 255 && px(img, 16, 10)[3] == 255 && px(img, 2, 10)[3] > 100 && px(img, 1, 10)[3] == 0 && px(img, 3, 7)[3] < 255 && px(img, 3, 7)[3] > 0);  // the round cap reaches 3 units past the end point and is round
    // the same path read from SVG has butt caps unless it asks for others
    const a::Image butt = a::rasterize_vector(parse("<svg xmlns=\"http://www.w3.org/2000/svg\" viewBox=\"0 0 20 20\"><path d=\"M5 10 H15\" stroke=\"#000\" stroke-width=\"6\" fill=\"none\"/></svg>"), 20, 20);
    JAGE_CHECK(px(butt, 3, 10)[3] == 0 && px(butt, 5, 10)[3] == 255 && px(butt, 14, 10)[3] == 255 && px(butt, 15, 10)[3] == 0);
    const std::vector<std::uint8_t> again = a::serialize_vector(d4);
    a::VectorDocument d5;
    JAGE_CHECK(std::memcmp(again.data(), "JAGEVEC5", 8) == 0 && a::deserialize_vector(again, d5) && d5.paths[0].cap == a::VecCap::Round && a::rasterize_vector(d5, 20, 20).pixels == img.pixels);
    // JAGEVEC5 must have its tables
    JAGE_CHECK(!load("JAGEVEC5{\"width\":1,\"height\":1,\"gradients\":[],\"clips\":[],\"patterns\":[],\"paths\":[]}", d5));
}

JAGE_TEST(svg_effects, the_reader_rejects_what_it_never_writes) {
    const a::VectorDocument good = parse(svg_doc(kEverything));
    JAGE_CHECK(loads(good));
    auto rejects = [&](auto&& mutate) { a::VectorDocument d = good; mutate(d); return !loads(d); };
    // stroke shape
    JAGE_CHECK(rejects([](a::VectorDocument& d) { d.paths[0].cap = static_cast<a::VecCap>(7); }));
    JAGE_CHECK(rejects([](a::VectorDocument& d) { d.paths[0].join = static_cast<a::VecJoin>(9); }));
    JAGE_CHECK(rejects([](a::VectorDocument& d) { d.paths[0].miter_limit = -1; }));
    JAGE_CHECK(rejects([](a::VectorDocument& d) { d.paths[0].dashes = {4, 2, 1}; }));
    JAGE_CHECK(rejects([](a::VectorDocument& d) { d.paths[0].dashes = {4, -2}; }));
    JAGE_CHECK(rejects([](a::VectorDocument& d) { d.paths[0].dashes.assign(300, 1.0f); }));
    JAGE_CHECK(!rejects([](a::VectorDocument& d) { d.paths[0].dashes.clear(); }) && !rejects([](a::VectorDocument& d) { d.paths[0].dashes = {0, 0}; }));
    // clip paths: indices inside the table, earlier than the user, chains of bounded depth
    JAGE_CHECK(rejects([](a::VectorDocument& d) { d.paths[0].clip_paths = {99}; }));
    JAGE_CHECK(rejects([](a::VectorDocument& d) { d.paths[0].clip_paths = {-1}; }));
    JAGE_CHECK(rejects([](a::VectorDocument& d) { d.clip_paths[1].clip_paths = {1}; }));      // itself
    JAGE_CHECK(rejects([](a::VectorDocument& d) { d.clip_paths[0].clip_paths = {1}; }));      // a following one
    JAGE_CHECK(rejects([](a::VectorDocument& d) { d.clip_paths[0].shapes[0].clip_paths = {2}; }));
    JAGE_CHECK(rejects([](a::VectorDocument& d) { d.clip_paths[0].shapes[0].fill_pattern = 0; }));  // paint of a clip shape
    JAGE_CHECK(rejects([](a::VectorDocument& d) {
        for (std::int32_t i = 0; i < 70; ++i) { a::VecClipPath cp; if (i > 0) cp.clip_paths = {static_cast<std::int32_t>(d.clip_paths.size()) - 1}; cp.shapes = d.clip_paths[0].shapes; d.clip_paths.push_back(cp); }
    }));  // a chain of 70
    JAGE_CHECK(!rejects([](a::VectorDocument& d) {
        for (std::int32_t i = 0; i < 40; ++i) { a::VecClipPath cp; if (i > 0) cp.clip_paths = {static_cast<std::int32_t>(d.clip_paths.size()) - 1}; cp.shapes = d.clip_paths[0].shapes; d.clip_paths.push_back(cp); }
    }));  // a chain of 40 is fine
    // layers: ranges that nest, inside the path list, with real tables
    JAGE_CHECK(rejects([](a::VectorDocument& d) { d.layers[0].count = 0; }));
    JAGE_CHECK(rejects([](a::VectorDocument& d) { d.layers[0].count = 9; }));
    JAGE_CHECK(rejects([](a::VectorDocument& d) { d.layers[0].first = 5; }));
    JAGE_CHECK(rejects([](a::VectorDocument& d) { d.layers[0].opacity = 2; }));
    JAGE_CHECK(rejects([](a::VectorDocument& d) { d.layers[0].filter = 9; }));
    JAGE_CHECK(rejects([](a::VectorDocument& d) { d.layers[0].mask = 9; }));
    JAGE_CHECK(rejects([](a::VectorDocument& d) { d.layers[0].clip_paths = {9}; }));
    JAGE_CHECK(rejects([](a::VectorDocument& d) { d.layers.clear(); a::VecLayer l1, l2; l1.first = 1; l1.count = 1; l2.first = 0; l2.count = 1; d.layers.push_back(l1); d.layers.push_back(l2); }));  // out of order
    JAGE_CHECK(rejects([](a::VectorDocument& d) {
        const a::VecPath one = d.paths[0];
        d.paths.push_back(one); d.paths.push_back(one);
        d.layers.clear();
        a::VecLayer x; x.first = 0; x.count = 2; d.layers.push_back(x);
        a::VecLayer y; y.first = 1; y.count = 2; d.layers.push_back(y);  // starts inside the first and ends outside it
    }));
    JAGE_CHECK(!rejects([](a::VectorDocument& d) {
        const a::VecPath one = d.paths[0];
        d.paths.push_back(one); d.paths.push_back(one);
        d.layers.clear();
        a::VecLayer x; x.first = 0; x.count = 3; d.layers.push_back(x);
        a::VecLayer y; y.first = 1; y.count = 2; d.layers.push_back(y);
        a::VecLayer z; z.first = 1; z.count = 1; d.layers.push_back(z);
    }));
    JAGE_CHECK(rejects([](a::VectorDocument& d) {  // 70 nested layers
        d.layers.clear();
        const a::VecPath one = d.paths[0];
        d.paths.assign(70, one);
        for (std::uint32_t i = 0; i < 70; ++i) { a::VecLayer l; l.first = i; l.count = 70 - i; d.layers.push_back(l); }
    }));
    JAGE_CHECK(!rejects([](a::VectorDocument& d) {  // 40 are fine
        d.layers.clear();
        const a::VecPath one = d.paths[0];
        d.paths.assign(40, one);
        for (std::uint32_t i = 0; i < 40; ++i) { a::VecLayer l; l.first = i; l.count = 40 - i; d.layers.push_back(l); }
    }));
    // masks: their layers refer to earlier masks only, and the chain is short
    JAGE_CHECK(rejects([](a::VectorDocument& d) { a::VecLayer l; l.first = 0; l.count = 1; l.mask = 0; d.masks[0].layers.push_back(l); }));  // the mask uses itself
    JAGE_CHECK(rejects([](a::VectorDocument& d) {
        for (int i = 0; i < 20; ++i) { a::VecMask m = d.masks[0]; a::VecLayer l; l.first = 0; l.count = 1; l.mask = static_cast<std::int32_t>(d.masks.size()) - 1; m.layers.push_back(l); d.masks.push_back(m); }
    }));  // a chain of 20 masks
    JAGE_CHECK(!rejects([](a::VectorDocument& d) {
        for (int i = 0; i < 10; ++i) { a::VecMask m = d.masks[0]; a::VecLayer l; l.first = 0; l.count = 1; l.mask = static_cast<std::int32_t>(d.masks.size()) - 1; m.layers.push_back(l); d.masks.push_back(m); }
    }));
    JAGE_CHECK(rejects([](a::VectorDocument& d) { d.masks[0].paths[0].clip_paths = {50}; }));
    // filters: operation, inputs from earlier primitives, the parameters the operation reads
    auto prim = [](a::VectorDocument& d, std::size_t k) -> a::VecFilterPrimitive& { return d.filters[0].primitives[k]; };
    JAGE_CHECK(rejects([&](a::VectorDocument& d) { prim(d, 0).op = static_cast<a::VecFilterOp>(99); }));
    JAGE_CHECK(rejects([&](a::VectorDocument& d) { prim(d, 1).inputs = {1}; }));       // itself
    JAGE_CHECK(rejects([&](a::VectorDocument& d) { prim(d, 0).inputs = {0}; }));
    JAGE_CHECK(rejects([&](a::VectorDocument& d) { prim(d, 1).inputs = {-4}; }));
    JAGE_CHECK(!rejects([&](a::VectorDocument& d) { prim(d, 1).inputs = {0}; }) && !rejects([&](a::VectorDocument& d) { prim(d, 1).inputs = {-3}; }) && !rejects([&](a::VectorDocument& d) { prim(d, 1).inputs = {-2}; }));
    JAGE_CHECK(rejects([&](a::VectorDocument& d) { prim(d, 0).v = {1}; }));            // a blur reads two numbers
    JAGE_CHECK(rejects([&](a::VectorDocument& d) { prim(d, 0).inputs.clear(); }));
    JAGE_CHECK(rejects([&](a::VectorDocument& d) { prim(d, 0).mode = 5; }));
    JAGE_CHECK(rejects([&](a::VectorDocument& d) { prim(d, 0).set = 99; }));
    JAGE_CHECK(rejects([&](a::VectorDocument& d) { d.filters[0].primitives.clear(); }));
    JAGE_CHECK(rejects([&](a::VectorDocument& d) { const a::VecFilterPrimitive one = prim(d, 1); d.filters[0].primitives.assign(65, one); }));
    JAGE_CHECK(rejects([&](a::VectorDocument& d) { a::VecFilterPrimitive m; m.op = a::VecFilterOp::Merge; d.filters[0].primitives.push_back(m); }));  // a merge without nodes
    JAGE_CHECK(rejects([&](a::VectorDocument& d) { a::VecFilterPrimitive m; m.op = a::VecFilterOp::ColorMatrix; m.inputs = {0}; m.v.assign(19, 0.0f); d.filters[0].primitives.push_back(m); }));
    JAGE_CHECK(!rejects([&](a::VectorDocument& d) { a::VecFilterPrimitive m; m.op = a::VecFilterOp::ColorMatrix; m.inputs = {0}; m.v.assign(20, 0.0f); d.filters[0].primitives.push_back(m); }));
    JAGE_CHECK(rejects([&](a::VectorDocument& d) { a::VecFilterPrimitive m; m.op = a::VecFilterOp::ConvolveMatrix; m.inputs = {0}; m.v = {40, 40, 1, 0, 0, 0, 0}; d.filters[0].primitives.push_back(m); }));
    JAGE_CHECK(rejects([&](a::VectorDocument& d) { a::VecFilterPrimitive m; m.op = a::VecFilterOp::ConvolveMatrix; m.inputs = {0}; m.v = {3, 3, 1, 0, 5, 0, 0, 1, 1, 1, 1, 1, 1, 1, 1, 1}; d.filters[0].primitives.push_back(m); }));  // target outside the kernel
    JAGE_CHECK(rejects([&](a::VectorDocument& d) { a::VecFilterPrimitive m; m.op = a::VecFilterOp::ComponentTransfer; m.inputs = {0}; m.v = {1, 3, 0, 1}; d.filters[0].primitives.push_back(m); }));  // a table that is cut short
    JAGE_CHECK(!rejects([&](a::VectorDocument& d) { a::VecFilterPrimitive m; m.op = a::VecFilterOp::ComponentTransfer; m.inputs = {0}; m.v = {0, 0, 0, 0, 0, 0, 0, 0}; d.filters[0].primitives.push_back(m); }));
    // lighting: one light of the declared type with its numbers, a non-negative constant, an exponent of 1 to 128
    auto lighting = [&](std::vector<float> v) { return [&, v](a::VectorDocument& d) { a::VecFilterPrimitive m; m.op = a::VecFilterOp::DiffuseLighting; m.inputs = {0}; m.v = v; m.rgba = 0xFFFFFFFFu; d.filters[0].primitives.push_back(m); }; };
    JAGE_CHECK(!rejects(lighting({1, 1, 1, 0, 0, 0, 10, 20})) && !rejects(lighting({1, 1, 1, 0, 0, 1, 1, 2, 3})) && !rejects(lighting({1, 1, 1, 0, 0, 2, 1, 2, 3, 4, 5, 6, 1, -1})));
    JAGE_CHECK(rejects(lighting({1, 1, 1, 0, 0, 0, 10})) && rejects(lighting({1, 1, 1, 0, 0, 1, 1, 2})) && rejects(lighting({1, 1, 1, 0, 0, 3, 1, 2, 3})) && rejects(lighting({1, 1, 1, 0, 0})));
    JAGE_CHECK(rejects(lighting({1, -1, 1, 0, 0, 0, 10, 20})) && rejects(lighting({1, 1, 0, 0, 0, 0, 10, 20})) && rejects(lighting({1, 1, 200, 0, 0, 0, 10, 20})) && rejects(lighting({1, 1, 1, -1, 0, 0, 10, 20})));
    // feImage: the content is an entry of the masks table, the bytes and the content exclude each other, the alignment is one of the 19
    auto image = [&](std::int32_t content, std::vector<std::uint8_t> data, std::int32_t mode) { return [&, content, data, mode](a::VectorDocument& d) { a::VecFilterPrimitive m; m.op = a::VecFilterOp::Image; m.content = content; m.data = data; m.mode = mode; d.filters[0].primitives.push_back(m); }; };
    JAGE_CHECK(!rejects(image(-1, {}, 4)) && !rejects(image(0, {}, 18)) && !rejects(image(-1, {1, 2, 3}, 9)));
    JAGE_CHECK(rejects(image(5, {}, 4)) && rejects(image(-2, {}, 4)) && rejects(image(0, {1}, 4)) && rejects(image(-1, {}, 19)) && rejects(image(-1, {}, -1)));
    JAGE_CHECK(rejects([&](a::VectorDocument& d) { a::VecFilterPrimitive m; m.op = a::VecFilterOp::Image; m.inputs = {0}; d.filters[0].primitives.push_back(m); }));  // an image reads no input
    // text-level damage: a table that is not an array, a missing key, a wrong type
    const std::vector<std::uint8_t> bytes = a::serialize_vector(good);
    const std::string text(bytes.begin(), bytes.end());
    a::VectorDocument scratch;
    for (const char* key : {"\"clip_paths\"", "\"masks\"", "\"filters\"", "\"layers\"", "\"miter_limit\"", "\"dash_offset\"", "\"primitives\"", "\"inputs\"", "\"content\"", "\"data\"", "\"linear_rgb\"", "\"first\"", "\"opacity\""}) {
        std::string broken = text;
        std::size_t at = broken.find(key);
        JAGE_CHECK(at != std::string::npos);
        if (at != std::string::npos) broken.replace(at, std::strlen(key), "\"zz\"");
        JAGE_CHECK(!load(broken, scratch));
    }
}

JAGE_TEST(svg_effects, hostile_documents_stay_bounded) {
    // a blur of a billion units, a morphology radius of a billion, a million octaves of noise: capped, finishes at once
    const std::string big = "<defs><filter id=\"f\" filterUnits=\"userSpaceOnUse\" x=\"-1e9\" y=\"-1e9\" width=\"2e9\" height=\"2e9\"><feGaussianBlur stdDeviation=\"1e9\"/><feMorphology operator=\"dilate\" radius=\"1e9\"/><feTurbulence baseFrequency=\"0.1\" numOctaves=\"1000000\"/>"
                            "<feConvolveMatrix order=\"100\" kernelMatrix=\"1\"/><feOffset dx=\"1e30\" dy=\"-1e30\"/></filter></defs><rect width=\"100\" height=\"100\" fill=\"#f00\" filter=\"url(#f)\"/>";
    const a::Image img = a::rasterize_vector(parse(svg_doc(big)), 32, 32);
    JAGE_CHECK(img.width == 32);
    // the blur alone, at a size where it matters: sigma 1e9 is capped, the work is the same as for sigma 1024
    const a::Image blur = a::rasterize_vector(parse(svg_doc("<defs><filter id=\"f\" filterUnits=\"userSpaceOnUse\" x=\"0\" y=\"0\" width=\"100\" height=\"100\"><feGaussianBlur stdDeviation=\"1e9\"/></filter></defs><rect width=\"100\" height=\"100\" fill=\"#f00\" filter=\"url(#f)\"/>")), 32, 32);
    JAGE_CHECK(blur.width == 32 && px(blur, 16, 16)[3] < 10);  // spread so thin over the 32 pixels that almost nothing is left (the cap is 1024 pixels)
    // the caps, counted: the work every primitive charges for a 32 x 32 canvas and a 100 x 100 filter region
    auto filter_work = [&](const std::string& primitive) {
        a::svgx::RasterStats st;
        (void)a::svgx::rasterize_vector_limited(parse(svg_doc("<defs><filter id=\"f\" filterUnits=\"userSpaceOnUse\" x=\"0\" y=\"0\" width=\"100\" height=\"100\">" + primitive + "</filter></defs><rect width=\"100\" height=\"100\" fill=\"#f00\" filter=\"url(#f)\"/>")), 32, 32, std::uint64_t{1} << 40, std::uint64_t{1} << 32, &st);
        return st.filter_work;
    };
    constexpr std::uint64_t kPx = 32 * 32;  // the pixels of the filter region; a primitive charges kPx * units + 1
    JAGE_CHECK(filter_work("<feGaussianBlur stdDeviation=\"1e9\"/>") == kPx * 136 + 1);   // 64 taps at most: 2 * 64 + 8
    JAGE_CHECK(filter_work("<feGaussianBlur stdDeviation=\"1024\"/>") == kPx * 136 + 1);  // the same as for 1e9
    JAGE_CHECK(filter_work("<feGaussianBlur stdDeviation=\"0\"/>") == kPx * 14 + 1);      // 3 taps
    JAGE_CHECK(filter_work("<feMorphology operator=\"dilate\" radius=\"1e9\"/>") == kPx * 1028 + 1);  // radius 256 at most: 2 * 256 + 2 * 256 + 4
    JAGE_CHECK(filter_work("<feMorphology operator=\"dilate\" radius=\"800\"/>") == kPx * 1028 + 1);
    JAGE_CHECK(filter_work("<feTurbulence baseFrequency=\"0.1\" numOctaves=\"1000000\"/>") == kPx * 1442 + 1);  // 16 octaves at most: 16 * 90 + 2
    JAGE_CHECK(filter_work("<feTurbulence baseFrequency=\"0.1\" numOctaves=\"16\"/>") == kPx * 1442 + 1);
    std::string kernel32, kernel33;
    for (int i = 0; i < 32 * 32; ++i) kernel32 += "1 ";
    for (int i = 0; i < 33 * 33; ++i) kernel33 += "1 ";
    JAGE_CHECK(filter_work("<feConvolveMatrix order=\"32\" kernelMatrix=\"" + kernel32 + "\"/>") == kPx * 2052 + 1);  // order 32 at most: 32 * 32 * 2 + 4
    JAGE_CHECK(filter_work("<feConvolveMatrix order=\"33\" kernelMatrix=\"" + kernel33 + "\"/>") == kPx * 1 + 1);       // beyond it the primitive is a transparent flood
    JAGE_CHECK(filter_work("<feConvolveMatrix order=\"100\" kernelMatrix=\"1\"/>") == kPx * 1 + 1);
    JAGE_CHECK(filter_work("<feConvolveMatrix order=\"3\" kernelMatrix=\"1 0 0 0 1 0 0 0 1\"/>") == kPx * 22 + 1);
    JAGE_CHECK(filter_work("<feOffset dx=\"1e30\" dy=\"-1e30\"/>") == kPx * 2 + 1);
    // a region the size of a billion pixels is clipped to the canvas, not allocated
    JAGE_CHECK(parse(svg_doc(big)).filters.size() == 1);
    // a 3 KB document that instantiates a filtered group 2^12 times: the work budget ends it, quickly
    std::string bomb = "<defs><filter id=\"f\" filterUnits=\"userSpaceOnUse\" x=\"0\" y=\"0\" width=\"100\" height=\"100\"><feGaussianBlur stdDeviation=\"4\"/><feOffset dx=\"1\"/></filter><g id=\"g0\" filter=\"url(#f)\"><rect width=\"60\" height=\"60\" fill=\"#f00\"/></g>";
    for (int i = 1; i <= 12; ++i) bomb += "<g id=\"g" + std::to_string(i) + "\"><use href=\"#g" + std::to_string(i - 1) + "\"/><use href=\"#g" + std::to_string(i - 1) + "\"/></g>";
    bomb += "</defs><use href=\"#g12\"/>";
    JAGE_CHECK(bomb.size() < 3000);
    const a::VectorDocument bomb_doc = parse(svg_doc(bomb));
    JAGE_CHECK(bomb_doc.layers.size() == 4096 && bomb_doc.filters.size() == 4096);
    a::svgx::RasterStats limited_stats;
    const a::Image limited = a::svgx::rasterize_vector_limited(bomb_doc, 32, 32, std::uint64_t{5} << 18, std::uint64_t{64} << 20, &limited_stats);  // 1.25M units of work: about 200 layers of this size
    JAGE_CHECK(limited.width == 32 && px(limited, 7, 7)[3] > 0);                                                                        // the first layers were drawn
    // the budget ends the run by count: all 1.25 Mi units are spent, and the filter primitives of the layers that fit charged exactly this
    JAGE_CHECK(limited_stats.work == (std::uint64_t{5} << 18) && limited_stats.filter_work == 1075270);
    // with no budget nothing is drawn and nothing breaks
    const a::Image none = a::svgx::rasterize_vector_limited(bomb_doc, 32, 32, 0, 0);
    bool any = false;
    for (std::uint32_t i = 3; i < none.pixels.size(); i += 4) if (none.pixels[i] != 0) any = true;
    JAGE_CHECK(!any);
    // a byte budget below the size of one layer: the layer is skipped
    const a::Image bytes = a::svgx::rasterize_vector_limited(bomb_doc, 32, 32, std::uint64_t{1} << 40, 1000);
    any = false;
    for (std::uint32_t i = 3; i < bytes.pixels.size(); i += 4) if (bytes.pixels[i] != 0) any = true;
    JAGE_CHECK(!any);
    // masks and clips nested without end: each is a bounded recursion
    std::string deep = "<defs>";
    for (int i = 0; i < 60; ++i) deep += "<mask id=\"m" + std::to_string(i) + "\" maskUnits=\"userSpaceOnUse\" x=\"0\" y=\"0\" width=\"100\" height=\"100\"><rect width=\"100\" height=\"100\" fill=\"#fff\"" + (i > 0 ? " mask=\"url(#m" + std::to_string(i - 1) + ")\"" : "") + "/></mask>";
    deep += "</defs><rect width=\"100\" height=\"100\" fill=\"#f00\" mask=\"url(#m59)\"/>";
    const a::VectorDocument deep_doc = parse(svg_doc(deep));
    JAGE_CHECK(deep_doc.masks.size() <= 17);                                                       // the 16 deep builds end the chain
    JAGE_CHECK(loads(deep_doc));                                                                    // and whatever it wrote the reader accepts
    (void)a::rasterize_vector(deep_doc, 100, 100);
    // elements with effects nested inside one another: the 33rd level is not drawn
    std::string nest = "<defs><clipPath id=\"c\"><rect width=\"100\" height=\"100\"/></clipPath></defs>";
    for (int i = 0; i < 40; ++i) nest += "<g clip-path=\"url(#c)\">";
    nest += "<rect width=\"100\" height=\"100\" fill=\"#f00\" clip-path=\"url(#c)\"/>";
    for (int i = 0; i < 40; ++i) nest += "</g>";
    const a::Image nested = a::rasterize_vector(parse(svg_doc(nest)), 100, 100);
    JAGE_CHECK(px(nested, 50, 50)[3] == 0);
    std::string fine = "<defs><clipPath id=\"c\"><rect width=\"100\" height=\"100\"/></clipPath></defs>";
    for (int i = 0; i < 20; ++i) fine += "<g clip-path=\"url(#c)\">";
    fine += "<rect width=\"100\" height=\"100\" fill=\"#f00\"/>";
    for (int i = 0; i < 20; ++i) fine += "</g>";
    JAGE_CHECK(px(a::rasterize_vector(parse(svg_doc(fine)), 100, 100), 50, 50)[3] == 255);
    // a hostile stroke: a huge width, a tiny dash, a million-segment polyline's worth of joins from a few bytes
    const a::Image stroke = a::rasterize_vector(parse(svg_doc("<path d=\"M0 0 L100 100 L0 100 L100 0\" fill=\"none\" stroke=\"#000\" stroke-width=\"1e9\" stroke-linejoin=\"round\" stroke-linecap=\"round\"/>"
                                                             "<path d=\"M0 50 H100\" fill=\"none\" stroke=\"#000\" stroke-width=\"4\" stroke-dasharray=\"1e-9 1e-9\" stroke-linecap=\"round\"/>"
                                                             "<path d=\"M0 60 H100\" fill=\"none\" stroke=\"#000\" stroke-width=\"4\" stroke-dasharray=\"0.0001\"/>"
                                                             "<circle cx=\"50\" cy=\"50\" r=\"1e7\" fill=\"none\" stroke=\"#000\" stroke-width=\"1e7\" stroke-dasharray=\"3 3\"/>")), 128, 128);
    JAGE_CHECK(stroke.width == 128);
    const a::Image infinite = a::rasterize_vector(parse(svg_doc("<path d=\"M0 0 L1e999 5\" stroke=\"#000\" stroke-width=\"4\" stroke-dasharray=\"2 2\" fill=\"none\"/><path d=\"M10 10 H50\" stroke=\"#000\" stroke-width=\"1e999\" fill=\"none\"/><path d=\"M10 30 H50\" stroke=\"#000\" stroke-width=\"4\" stroke-miterlimit=\"1e999\" stroke-dashoffset=\"1e999\" stroke-dasharray=\"4 4\" fill=\"none\"/>")), 64, 64);
    JAGE_CHECK(infinite.width == 64);
    // hostile CSS: a thousand selectors with :has() on a deep tree, a media list of thousands of queries
    std::string css = "<style>";
    for (int i = 0; i < 300; ++i) css += "g:has(g:has(g:has(rect))){fill:#0f0}";
    css += "@media ";
    for (int i = 0; i < 3000; ++i) css += "(min-width: 99999px),";
    css += "(min-width: 1px) { rect { fill: #00f } }</style>";
    std::string tree;
    for (int i = 0; i < 100; ++i) tree += "<g>";
    tree += "<rect width=\"1\" height=\"1\"/>";
    for (int i = 0; i < 100; ++i) tree += "</g>";
    const a::VectorDocument css_doc = parse(svg_doc(css + tree));
    JAGE_CHECK(css_doc.paths.size() == 1);
}

JAGE_TEST(svg_effects, clip_paths_are_built_once_and_their_work_is_bounded) {
    // 65535 instances of a rectangle clipped by 1000 circles: the clip is built once, so the work is that of one clip
    std::string circles;
    for (int i = 0; i < 1000; ++i) circles += "<circle cx=\"" + std::to_string(5 + (i % 40) * 2) + "\" cy=\"" + std::to_string(5 + (i / 40) * 2) + "\" r=\"1\"/>";
    const std::string defs = "<defs><clipPath id=\"c\">" + circles + "</clipPath><rect id=\"r\" width=\"10\" height=\"10\" fill=\"#f00\" fill-opacity=\"0.01\" clip-path=\"url(#c)\"/></defs>";
    std::string same = defs;
    for (int i = 0; i < 65535; ++i) same += "<use href=\"#r\"/>";
    const a::VectorDocument one = parse(svg_doc(same));
    JAGE_CHECK(one.clip_paths.size() == 1 && one.clip_paths[0].shapes.size() == 1000 && one.paths.size() == 65535);
    // a budget for about ten coverages draws 1500 paths to the same image as the full budget: built once
    a::VectorDocument some = one;
    some.paths.resize(1500);
    const a::Image full = a::rasterize_vector(some, 100, 100);
    const a::Image tight = a::svgx::rasterize_vector_limited(some, 100, 100, 1000000, std::uint64_t{1} << 29);
    JAGE_CHECK(full.width == 100 && px(full, 5, 5)[3] > 0 && px(full, 0, 0)[3] == 0 && full.pixels == tight.pixels);
    // a work budget below one coverage: the clipped paths are not drawn
    const a::Image starved = a::svgx::rasterize_vector_limited(some, 100, 100, 1000, std::uint64_t{1} << 29);
    bool any = false;
    for (std::uint32_t i = 3; i < starved.pixels.size(); i += 4) if (starved.pixels[i] != 0) any = true;
    JAGE_CHECK(!any);
    // the same with a different matrix for every instance: each is a clip path of its own, and the shapes of all of them are capped
    std::string spread = defs;
    for (int i = 0; i < 400; ++i) spread += "<use href=\"#r\" x=\"" + std::to_string(i) + "\"/>";
    const a::VectorDocument many = parse(svg_doc(spread));
    std::size_t shapes = 0;
    for (const a::VecClipPath& cp : many.clip_paths) shapes += cp.shapes.size();
    JAGE_CHECK(shapes <= (std::size_t{1} << 18) && many.clip_paths.size() >= 200 && many.clip_paths.size() < 400 && many.paths.size() == many.clip_paths.size());  // the elements past the cap are not drawn
}

JAGE_TEST(svg_effects, layers_nested_in_a_clipped_group_get_the_clip_after_their_filter) {
    // A clip on a group applies to a filtered layer after its filter: a blur is cut at the clip edge
    const std::string defs = "<defs><clipPath id=\"c\"><rect width=\"50\" height=\"100\"/></clipPath><filter id=\"f\" filterUnits=\"userSpaceOnUse\" x=\"0\" y=\"0\" width=\"100\" height=\"100\" color-interpolation-filters=\"sRGB\"><feGaussianBlur stdDeviation=\"1 0\"/></filter></defs>";
    const std::string before = "<rect x=\"80\" y=\"0\" width=\"10\" height=\"10\" fill=\"#00f\" filter=\"url(#f)\"/>";
    const a::VectorDocument doc = parse(svg_doc(defs + before + "<g clip-path=\"url(#c)\"><rect x=\"40\" y=\"20\" width=\"20\" height=\"60\" fill=\"#000\" filter=\"url(#f)\"/></g>"));
    JAGE_CHECK(doc.layers.size() == 2 && doc.layers[1].clip_paths.size() == 1 && doc.paths.size() == 2 && doc.paths[1].clip_paths.empty());
    const a::Image img = a::rasterize_vector(doc, 100, 100);
    JAGE_CHECK(px(img, 49, 50)[3] == 255 && px(img, 50, 50)[3] == 0 && px(img, 40, 50)[3] > 170 && px(img, 40, 50)[3] < 185);  // the blur of the whole rect, cut at x = 50
    // an empty clipped group after a layer does not take the layers of its neighbours with it
    const a::VectorDocument empty = parse(svg_doc(defs + before + "<g clip-path=\"url(#c)\"></g><rect x=\"10\" y=\"10\" width=\"10\" height=\"10\" fill=\"#000\" filter=\"url(#f)\"/>"));
    JAGE_CHECK(empty.layers.size() == 2 && empty.paths.size() == 2);
    // and a clip that fails to build removes only its own element
    const a::VectorDocument cycle = parse(svg_doc(defs + before + "<defs><clipPath id=\"s\" clip-path=\"url(#s)\"><rect width=\"100\" height=\"100\"/></clipPath></defs><rect width=\"10\" height=\"10\" clip-path=\"url(#s)\"/>"));
    JAGE_CHECK(cycle.layers.size() == 1 && cycle.paths.size() == 1);
    // the filter region has a cap of its own: a canvas bigger than kMaxFilterRegionPixels is not filtered
    a::VecFilter f;
    f.x = 0; f.y = 0; f.width = 100000; f.height = 100000;
    const double m[6] = {1, 0, 0, 1, 0, 0};
    a::svgx::PixelRect out;
    JAGE_CHECK(a::svgx::filter_region_pixels(f, m, a::svgx::PixelRect{0, 0, 4096, 4096}, out) && out.x1 == 4096 && out.y1 == 4096);
    JAGE_CHECK(!a::svgx::filter_region_pixels(f, m, a::svgx::PixelRect{0, 0, 4097, 4096}, out));
    JAGE_CHECK(!a::svgx::filter_region_pixels(f, m, a::svgx::PixelRect{0, 0, 100000, 100000}, out));
    f.width = 0;
    JAGE_CHECK(!a::svgx::filter_region_pixels(f, m, a::svgx::PixelRect{0, 0, 100, 100}, out));
}

JAGE_TEST(svg_effects, an_exported_icon_with_a_clip_path_a_mask_and_a_drop_shadow) {
    std::string text;
    JAGE_CHECK(p::read_text(p::join(p::join(fixtures_dir(), "vector"), "export_icon_masking.svg"), text));
    const a::VectorDocument doc = parse(text);
    JAGE_CHECK(doc.width == 128 && doc.height == 128 && doc.clip_paths.size() == 1 && doc.masks.size() == 1 && doc.filters.size() == 1 && doc.layers.size() == 2);
    const a::Image img = a::rasterize_vector(doc, 128, 128);
    // the clip path is the rounded square: the corner is transparent, the middle of the edge is not (rx 28)
    JAGE_CHECK(px(img, 0, 0)[3] == 0 && px(img, 1, 1)[3] == 0 && px(img, 64, 0)[3] == 255 && px(img, 0, 64)[3] == 255 && px(img, 127, 127)[3] == 0 && px(img, 28, 3)[3] == 255);
    // the background gradient runs from indigo (#4F46E5) at the top left to violet (#9333EA) at the bottom right
    JAGE_CHECK(px(img, 20, 6)[2] > 200 && px(img, 6, 20)[0] < 120 && px(img, 120, 100)[0] > 120 && px(img, 120, 100)[0] < 160);
    // the alpha mask fades the two circles out towards the bottom: the gold at the top of the big circle is stronger than at its bottom
    const std::uint8_t* top = px(img, 64, 20);  // inside the big circle, near the top
    const std::uint8_t* low = px(img, 64, 112); // inside the big circle, near the bottom (the circle ends at 116)
    JAGE_CHECK(top[0] > low[0] + 40);
    // the star is white with an indigo outline, and its drop shadow lies below it: the pixel under the lower left tip is darker than the background there
    JAGE_CHECK(px(img, 64, 60)[0] > 250 && px(img, 64, 60)[1] > 250 && px(img, 64, 60)[2] > 250 && px(img, 64, 60)[3] == 255);
    JAGE_CHECK(px(img, 64, 26)[2] < 160 && px(img, 64, 26)[0] < 100);  // the outline at the top tip
    int shadow = 0;
    for (std::uint32_t y = 100; y < 112; ++y) for (std::uint32_t x = 70; x < 90; ++x) if (px(img, x, y)[0] < 90 && px(img, x, y)[1] < 80) ++shadow;
    JAGE_CHECK(shadow > 5);
    // at other sizes the same picture
    const a::Image small = a::rasterize_vector(doc, 32, 32), big = a::rasterize_vector(doc, 512, 512);
    JAGE_CHECK(px(small, 0, 0)[3] == 0 && px(small, 16, 16)[0] > 240 && px(big, 0, 0)[3] == 0 && px(big, 256, 240)[0] > 240);
    // through the importer's intermediate
    const std::vector<std::uint8_t> bytes = a::serialize_vector(doc);
    a::VectorDocument back;
    JAGE_CHECK(a::deserialize_vector(bytes, back) && a::rasterize_vector(back, 128, 128).pixels == img.pixels);
}
