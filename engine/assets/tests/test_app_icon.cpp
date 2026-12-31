#include <array>
#include <cstdlib>
#include <cstring>
#include <string>

#include "jage/assets/app_icon.hpp"
#include "jage/platform/app_icon.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/test/test.hpp"

namespace a = jage::assets;
namespace p = jage::platform;

namespace {
std::string icon_dir() { std::string d; if (p::get_env("JAGE_ICON_DIR", d)) return d; return p::normalize(p::join(p::executable_directory(), "../../../engine/platform/icon")); }
std::uint32_t be32(const std::uint8_t* b) { return static_cast<std::uint32_t>(b[0]) << 24 | static_cast<std::uint32_t>(b[1]) << 16 | static_cast<std::uint32_t>(b[2]) << 8 | b[3]; }
std::uint32_t le16(const std::uint8_t* b) { return static_cast<std::uint32_t>(b[0]) | static_cast<std::uint32_t>(b[1]) << 8; }
std::uint32_t le32(const std::uint8_t* b) { return le16(b) | le16(b + 2) << 16; }

// The committed PNGs; tools/gates/app_icon_current.py holds them equal to the render of the master SVGs.
std::vector<a::IconPng> committed_pngs() {
    std::vector<a::IconPng> pngs;
    for (const std::uint32_t size : a::kAppIconSizes) {
        a::IconPng c;
        c.size = size;
        JAGE_CHECK(p::read_file(p::join(icon_dir(), "png/jage-" + std::to_string(size) + ".png"), c.png));
        pngs.push_back(std::move(c));
    }
    return pngs;
}
// The committed splash logos, dark then light, in kSplashLogoHeights order, each followed by its strip.
std::vector<a::SplashLogoPng> committed_logos() {
    std::vector<a::SplashLogoPng> logos;
    for (const bool light : {false, true})
        for (const p::SplashLogoImage& embedded : p::splash_logo_images(light))
            for (const bool strip : {false, true}) {
                a::SplashLogoPng c;
                c.light = light;
                c.strip = strip;
                c.logo_height = embedded.height;
                if (strip) c.strip_row = embedded.strip_row;
                JAGE_CHECK(p::read_file(p::join(icon_dir(), std::string("png/splash-") + (light ? "light-" : "dark-") + std::to_string(c.logo_height) + (strip ? "-strip.png" : ".png")), c.png));
                a::Image img;
                std::string error;
                JAGE_CHECK(a::decode_png(c.png, img, error) && (strip || img.height == embedded.height));
                c.width = img.width;
                c.height = img.height;
                logos.push_back(std::move(c));
            }
    return logos;
}
std::size_t index_of(const std::vector<a::IconPng>& pngs, std::uint32_t size) {
    for (std::size_t k = 0; k < pngs.size(); ++k) if (pngs[k].size == size) return k;
    return 0;
}
}  // namespace

JAGE_TEST(app_icon, ico_byte_layout_and_round_trip) {
    const std::vector<a::IconPng> pngs = committed_pngs();
    const auto ico = a::build_ico(pngs);
    JAGE_CHECK(ico.size() > 22);
    JAGE_CHECK(le16(ico.data()) == 0 && le16(ico.data() + 2) == 1 && le16(ico.data() + 4) == 6);  // reserved, type icon, 16/32/48/64/128/256
    const std::uint32_t sizes[6] = {16, 32, 48, 64, 128, 256};
    std::uint32_t offset = 6 + 6 * 16;
    for (std::size_t i = 0; i < 6; ++i) {
        const std::uint8_t* e = ico.data() + 6 + 16 * i;
        const std::uint32_t dim = sizes[i] == 256 ? 0 : sizes[i];
        JAGE_CHECK(e[0] == dim && e[1] == dim && e[2] == 0 && e[3] == 0);   // 0 means 256, no palette, reserved
        JAGE_CHECK(le16(e + 4) == 1 && le16(e + 6) == 32);                  // one plane, 32 bpp
        const std::uint32_t png_size = static_cast<std::uint32_t>(pngs[i].png.size());
        JAGE_CHECK(le32(e + 8) == png_size && le32(e + 12) == offset);
        JAGE_CHECK(std::memcmp(ico.data() + offset, "\x89PNG\r\n\x1a\n", 8) == 0);
        offset += png_size;
    }
    JAGE_CHECK(offset == ico.size());
    std::vector<a::IcoEntry> entries;
    std::string error;
    JAGE_CHECK(a::read_ico(ico, entries, error) && entries.size() == 6);
    for (std::size_t i = 0; i < 6; ++i) {
        JAGE_CHECK(entries[i].width == sizes[i] && entries[i].height == sizes[i] && entries[i].data == pngs[i].png);
        a::Image img;
        JAGE_CHECK(a::decode_png(entries[i].data, img, error) && img.width == sizes[i]);
    }
    JAGE_CHECK(!a::read_ico(std::span<const std::uint8_t>(ico.data(), 20), entries, error));
    // exact on every platform: the committed PNGs are encode_png's bytes for their pixels, and the containers and the embedded table are a function of them
    for (const a::IconPng& c : pngs) {
        a::Image img;
        JAGE_CHECK(a::decode_png(c.png, img, error) && a::encode_png(img) == c.png);
    }
    std::vector<std::pair<std::string, std::vector<std::uint8_t>>> files;
    JAGE_CHECK(a::build_app_icon_files(pngs, committed_logos(), files, error) && files.size() == 27);
    for (const auto& [rel, bytes] : files) {
        std::vector<std::uint8_t> have;
        JAGE_CHECK(p::read_file(p::join(icon_dir(), rel), have));
        JAGE_CHECK(have == bytes);
    }
}

JAGE_TEST(app_icon, icns_byte_layout_and_round_trip) {
    const std::vector<a::IconPng> pngs = committed_pngs();
    const auto icns = a::build_icns(pngs);
    JAGE_CHECK(icns.size() > 8 && std::memcmp(icns.data(), "icns", 4) == 0 && be32(icns.data() + 4) == icns.size());
    const char* types[10] = {"ic04", "ic05", "ic07", "ic08", "ic09", "ic10", "ic11", "ic12", "ic13", "ic14"};
    const std::uint32_t sizes[10] = {16, 32, 128, 256, 512, 1024, 32, 64, 256, 512};
    std::size_t pos = 8;
    for (int i = 0; i < 10; ++i) {
        JAGE_CHECK(pos + 8 <= icns.size() && std::memcmp(icns.data() + pos, types[i], 4) == 0);
        pos += be32(icns.data() + pos + 4);  // the record length includes its 8 byte header
    }
    JAGE_CHECK(pos == icns.size());
    std::vector<a::IcnsEntry> entries;
    std::string error;
    JAGE_CHECK(a::read_icns(icns, entries, error) && entries.size() == 10);
    for (std::size_t i = 0; i < 10; ++i) {
        JAGE_CHECK(entries[i].type == types[i]);
        const std::size_t idx = index_of(pngs, sizes[i]);
        if (i < 2) {  // ARGB records decode back to the exact pixels
            a::Image img, source;
            JAGE_CHECK(a::decode_png(pngs[idx].png, source, error));
            JAGE_CHECK(a::decode_icns_argb(entries[i].data, sizes[i], img, error) && img.pixels == source.pixels);
        } else {
            JAGE_CHECK(entries[i].data == pngs[idx].png);
        }
    }
    std::vector<a::IcnsEntry> bad;
    auto broken = icns;
    broken[7] = static_cast<std::uint8_t>(broken[7] + 1);
    JAGE_CHECK(!a::read_icns(broken, bad, error));
    JAGE_CHECK(a::build_icns({}).empty());
    // the ARGB run-length encoding against the published example (Wikipedia, Apple Icon Image): the run compresses to 02 01 02 02 80 03 81 04 82 05
    const std::uint8_t plane[15] = {1, 2, 2, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 5};
    a::Image img;
    img.width = img.height = 16;
    img.pixels.assign(16 * 16 * 4, 0);
    for (std::size_t i = 0; i < 15; ++i) img.pixels[i * 4 + 3] = plane[i];
    std::vector<a::IconPng> example = pngs;
    for (a::IconPng& e : example) if (e.size == 16) e.png = a::encode_png(img);
    entries.clear();
    JAGE_CHECK(a::read_icns(a::build_icns(example), entries, error) && entries.size() == 10 && entries[0].type == "ic04");
    const std::vector<std::uint8_t>& d = entries[0].data;
    JAGE_CHECK(d.size() > 18 && std::memcmp(d.data(), "ARGB", 4) == 0);
    const std::uint8_t expected[10] = {0x02, 0x01, 0x02, 0x02, 0x80, 0x03, 0x81, 0x04, 0x82, 0x05};
    JAGE_CHECK(std::memcmp(d.data() + 4, expected, 10) == 0);
    // the other 241 alpha values are zeros: a run of 130 (0xFF) and a run of 111 (0x80 + 108)
    const std::uint8_t zeros[4] = {0xFF, 0x00, 0xEC, 0x00};
    JAGE_CHECK(std::memcmp(d.data() + 14, zeros, 4) == 0);
    JAGE_CHECK(d.back() == 0);  // the trailing control byte
}

#if defined(__APPLE__)
JAGE_TEST(app_icon, apple_iconutil_reads_the_committed_icns_as_ten_images) {
    const jage::test::TempDir out_tmp_1("icns-check");
    const std::string out = out_tmp_1.child("file.iconset");
    const std::string icns = p::join(icon_dir(), "jage.icns");
    const std::string_view args[] = {"--convert", "iconset", "--output", out, icns};
    p::ProcessResult r;
    JAGE_CHECK(p::run_process(p::ProgramClass::Toolchain, "/usr/bin/iconutil", args, r));
    JAGE_CHECK(r.exit_code == 0);
    std::vector<p::FileInfo> files;
    JAGE_CHECK(p::list_directory(out, files));
    std::size_t pngs = 0;
    for (const p::FileInfo& f : files) {
        if (!f.name.ends_with(".png")) continue;
        std::vector<std::uint8_t> bytes;
        a::Image img;
        std::string error;
        JAGE_CHECK(p::read_file(p::join(out, f.name), bytes) && a::decode_png(bytes, img, error));
        ++pngs;
    }
    JAGE_CHECK(pngs == 10);  // 16, 32, 128, 256, 512 at 1x and 2x
    (void)p::remove_directory(out);
}
#endif

// The splash's engine logos: JAGE's brand files without their plates, the corners clear, the app icon's plate kept.
JAGE_TEST(app_icon, the_splash_logos_drop_the_plate_and_the_icon_keeps_it) {
    const std::string with = "<svg><rect id=\"background\" x=\"0\" fill=\"#05070A\"/><path d=\"M0 0\"/></svg>";
    JAGE_CHECK(a::without_background(with) == "<svg><path d=\"M0 0\"/></svg>" && a::without_background("<svg/>") == "<svg/>");
    std::string error;
    for (const a::SplashLogoPng& logo : committed_logos()) {
        a::Image img;
        JAGE_CHECK(a::decode_png(logo.png, img, error) && img.width > 3 * img.height);
        JAGE_CHECK(img.pixels[3] == 0 && img.pixels[img.pixels.size() - 1] == 0);  // corners transparent: no plate
    }
    a::Image icon;
    JAGE_CHECK(a::decode_png(committed_pngs().back().png, icon, error) && icon.pixels[3] == 255);  // the icon's corner is the plate
}

// A start moves the strip of the letters over the rows without it: off the letters' smoothed edges both give back the whole logo exactly.
JAGE_TEST(app_icon, the_strip_in_its_place_is_the_whole_logo) {
    const std::vector<a::SplashLogoPng> logos = committed_logos();
    JAGE_CHECK(logos.size() == 16);
    for (std::size_t i = 0; i + 1 < logos.size(); i += 2) {
        a::Image whole, strip;
        std::string error;
        JAGE_CHECK(a::decode_png(logos[i].png, whole, error) && a::decode_png(logos[i + 1].png, strip, error));
        const std::uint32_t rows = strip.height / 2, first = logos[i + 1].strip_row;
        JAGE_CHECK(strip.width == whole.width && strip.height == 2 * rows && first > 0 && first + rows < whole.height);
        // the strip lies between 417 and 253 units above the baseline, which is 1307.5 units below the picture's top
        const double unit = whole.width / p::kSplashLogoUnits;
        JAGE_CHECK(std::abs(first + 1 - (1307.5 - 417) * unit) <= 0.5 && std::abs(first + rows - 1 - (1307.5 - 253) * unit) <= 0.5);
        std::size_t full = 0, wrong = 0;
        for (std::uint32_t y = 0; y < rows; ++y)
            for (std::uint32_t x = 0; x < whole.width; ++x) {
                const auto at = [&](const a::Image& img, std::uint32_t row) { return img.pixels.data() + (static_cast<std::size_t>(row) * img.width + x) * 4; };
                const std::uint8_t *is = at(whole, first + y), *rest = at(strip, y), *over = at(strip, rows + y);
                if (y == 0 || y == rows - 1) JAGE_CHECK(over[3] == 0);
                if ((y < 2 || y + 2 >= rows) && std::memcmp(is, rest, 4) != 0) ++wrong;  // the logo's own rows at both ends: no seam
                if (over[3] == 0 && std::memcmp(is, rest, 4) != 0) ++wrong;
                if (over[3] != 255) continue;
                ++full;
                if (std::memcmp(is, over, 4) != 0) ++wrong;
            }
        JAGE_CHECK(wrong == 0 && full > static_cast<std::size_t>(rows) * whole.width / 8);
    }
}

// The wordmark's content at 512 px: points inside JAGE's drawing, so a change in how the rasteriser reads arcs, evenodd or use shows.
JAGE_TEST(app_icon, the_dark_wordmark_draws_the_brand_s_shapes_and_colours) {
    a::Image img;
    std::string error;
    std::vector<std::uint8_t> png;
    JAGE_CHECK(p::read_file(p::join(icon_dir(), "png/splash-dark-512.png"), png) && a::decode_png(png, img, error) && img.width == 1767 && img.height == 512);
    if (img.width != 1767 || img.height != 512) return;
    const auto at = [&](std::uint32_t x, std::uint32_t y) { const std::uint8_t* q = img.pixels.data() + (static_cast<std::size_t>(y) * img.width + x) * 4; return std::array<int, 4>{q[0], q[1], q[2], q[3]}; };
    const auto near4 = [](std::array<int, 4> v, std::array<int, 4> want) { for (std::size_t i = 0; i < 4; ++i) if (std::abs(v[i] - want[i]) > 3) return false; return true; };
    JAGE_CHECK(at(675, 238)[3] == 0);                                  // the A's counter is hollow (evenodd)
    JAGE_CHECK(near4(at(460, 183), {255, 255, 255, 255}));             // the J's body
    JAGE_CHECK(near4(at(296, 108), {26, 188, 247, 255}));              // cyan left of the J (use, translated -30)
    JAGE_CHECK(near4(at(514, 183), {255, 41, 157, 255}));              // magenta right of the J's stem (use, translated 28)
    JAGE_CHECK(near4(at(203, 80), {119, 204, 44, 255}));               // the brace's gradient at its top
    JAGE_CHECK(near4(at(157, 430), {57, 170, 82, 255}));               // and near its bottom
    JAGE_CHECK(at(515, 294)[3] == 0);                                  // the gap after the J's stem in the lower half: every letter is in one piece
}
