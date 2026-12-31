#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/assets/vector.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/test/test.hpp"

namespace a = jage::assets;
namespace p = jage::platform;

namespace {
std::string fixtures() { std::string d; if (p::get_env("JAGE_ASSETS_FIXTURES", d)) return d; return p::normalize(p::join(p::executable_directory(), "../../../engine/assets/tests/fixtures")); }
const std::uint8_t* px(const a::Image& img, std::uint32_t x, std::uint32_t y) { return img.pixels.data() + (static_cast<std::size_t>(y) * img.width + x) * 4; }
}  // namespace

JAGE_TEST(svg, shapes_transforms_styles_and_path_commands) {
    std::string text;
    JAGE_CHECK(p::read_text(p::join(p::join(fixtures(), "vector"), "icon.svg"), text));
    a::VectorDocument doc;
    std::string error;
    JAGE_CHECK(a::parse_svg(text, doc, error));
    JAGE_CHECK(doc.width == 100 && doc.height == 100);
    JAGE_CHECK(doc.paths.size() == 8);  // the hidden ellipse and the unused gradient def are skipped; the last path is the gradient rect
    JAGE_CHECK(doc.paths[0].fill == 0xFF0000FFu && doc.paths[0].contours.size() == 1 && doc.paths[0].contours[0].closed && doc.paths[0].contours[0].segments.size() == 3);
    JAGE_CHECK((doc.paths[1].fill == 0x008000FFu) && doc.paths[1].stroke == 0x000000FFu && doc.paths[1].stroke_width == 2.0f);
    JAGE_CHECK((doc.paths[2].fill & 0xFF) == 128 && doc.paths[2].contours[0].segments.size() == 16 && doc.paths[2].contours[0].segments[0].kind == a::VecSegKind::Cubic);  // the circle is kept as 16 cubics of 22.5 degrees
    JAGE_CHECK(doc.paths[3].even_odd && doc.paths[3].contours.size() == 2 && doc.paths[3].contours[0].start.x == 55.0f && doc.paths[3].contours[0].segments[0].end.x == 95.0f);  // translated and scaled
    JAGE_CHECK((doc.paths[4].fill & 0xFF) == 0 && doc.paths[4].stroke_width == 1.5f && !doc.paths[4].contours[0].closed && doc.paths[4].contours[0].segments.size() == 2 && doc.paths[4].contours[0].segments[0].kind == a::VecSegKind::Cubic);  // C and S stay two cubics
    JAGE_CHECK(doc.paths[5].fill == 0xFFA500FFu && doc.paths[5].contours[0].segments.size() == 2);
    JAGE_CHECK(doc.paths[6].fill == 0xFF00FFFFu && doc.paths[6].contours[0].segments.size() >= 15);  // the arc, as cubics
    // the intermediate round-trips
    a::VectorDocument back;
    JAGE_CHECK(a::deserialize_vector(a::serialize_vector(doc), back) && back.paths.size() == doc.paths.size() && back.paths[3].contours[1].segments.size() == doc.paths[3].contours[1].segments.size() && back.paths[4].contours[0].segments[1].c2.x == doc.paths[4].contours[0].segments[1].c2.x);
    // path data edge cases
    std::vector<a::VecContour> cs;
    JAGE_CHECK(a::parse_path_data("M1,1 L2,2 3,3 Z m1 1 l1 0 0 1 z", nullptr, cs) && cs.size() == 2 && cs[0].segments.size() == 2 && cs[0].closed && cs[1].segments.size() == 2);
    JAGE_CHECK(!a::parse_svg("<html/>", back, error) && !error.empty());
}

JAGE_TEST(svg, a_closepath_takes_no_operands_and_is_not_repeated_on_what_follows_it) {
    std::vector<a::VecContour> cs;
    // path data of a closepath followed by NUL bytes and `2)`, which read nothing
    const std::string_view fuzzed("M0 0  v20 h-20 z\0\0\0" "2)", 21);
    JAGE_CHECK(!a::parse_path_data(fuzzed, nullptr, cs));
    JAGE_CHECK(!a::parse_path_data("M0 0 v20 z 5", nullptr, cs));
    JAGE_CHECK(!a::parse_path_data("M0 0 v20 Z,7", nullptr, cs));
    cs.clear();
    JAGE_CHECK(a::parse_path_data("M0 0 v20 h-20 z z m5 5 l1 1 z,", nullptr, cs) && cs.size() == 3);
    // the whole document
    const std::string_view document(" styles -->\n<svg xm)\">\n    <path d=\"M0 0  v20 h-20 z\0\0\0" "2)\"/</svg>\n", 66);
    a::VectorDocument doc;
    std::string error;
    JAGE_CHECK(document.size() == 66);
    JAGE_CHECK(!a::parse_svg(document, doc, error) || doc.paths.empty());
}

JAGE_TEST(svg, a_document_that_ends_in_an_open_angle_bracket_is_refused_without_reading_past_it) {
    // the buffer is exactly the document, so the address sanitizer sees a read of the byte after the bracket
    const std::string text = "<svg width=\"8\" height=\"8\"><g><";
    const std::vector<char> exact(text.begin(), text.end());
    a::VectorDocument doc;
    std::string error;
    JAGE_CHECK(!a::parse_svg(std::string_view(exact.data(), exact.size()), doc, error) && error == "svg: unterminated tag");
}

JAGE_TEST(vector_db, svg_imports_as_vector) {
    jage::jobs::start();
    const jage::test::TempDir root_tmp_1("assets-vector", false);
    const std::string& root = root_tmp_1.path();
    JAGE_CHECK(p::create_directories(p::join(root, "assets/ui")));
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(p::read_file(p::join(p::join(fixtures(), "vector"), "icon.svg"), bytes) && p::write_file(p::join(root, "assets/ui/icon.svg"), bytes));
    a::Database db(root);
    JAGE_CHECK(db.open());
    db.scan();
    const auto r = db.find_path("ui/icon.svg");
    JAGE_CHECK(r != nullptr && r->imported && r->kind == a::Kind::Vector && r->metadata.find("paths")->as_int() == 8);
    (void)p::remove_directory(root);
    jage::jobs::stop();
}

// ---- gradients (SVG 2 14.2): pixel x samples the gradient at x + 0.5, linear in unpremultiplied sRGB
namespace {
const char* kBW = "<stop offset=\"0\" stop-color=\"#000\"/><stop offset=\"1\" stop-color=\"#fff\"/>";
std::string svg_doc(const std::string& body) { return "<svg xmlns=\"http://www.w3.org/2000/svg\" xmlns:xlink=\"http://www.w3.org/1999/xlink\" viewBox=\"0 0 100 100\">" + body + "</svg>"; }
a::Image render(const std::string& body, a::VectorDocument* keep = nullptr) {
    a::VectorDocument doc;
    std::string error;
    if (!a::parse_svg(svg_doc(body), doc, error)) doc = a::VectorDocument{};
    a::Image img = a::rasterize_vector(doc, 100, 100);
    if (keep != nullptr) *keep = std::move(doc);
    return img;
}
bool near(int got, int want, int tol = 1) { return got >= want - tol && got <= want + tol; }
}  // namespace

JAGE_TEST(svg_gradient, spread_methods) {
    // vector from 25% to 75%: t = (u - 0.25) / 0.5 with u = (x + 0.5) / 100
    auto grad = [&](const char* spread) {
        return render(std::string("<defs><linearGradient id=\"g\" x1=\"0.25\" x2=\"0.75\" spreadMethod=\"") + spread + "\">" + kBW + "</linearGradient></defs><rect width=\"100\" height=\"100\" fill=\"url(#g)\"/>");
    };
    const a::Image pad = grad("pad"), reflect = grad("reflect"), repeat = grad("repeat");
    JAGE_CHECK(near(px(pad, 10, 50)[0], 0) && near(px(pad, 90, 50)[0], 255) && near(px(pad, 50, 50)[0], 130));  // t = -0.29, 1.31, 0.51
    JAGE_CHECK(near(px(reflect, 10, 50)[0], 74) && near(px(reflect, 90, 50)[0], 176) && near(px(reflect, 50, 50)[0], 130));  // 0.29, 0.69
    JAGE_CHECK(near(px(repeat, 10, 50)[0], 181) && near(px(repeat, 90, 50)[0], 79) && near(px(repeat, 50, 50)[0], 130));  // 0.71, 0.31
}

JAGE_TEST(svg_gradient, radial_default_focal_and_focal_radius) {
    // r = 50% of the box, centre and focal point in the middle: t = distance / 0.5 box units
    const a::Image rad = render(std::string("<defs><radialGradient id=\"g\">") + kBW + "</radialGradient></defs><rect width=\"100\" height=\"100\" fill=\"url(#g)\"/>");
    JAGE_CHECK(near(px(rad, 75, 50)[0], 130, 2) && near(px(rad, 50, 75)[0], 130, 2));  // (25.5 / 50) = 0.51
    JAGE_CHECK(near(px(rad, 50, 50)[0], 4, 2) && near(px(rad, 2, 2)[0], 255));          // centre ~0.014; corner beyond the circle pads to white
    // focal point at (25%, 50%): on the +x ray the circle edge is at x = 100, so t = (x - 25) / 75; on the -x ray at x = 0
    const a::Image foc = render(std::string("<defs><radialGradient id=\"g\" fx=\"0.25\">") + kBW + "</radialGradient></defs><rect width=\"100\" height=\"100\" fill=\"url(#g)\"/>");
    JAGE_CHECK(near(px(foc, 75, 50)[0], 172, 2) && near(px(foc, 10, 50)[0], 148, 2));  // 0.673, 0.58
    // fr (SVG 2): the start circle has radius 25% of the box: t = (d - 0.25) / 0.25 with d the distance in box units
    const a::Image fr = render(std::string("<defs><radialGradient id=\"g\" fr=\"0.25\">") + kBW + "</radialGradient></defs><rect width=\"100\" height=\"100\" fill=\"url(#g)\"/>");
    JAGE_CHECK(near(px(fr, 75, 50)[0], 5, 2) && near(px(fr, 60, 50)[0], 0, 1) && near(px(fr, 87, 50)[0], 128, 2));  // d = 0.255 -> 0.02; inside the start circle -> first stop; d = 0.375 -> 0.5
    // userSpaceOnUse with cx cy r in user units and gradientTransform scaling the circle into an ellipse (rx 40, ry 20)
    const a::Image ell = render(std::string("<defs><radialGradient id=\"g\" gradientUnits=\"userSpaceOnUse\" cx=\"50\" cy=\"50\" r=\"20\" gradientTransform=\"translate(50 50) scale(2 1) translate(-50 -50)\">") + kBW + "</radialGradient></defs><rect width=\"100\" height=\"100\" fill=\"url(#g)\"/>");
    JAGE_CHECK(near(px(ell, 70, 50)[0], 131, 2) && near(px(ell, 50, 60)[0], 134, 2) && near(px(ell, 50, 70)[0], 255));  // 20.5 / 40 = 0.51 on x; 10.5 / 20 on y; 20.5 / 20 pads
    // the focal circle outside the end circle makes a cone; outside the cone nothing is painted
    const a::Image cone = render(std::string("<defs><radialGradient id=\"g\" cx=\"0.3\" cy=\"0.5\" r=\"0.1\" fx=\"0.9\" fy=\"0.5\">") + kBW + "</radialGradient></defs><rect width=\"100\" height=\"100\" fill=\"url(#g)\"/>");
    JAGE_CHECK(px(cone, 30, 50)[3] == 255 && px(cone, 50, 5)[3] == 0 && px(cone, 97, 50)[3] == 0 && px(cone, 5, 95)[3] == 0);
    // r = 0 paints the last stop (SVG 1.1 section 13.2.3); a negative r paints nothing
    JAGE_CHECK(near(render(std::string("<defs><radialGradient id=\"g\" r=\"0\">") + kBW + "</radialGradient></defs><rect width=\"100\" height=\"100\" fill=\"url(#g)\"/>").pixels[(50 * 100 + 50) * 4], 255));
    JAGE_CHECK(render(std::string("<defs><radialGradient id=\"g\" r=\"-1\">") + kBW + "</radialGradient></defs><rect width=\"100\" height=\"100\" fill=\"url(#g)\"/>").pixels[(50 * 100 + 50) * 4 + 3] == 0);
}

JAGE_TEST(svg_gradient, focal_point_on_the_circle_with_repeat_paints_the_average) {
    // focal point on the circle edge with repeat: beside the circle the paint is the average colour (SVG 2 14.2.3)
    const std::string head = "<defs><radialGradient id=\"g\" gradientUnits=\"userSpaceOnUse\" cx=\"30\" cy=\"50\" r=\"30\" fx=\"60\" fy=\"50\" spreadMethod=\"";
    const std::string tail = std::string("\">") + kBW + "</radialGradient></defs><rect width=\"100\" height=\"100\" fill=\"url(#g)\"/>";
    const a::Image rep = render(head + "repeat" + tail);
    JAGE_CHECK(near(px(rep, 80, 50)[0], 128, 1) && px(rep, 80, 50)[3] == 255 && near(px(rep, 80, 10)[0], 128, 1));
    JAGE_CHECK(near(px(rep, 39, 50)[0], 87, 1));  // on the axis between: t = (60 - 39.5) / 60 = 0.342, 0.342 * 255 = 87.2
    // pad paints nothing there (the gradient is undefined outside the touching cone)
    JAGE_CHECK(px(render(head + "pad" + tail), 80, 50)[3] == 0);
}

JAGE_TEST(svg_gradient, url_paint_fallback_and_missing_reference) {
    const std::string g = std::string("<defs><linearGradient id=\"g\">") + kBW + "</linearGradient><linearGradient id=\"empty\"/></defs>";
    auto at = [&](const std::string& fill) { return render(g + "<rect id=\"r\" width=\"100\" height=\"100\" fill=\"" + fill + "\"/>").pixels; };
    auto rgba = [&](const std::vector<std::uint8_t>& p, int x, int ch) { return static_cast<int>(p[static_cast<std::size_t>((50 * 100 + x) * 4 + ch)]); };
    // a valid reference ignores the fallback
    const auto valid = at("url(#g) red");
    JAGE_CHECK(near(rgba(valid, 25, 0), 65) && near(rgba(valid, 25, 1), 65));
    // a missing reference: the fallback colour, none, or (no fallback) no paint (SVG 2 section 13.2, changed from 1.1)
    const auto red = at("url(#missing) red");
    JAGE_CHECK(rgba(red, 25, 0) == 255 && rgba(red, 25, 1) == 0 && rgba(red, 25, 3) == 255);
    const auto rgb = at("url(#missing) rgb(0, 128, 0)");
    JAGE_CHECK(rgba(rgb, 25, 1) == 128 && rgba(rgb, 25, 3) == 255);
    JAGE_CHECK(rgba(at("url(#missing) none"), 25, 3) == 0);
    JAGE_CHECK(rgba(at("url(#missing)"), 25, 3) == 0);
    JAGE_CHECK(rgba(at("url( '#missing' ) #00f"), 25, 2) == 255);
    // a reference to something that is not a paint server is invalid too
    JAGE_CHECK(rgba(at("url(#r) red"), 25, 0) == 255 && rgba(at("url(#r)"), 25, 3) == 0);
    // a valid gradient without stops paints nothing; the fallback is only for invalid references
    JAGE_CHECK(rgba(at("url(#empty) red"), 25, 3) == 0);
    // fill-opacity applies to the fallback colour
    const auto half = render(g + "<rect width=\"100\" height=\"100\" fill=\"url(#missing) red\" fill-opacity=\"0.5\"/>").pixels;
    JAGE_CHECK(rgba(half, 25, 3) == 128 && rgba(half, 25, 0) == 255);
    // the url paint may come from style and is inherited from a group
    const auto grp = render(g + "<g style=\"fill: url(#g)\"><rect width=\"100\" height=\"100\"/></g>").pixels;
    JAGE_CHECK(near(rgba(grp, 25, 0), 65));
    // a later plain colour replaces an inherited gradient
    const auto over = render(g + "<g fill=\"url(#g)\"><rect width=\"100\" height=\"100\" fill=\"#0f0\"/></g>").pixels;
    JAGE_CHECK(rgba(over, 25, 1) == 255 && rgba(over, 25, 0) == 0);
}

// A record cached by an earlier importer version is imported again.
static void stale_record_reimports(int stale_version) {
    jage::jobs::start();
    const jage::test::TempDir root_tmp_2("assets-vector-stale", false);
    const std::string& root = root_tmp_2.path();
    JAGE_CHECK(p::create_directories(p::join(root, "assets/ui")));
    const std::string svg = svg_doc("<defs><linearGradient id=\"g\">" + std::string(kBW) + "</linearGradient></defs><rect width=\"100\" height=\"100\" fill=\"url(#g)\"/>");
    JAGE_CHECK(p::write_text(p::join(root, "assets/ui/grad.svg"), svg));
    std::string index_path;
    {
        a::Database db(root);
        JAGE_CHECK(db.open());
        db.scan();
        const auto r = db.find_path("ui/grad.svg");
        JAGE_CHECK(r != nullptr && r->imported && r->importer_version == 6);
        JAGE_CHECK(db.save());
        index_path = p::join(db.cache_dir(), "index.json");
    }
    std::string index;
    JAGE_CHECK(p::read_text(index_path, index));
    const std::string current = "\"importer_version\": 6", old = "\"importer_version\": " + std::to_string(stale_version);
    const std::size_t at = index.find(current);
    JAGE_CHECK(at != std::string::npos);
    if (at != std::string::npos) index.replace(at, current.size(), old);
    JAGE_CHECK(p::write_text(index_path, index));
    {
        a::Database db(root);
        JAGE_CHECK(db.open());
        const auto stale = db.find_path("ui/grad.svg");
        JAGE_CHECK(stale != nullptr && stale->importer_version == static_cast<std::uint32_t>(stale_version));
        db.scan();
        const auto r = db.find_path("ui/grad.svg");
        JAGE_CHECK(r != nullptr && r->imported && r->importer_version == 6 && !r->intermediate_files.empty());
        if (r != nullptr && !r->intermediate_files.empty()) {
            std::vector<std::uint8_t> bytes;
            JAGE_CHECK(p::read_file(p::join(r->intermediate_dir, r->intermediate_files[0]), bytes));
            a::VectorDocument doc;
            JAGE_CHECK(a::deserialize_vector(bytes, doc) && doc.gradients.size() == 1 && std::string(bytes.begin(), bytes.begin() + 8) == "JAGEVEC5");
        }
    }
    (void)p::remove_directory(root);
    jage::jobs::stop();
}

JAGE_TEST(svg_gradient, identical_start_and_end_circle_paints_nothing) {
    // fx = cx, fy = cy, fr = r: SVG 2 14.2.3.2, no gradient is drawn - also with repeat, where the average would apply
    for (const char* spread : {"pad", "reflect", "repeat"}) {
        const a::Image img = render(std::string("<defs><radialGradient id=\"g\" cx=\"0.5\" cy=\"0.5\" r=\"0.25\" fx=\"0.5\" fy=\"0.5\" fr=\"0.25\" spreadMethod=\"") + spread + "\">" + kBW + "</radialGradient></defs><rect width=\"100\" height=\"100\" fill=\"url(#g)\"/>");
        JAGE_CHECK(px(img, 50, 50)[3] == 0 && px(img, 5, 5)[3] == 0 && px(img, 50, 70)[3] == 0);
    }
}

JAGE_TEST(svg_gradient, reader_rejects_blobs_with_missing_keys) {
    auto load = [](const std::string& text) { a::VectorDocument d; return a::deserialize_vector(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(text.data()), text.size()), d); };
    const std::string good = "JAGEVEC5{\"width\":10,\"height\":10,\"gradients\":[],\"clips\":[],\"clip_paths\":[],\"patterns\":[],\"filters\":[],\"masks\":[],\"layers\":[],\"paths\":["
                             "{\"fill\":255,\"stroke\":0,\"stroke_width\":1,\"even_odd\":false,\"opacity\":1,\"fill_gradient\":-1,\"stroke_gradient\":-1,\"fill_gradient_opacity\":1,\"stroke_gradient_opacity\":1,\"fill_pattern\":-1,\"stroke_pattern\":-1,\"clip\":-1,\"cap\":0,\"join\":0,\"miter_limit\":4,\"dash_offset\":0,\"dashes\":[],\"clip_paths\":[],"
                             "\"contours\":[{\"closed\":true,\"start\":[0,0],\"kinds\":\"LLL\",\"points\":[10,0,10,10,0,10]}]}]}";
    JAGE_CHECK(load(good));
    const char* keys[] = {"\"fill\":255,", "\"stroke\":0,", "\"stroke_width\":1,", "\"even_odd\":false,", "\"opacity\":1,", "\"closed\":true,", "\"width\":10,", "\"height\":10,", "\"gradients\":[],", "\"clips\":[],", "\"clip_paths\":[],",
                          "\"patterns\":[],", "\"filters\":[],", "\"masks\":[],", "\"layers\":[],", "\"cap\":0,", "\"join\":0,", "\"miter_limit\":4,", "\"dashes\":[],", "\"start\":[0,0],", "\"kinds\":\"LLL\","};
    for (const char* key : keys) {
        std::string broken = good;
        const std::size_t at = broken.find(key);
        JAGE_CHECK(at != std::string::npos);
        if (at != std::string::npos) broken.erase(at, std::strlen(key));
        JAGE_CHECK(!load(broken));
    }
    std::string no_paths = good; no_paths.replace(no_paths.find("\"paths\""), 7, "\"other\"");
    std::string no_contours = good; no_contours.replace(no_contours.find("\"contours\""), 10, "\"other\"");
    std::string no_points = good; no_points.replace(no_points.find("\"points\""), 8, "\"other\"");
    std::string odd_points = good; odd_points.replace(odd_points.find("[10,0,10,10,0,10]"), 17, "[10,0,10]");
    std::string wrong_type = good; wrong_type.replace(wrong_type.find("\"fill\":255"), 10, "\"fill\":\"x\"");
    JAGE_CHECK(!load(no_paths) && !load(no_contours) && !load(no_points) && !load(odd_points) && !load(wrong_type));
    std::string number_path = good; number_path.replace(number_path.find("[{\"fill\""), 1, "[1,");
    JAGE_CHECK(!load("JAGEVEC5[]") && !load(number_path));
    // the header: any version but the present one, a wrong magic and a blob under 8 bytes
    JAGE_CHECK(!load("JAGEVEC9{}") && !load("JAGEVEC9" + good.substr(8)) && !load("JAGEVEC4" + good.substr(8)) && !load("JAGEVEC0" + good.substr(8)) && !load("JAGEVEX5" + good.substr(8)));
    const std::vector<std::uint8_t> short_blob = {'J', 'A', 'G', 'E', 'V', 'E', 'C'};  // exactly 7 bytes on the heap: a read of the eighth is a sanitizer finding
    a::VectorDocument short_doc;
    JAGE_CHECK(!a::deserialize_vector(short_blob, short_doc));
    // a written blob with a gradient missing a key
    a::VectorDocument doc;
    (void)render("<defs><linearGradient id=\"g\">" + std::string(kBW) + "</linearGradient></defs><rect width=\"10\" height=\"10\" fill=\"url(#g)\"/>", &doc);
    const std::vector<std::uint8_t> bytes = a::serialize_vector(doc);
    const std::string written(bytes.begin(), bytes.end());
    JAGE_CHECK(load(written));
    for (const char newer : {'6', '9'}) {  // the header of a complete JAGEVEC5 blob with a version the reader does not know
        std::string blob = written;
        blob[7] = newer;
        JAGE_CHECK(!load(blob));
    }
    for (const char* key : {"\"stops\"", "\"matrix\"", "\"spread\"", "\"fill_gradient\"", "\"x1\"", "\"fr\"", "\"rgba\"", "\"offset\"", "\"fill_gradient_opacity\""}) {
        std::string broken = written;
        const std::size_t at = broken.find(key);
        JAGE_CHECK(at != std::string::npos);
        if (at != std::string::npos) broken.replace(at, std::strlen(key), "\"zz\"");
        JAGE_CHECK(!load(broken));
    }
}

JAGE_TEST(vector_db, stale_version_four_record_reimports) { stale_record_reimports(4); }

// ---- curve flattening in device space within kVecFlattenTolerance (0.1 px), checked against analytic shapes
namespace {
constexpr double kTolerancePx = static_cast<double>(a::kVecFlattenTolerance);

struct Window { double x, y, w; };  // the part of the document that is rendered: a square of w units from (x, y)

std::string window_svg(const Window& win, const std::string& body) {
    char vb[128];
    std::snprintf(vb, sizeof vb, "%.6f %.6f %.6f %.6f", win.x, win.y, win.w, win.w);
    return std::string("<svg xmlns=\"http://www.w3.org/2000/svg\" viewBox=\"") + vb + "\">" + body + "</svg>";
}

// Checks every pixel of `body` at `scale` px per unit against `signed_distance`; returns the count, -1 on a mismatch.
template <class Dist>
int check_coverage(const Window& win, double scale, const std::string& body, Dist&& signed_distance, std::uint32_t* painted = nullptr) {
    a::VectorDocument doc;
    std::string error;
    if (!a::parse_svg(window_svg(win, body), doc, error)) return -1;
    const std::uint32_t n = static_cast<std::uint32_t>(std::lround(win.w * scale));
    const a::Image img = a::rasterize_vector(doc, n, n);
    const double per_unit = static_cast<double>(n) / win.w;  // device pixels per unit
    int checked = 0;
    for (std::uint32_t y = 0; y < n; ++y) for (std::uint32_t x = 0; x < n; ++x) {
        int certain = 0, possible = 0;
        for (int yy = 0; yy < 4; ++yy) for (int xx = 0; xx < 4; ++xx) {
            const double d = signed_distance(win.x + (x + (xx + 0.5) / 4) / per_unit, win.y + (y + (yy + 0.5) / 4) / per_unit) * per_unit;
            if (d < -kTolerancePx - 0.002) ++certain;
            if (d < kTolerancePx + 0.002) ++possible;
        }
        const int hits = static_cast<int>(std::lround(px(img, x, y)[3] * 16.0 / 255.0));
        if (hits < certain || hits > possible) return -1;
        if (painted != nullptr && hits > 0) ++*painted;
        ++checked;
    }
    return checked;
}

double circle_distance(double x, double y) { return std::hypot(x - 50.0, y - 50.0) - 45.0; }
const char* kCircle = "<circle cx=\"50\" cy=\"50\" r=\"45\"/>";
}  // namespace

JAGE_TEST(svg_flatten, rasterised_circle_matches_the_analytic_circle_at_16_128_and_4096_px) {
    std::uint32_t painted = 0;
    JAGE_CHECK(check_coverage({0, 0, 100}, 0.16, kCircle, circle_distance, &painted) == 16 * 16 && painted > 100);
    JAGE_CHECK(check_coverage({0, 0, 100}, 1.28, kCircle, circle_distance) == 128 * 128);
    // 4096 px: the document is 100 units at 40.96 px per unit; three 128 px windows show the arcs at 45 degrees, at the top and at the right
    const double r45 = 45.0 * std::sqrt(0.5);
    for (const Window& win : {Window{50 + r45 - 1.5625, 50 - r45 - 1.5625, 3.125}, Window{48.4375, 3.4375, 3.125}, Window{93.4375, 48.4375, 3.125}}) {
        painted = 0;
        JAGE_CHECK(check_coverage(win, 40.96, kCircle, circle_distance, &painted) == 128 * 128 && painted > 600);
    }
}

JAGE_TEST(svg_flatten, intermediate_keeps_the_curves_and_round_trips) {
    a::VectorDocument doc;
    std::string error;
    JAGE_CHECK(a::parse_svg(window_svg({0, 0, 100}, "<path d=\"M 5 5 L 30 5 Q 40 20 30 40 C 20 60 10 60 5 40 A 10 20 30 0 1 5 5 Z M 60 60 h 10\" fill=\"#0f0\" stroke=\"#000\"/>"), doc, error) && doc.paths.size() == 1);
    const std::vector<std::uint8_t> bytes = a::serialize_vector(doc);
    JAGE_CHECK(std::string(bytes.begin(), bytes.begin() + 8) == "JAGEVEC5");
    a::VectorDocument back;
    JAGE_CHECK(a::deserialize_vector(bytes, back) && back.paths.size() == 1 && back.paths[0].contours.size() == doc.paths[0].contours.size());
    for (std::size_t i = 0; i < doc.paths[0].contours.size() && i < back.paths[0].contours.size(); ++i) {
        const a::VecContour &x = doc.paths[0].contours[i], &y = back.paths[0].contours[i];
        JAGE_CHECK(x.closed == y.closed && x.start.x == y.start.x && x.start.y == y.start.y && x.segments.size() == y.segments.size());
        for (std::size_t k = 0; k < x.segments.size() && k < y.segments.size(); ++k) {
            const a::VecSegment &s = x.segments[k], &t = y.segments[k];
            JAGE_CHECK(s.kind == t.kind && s.end.x == t.end.x && s.end.y == t.end.y);
            if (s.kind != a::VecSegKind::Line) JAGE_CHECK(s.c1.x == t.c1.x && s.c1.y == t.c1.y);
            if (s.kind == a::VecSegKind::Cubic) JAGE_CHECK(s.c2.x == t.c2.x && s.c2.y == t.c2.y);
        }
    }
    const auto& segs = doc.paths[0].contours[0].segments;
    JAGE_CHECK(segs.size() > 4 && segs[0].kind == a::VecSegKind::Line && segs[1].kind == a::VecSegKind::Quad && segs[2].kind == a::VecSegKind::Cubic && segs[3].kind == a::VecSegKind::Cubic);  // L, Q, C, then the arc as cubics
    JAGE_CHECK(a::rasterize_vector(doc, 300, 300).pixels == a::rasterize_vector(back, 300, 300).pixels);
    // the strict reader: a missing key, an unknown kind and a kinds string that does not match the points are rejected
    auto load = [](const std::string& text) { a::VectorDocument d; return a::deserialize_vector(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(text.data()), text.size()), d); };
    const std::string text(bytes.begin(), bytes.end());
    JAGE_CHECK(load(text));
    for (const char* key : {"\"kinds\"", "\"start\"", "\"points\"", "\"closed\""}) {
        std::string broken = text;
        const std::size_t at = broken.find(key);
        JAGE_CHECK(at != std::string::npos);
        if (at != std::string::npos) broken.replace(at, std::strlen(key), "\"zz\"");
        JAGE_CHECK(!load(broken));
    }
    const std::size_t kinds_at = text.find("\"kinds\": \"LQC");
    JAGE_CHECK(kinds_at != std::string::npos);
    if (kinds_at != std::string::npos) {
        std::string unknown = text, shorter = text;
        unknown.replace(kinds_at, 13, "\"kinds\": \"LXC");
        JAGE_CHECK(!load(unknown));
        shorter.replace(kinds_at, 13, "\"kinds\": \"LLL");  // too few points for the kinds, or points left over
        JAGE_CHECK(!load(shorter));
    }
}

JAGE_TEST(svg_flatten, a_stored_document_with_a_clip_and_an_open_stroke_loads_and_renders) {
    auto load = [](const std::string& text, a::VectorDocument& d) { return a::deserialize_vector(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(text.data()), text.size()), d); };
    // a clip polygon over the left half, a filled square under it and a stroked open contour
    const std::string text = "JAGEVEC5{\"width\":10,\"height\":10,\"gradients\":[],\"clips\":[[0,0,5,0,5,10,0,10]],\"clip_paths\":[],\"patterns\":[],\"filters\":[],\"masks\":[],\"layers\":[],\"paths\":["
                             "{\"fill\":255,\"stroke\":0,\"stroke_width\":1,\"even_odd\":false,\"opacity\":1,\"fill_gradient\":-1,\"stroke_gradient\":-1,\"fill_gradient_opacity\":1,\"stroke_gradient_opacity\":1,\"fill_pattern\":-1,\"stroke_pattern\":-1,\"clip\":0,\"cap\":1,\"join\":2,\"miter_limit\":4,\"dash_offset\":0,\"dashes\":[],\"clip_paths\":[],"
                             "\"contours\":[{\"closed\":true,\"start\":[0,0],\"kinds\":\"LLL\",\"points\":[10,0,10,10,0,10]}]},"
                             "{\"fill\":0,\"stroke\":4278190335,\"stroke_width\":2,\"even_odd\":false,\"opacity\":1,\"fill_gradient\":-1,\"stroke_gradient\":-1,\"fill_gradient_opacity\":1,\"stroke_gradient_opacity\":1,\"fill_pattern\":-1,\"stroke_pattern\":-1,\"clip\":-1,\"cap\":1,\"join\":2,\"miter_limit\":4,\"dash_offset\":0,\"dashes\":[],\"clip_paths\":[],"
                             "\"contours\":[{\"closed\":false,\"start\":[1,8],\"kinds\":\"L\",\"points\":[9,8]}]}]}";
    a::VectorDocument doc;
    JAGE_CHECK(load(text, doc) && doc.paths.size() == 2 && doc.clips.size() == 1 && doc.paths[0].contours.size() == 1);
    if (doc.paths.size() != 2) return;
    JAGE_CHECK(doc.paths[0].contours[0].segments.size() == 3 && doc.paths[0].contours[0].segments[0].kind == a::VecSegKind::Line && doc.paths[0].contours[0].closed && !doc.paths[1].contours[0].closed);
    const a::Image img = a::rasterize_vector(doc, 10, 10);
    JAGE_CHECK(px(img, 2, 3)[3] == 255 && px(img, 7, 3)[3] == 0);                             // the clip keeps the left half of the fill
    JAGE_CHECK(px(img, 5, 8)[0] == 255 && px(img, 5, 8)[3] == 255 && px(img, 5, 5)[3] == 0);  // the open stroke is red, 2 units wide at y = 8
    const std::vector<std::uint8_t> bytes = a::serialize_vector(doc);
    a::VectorDocument again;
    JAGE_CHECK(a::deserialize_vector(bytes, again) && a::rasterize_vector(again, 10, 10).pixels == img.pixels);
    // a contour of its start alone strokes as a round dot
    std::string dot = text;
    const std::string line = "\"start\":[1,8],\"kinds\":\"L\",\"points\":[9,8]";
    dot.replace(dot.find(line), line.size(), "\"start\":[5,5],\"kinds\":\"\",\"points\":[]");
    JAGE_CHECK(load(dot, again) && px(a::rasterize_vector(again, 10, 10), 5, 5)[0] == 255);
}

JAGE_TEST(svg_flatten, hostile_curves_stay_bounded) {
    a::VectorDocument doc;
    std::string error;
    JAGE_CHECK(a::parse_svg(window_svg({0, 0, 100}, "<path d=\"M 0 0 C 1e9 1e9 -1e9 1e9 100 100 Q 1e12 -1e12 50 50\" stroke=\"#000\" fill=\"#f00\"/>"), doc, error));
    const a::VecPolylines flat = a::flatten_vector_path(doc.paths[0], 5.0f, 5.0f);
    JAGE_CHECK(flat.contours.size() == 1 && flat.contours[0].size() <= 2 * 1024 + 2);  // at most 1024 steps per curve
    (void)a::rasterize_vector(doc, 64, 64);                                           // finishes
    // a point budget turns the curves that exceed it into chords
    std::size_t budget = 10;
    a::VecPolylines limited;
    a::flatten_contours(doc.paths[0].contours, 0.001f, limited, &budget);
    JAGE_CHECK(limited.contours.size() == 1 && limited.contours[0].size() <= 12 && budget == 0);
    // non-finite coordinates paint nothing and do not crash
    a::VectorDocument inf;
    JAGE_CHECK(a::parse_svg(window_svg({0, 0, 100}, "<path d=\"M 0 0 L 1e999 5 L 5 1e999 Z\" fill=\"#f00\" stroke=\"#000\"/>"), inf, error));
    (void)a::rasterize_vector(inf, 32, 32);
}

// ---- bit-exact across platforms: FNV-1a 64 pixel hashes over RGBA, no fused multiply-adds, detmath trigonometry
namespace {
std::uint64_t pixel_hash(const a::Image& img) {
    std::uint64_t h = 14695981039346656037ULL;
    for (const std::uint8_t b : img.pixels) { h ^= b; h *= 1099511628211ULL; }
    return h;
}
a::Image render_fixture(const char* name, std::uint32_t size) {
    std::string text;
    a::VectorDocument doc;
    std::string error;
    if (!p::read_text(p::join(p::join(fixtures(), "vector"), name), text) || !a::parse_svg(text, doc, error)) return a::Image{};
    return a::rasterize_vector(doc, size, size);
}
}  // namespace

JAGE_TEST(svg_flatten, pixel_hashes_are_pinned_across_platforms) {
    const std::uint64_t yy512 = pixel_hash(render_fixture("jage-yinyang.svg", 512)), yy16 = pixel_hash(render_fixture("jage-yinyang.svg", 16));
    const std::uint64_t icon200 = pixel_hash(render_fixture("icon.svg", 200));
    JAGE_CHECK(yy512 == 0x6b9459fdf0a37e45ULL);   // the approved app icon master at 512 px
    JAGE_CHECK(yy16 == 0xa9b9e6712402d8b2ULL);    // and at 16 px
    JAGE_CHECK(icon200 == 0x4c82d4da07cdecbfULL);  // the shapes fixture (rounded rect, circle, curves, gradient) at 200 px
    JAGE_CHECK(pixel_hash(render_fixture("export_icon_masking.svg", 128)) == 0xf98189ac8640918aULL);   // an exported icon with a clip path, an alpha mask and a drop shadow
    JAGE_CHECK(pixel_hash(render_fixture("export_icon_masking.svg", 512)) == 0xcd157834c00d7e34ULL);
}

JAGE_TEST(svg_flatten, path_errors_and_hostile_edges_follow_the_spec) {
    std::string error;
    // SVG 2 9.3.3: a path that does not start with a moveto renders nothing (up to the first erroneous command)
    a::VectorDocument none;
    JAGE_CHECK(a::parse_svg(window_svg({0, 0, 100}, "<path d=\"L 10 10 L 50 50 L 10 90 Z\" fill=\"#000\"/><path d=\"Z M 0 0 L 90 0 L 0 90 Z\" fill=\"#000\"/>"), none, error) && none.paths.empty());
    a::VectorDocument moved;
    JAGE_CHECK(a::parse_svg(window_svg({0, 0, 100}, "<path d=\"m 10 10 l 80 0 l 0 80 z\" fill=\"#000\"/>"), moved, error) && moved.paths.size() == 1);  // a relative moveto first is fine
    // SVG 2 9.5.1: identical end points omit the arc before the radii are looked at; zero radii then make a line
    a::VectorDocument omitted;
    JAGE_CHECK(a::parse_svg(window_svg({0, 0, 100}, "<path d=\"M 5 5 A 0 0 0 0 0 5 5\" stroke=\"#000\" stroke-width=\"4\" fill=\"none\"/>"), omitted, error) && omitted.paths.empty());
    a::VectorDocument line;
    JAGE_CHECK(a::parse_svg(window_svg({0, 0, 100}, "<path d=\"M 5 5 A 0 0 0 0 0 50 50\" stroke=\"#000\" fill=\"none\"/>"), line, error) && line.paths.size() == 1 && line.paths[0].contours[0].segments.size() == 1 && line.paths[0].contours[0].segments[0].kind == a::VecSegKind::Line);
    // a non-finite contour does not stop the contours after it from painting
    a::VectorDocument hostile;
    JAGE_CHECK(a::parse_svg(window_svg({0, 0, 100}, "<path d=\"M 1e999 0 L 1 1 L 2 1 Z M 0 0 L 100 50 L 0 100 Z\" fill=\"#000\"/>"), hostile, error));
    const a::Image img = a::rasterize_vector(hostile, 100, 100);
    JAGE_CHECK(px(img, 10, 50)[3] == 255 && px(img, 60, 50)[3] == 255 && px(img, 90, 10)[3] == 0);
    // the same with a stroke, and with a transform that turns the infinity into NaN
    a::VectorDocument stroked;
    JAGE_CHECK(a::parse_svg(window_svg({0, 0, 100}, "<path d=\"M 1e999 0 L 1 1 M 10 50 L 90 50\" stroke=\"#000\" stroke-width=\"10\" fill=\"none\" transform=\"translate(1 1) rotate(0.001)\"/>"), stroked, error));
    JAGE_CHECK(px(a::rasterize_vector(stroked, 100, 100), 50, 51)[3] == 255);
}

JAGE_TEST(svg_flatten, huge_rotation_keeps_the_element) {
    a::VectorDocument doc;
    std::string error;
    JAGE_CHECK(a::parse_svg(window_svg({-100, -100, 200}, "<rect x=\"10\" y=\"10\" width=\"30\" height=\"30\" transform=\"rotate(1e38)\"/>"), doc, error) && doc.paths.size() == 1);
    // a rotation keeps the distance from the origin (which sits at 100, 100 in the document): the corner (10, 10) stays at 14.14 units
    const a::VecPoint s = doc.paths[0].contours[0].start;
    JAGE_CHECK(std::isfinite(s.x) && std::isfinite(s.y) && std::fabs(std::hypot(s.x - 100.0f, s.y - 100.0f) - std::hypot(10.0f, 10.0f)) < 0.01f);
}
