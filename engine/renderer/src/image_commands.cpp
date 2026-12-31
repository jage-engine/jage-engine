// source: own, manual 15 "The perceptual metric"

// `jage image compare` (the perceptual metric of manual 15) and `jage image holes` (the far-field hole rule of manual 15).
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "jage/assets/image.hpp"
#include "jage/core/command.hpp"
#include "jage/core/json.hpp"
#include "jage/core/saturate.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/perceptual.hpp"

namespace jage::renderer {
namespace {

bool read_png(std::string_view path, assets::Image& img, std::string& error) {
    std::vector<std::uint8_t> bytes;
    if (!platform::read_file(path, bytes)) { error = "cannot read " + std::string(path); return false; }
    if (!assets::decode_image(bytes, img, error)) return false;
    if (img.format != assets::PixelFormat::RGBA8) { error = std::string(path) + ": not an 8-bit image"; return false; }
    return true;
}

// a, b and the delta E 2000 of each pixel side by side: black under 1, through red at kVisibleDeltaE to yellow at 10
assets::Image comparison_sheet(const assets::Image& a, const assets::Image& b) {
    assets::Image s;
    s.width = a.width * 3; s.height = a.height; s.format = assets::PixelFormat::RGBA8;
    s.pixels.assign(static_cast<std::size_t>(s.width) * s.height * 4, 255);
    for (std::uint32_t y = 0; y < a.height; ++y) for (std::uint32_t x = 0; x < a.width; ++x) {
        const std::size_t i = (static_cast<std::size_t>(y) * a.width + x) * 4;
        std::uint8_t* row = s.pixels.data() + static_cast<std::size_t>(y) * s.width * 4;
        std::copy_n(a.pixels.data() + i, 3, row + static_cast<std::size_t>(x) * 4);
        std::copy_n(b.pixels.data() + i, 3, row + static_cast<std::size_t>(x + a.width) * 4);
        const double e = delta_e_2000_srgb8(std::span<const std::uint8_t, 3>(a.pixels.data() + i, 3), std::span<const std::uint8_t, 3>(b.pixels.data() + i, 3));
        const double red = std::clamp((e - 1.0) / (kVisibleDeltaE - 1.0), 0.0, 1.0), yellow = std::clamp((e - kVisibleDeltaE) / (10.0 - kVisibleDeltaE), 0.0, 1.0);
        std::uint8_t* h = row + static_cast<std::size_t>(x + 2 * a.width) * 4;
        h[0] = static_cast<std::uint8_t>(jage::core::saturate_cast<long>(std::round(255 * red))); h[1] = static_cast<std::uint8_t>(jage::core::saturate_cast<long>(std::round(255 * yellow))); h[2] = 0;
    }
    return s;
}

// a pixel either the sources or the proxies cover differs from the empty view by more than `tolerance` in a channel
bool hole_rule_covered(const assets::Image& img, const assets::Image& empty, std::size_t i, int tolerance) {
    for (std::size_t c = 0; c < 3; ++c)
        if (std::abs(static_cast<int>(img.pixels[i * 4 + c]) - static_cast<int>(empty.pixels[i * 4 + c])) > tolerance) return true;
    return false;
}

// The hole rule: a pixel both the sources' and the proxies' views cover is covered in the frame under test.
int image_holes_command(std::span<const std::string_view> args) {
    if (args.size() < 5) {
        std::printf("usage: jage image holes <frame.png> <sources.png> <proxies.png> <empty.png> [--tolerance N] [--json]\n");
        return 2;
    }
    bool json = false;
    int tolerance = 2;
    for (std::size_t i = 5; i < args.size(); ++i) {
        if (args[i] == "--json") json = true;
        else if (args[i] == "--tolerance" && i + 1 < args.size()) tolerance = std::atoi(std::string(args[++i]).c_str());
        else { std::printf("unknown option %s\n", std::string(args[i]).c_str()); return 2; }
    }
    assets::Image img[4];
    std::string error;
    for (std::size_t k = 0; k < 4; ++k)
        if (!read_png(args[k + 1], img[k], error)) { std::printf("%s\n", error.c_str()); return 1; }
    for (std::size_t k = 1; k < 4; ++k)
        if (img[k].width != img[0].width || img[k].height != img[0].height) { std::printf("%s is not the size of %s\n", std::string(args[k + 1]).c_str(), std::string(args[1]).c_str()); return 1; }
    std::uint64_t both = 0, hole = 0, sources = 0, proxies = 0, frame = 0;
    const std::size_t n = static_cast<std::size_t>(img[0].width) * img[0].height;
    for (std::size_t i = 0; i < n; ++i) {
        const bool s = hole_rule_covered(img[1], img[3], i, tolerance), p = hole_rule_covered(img[2], img[3], i, tolerance), f = hole_rule_covered(img[0], img[3], i, tolerance);
        sources += s ? 1 : 0;
        proxies += p ? 1 : 0;
        frame += f ? 1 : 0;
        if (s && p) { ++both; hole += f ? 0 : 1; }
    }
    if (json) {
        const auto u = [](std::uint64_t v) { return core::json::Value(static_cast<std::int64_t>(v)); };
        std::printf("%s\n", core::json::write(core::json::Value(core::json::Object{{"frame", core::json::Value(std::string(args[1]))}, {"pixels", u(n)}, {"tolerance", core::json::Value(static_cast<std::int64_t>(tolerance))},
                                                                                    {"frame_covered", u(frame)}, {"sources_covered", u(sources)}, {"proxies_covered", u(proxies)}, {"both", u(both)}, {"holes", u(hole)}, {"pass", core::json::Value(hole == 0)}})).c_str());
    } else {
        std::printf("%ux%u: %llu pixels both the sources and the proxies cover, %llu holes (frame %llu, sources %llu, proxies %llu covered)\n", img[0].width, img[0].height, static_cast<unsigned long long>(both), static_cast<unsigned long long>(hole),
                    static_cast<unsigned long long>(frame), static_cast<unsigned long long>(sources), static_cast<unsigned long long>(proxies));
    }
    return hole == 0 ? 0 : 3;
}

int cmd_image(std::span<const std::string_view> args) {
    if (!args.empty() && args[0] == "holes") return image_holes_command(args);
    if (args.size() < 3 || args[0] != "compare") {
        std::printf("usage: jage image compare <a.png> <b.png> [--json] [--rule <ssim at least>,<mean delta E at most>,<share over 2.0 at most>] [--region <x>,<y>,<width>,<height>] [--sheet <png>] | holes <frame.png> <sources.png> <proxies.png> <empty.png> [--tolerance N] [--json]\n");
        return 2;
    }
    bool json = false, ruled = false, regioned = false;
    double rule[3] = {0, 0, 0};
    unsigned region[4] = {0, 0, 0, 0};
    std::string sheet;
    for (std::size_t i = 3; i < args.size(); ++i) {
        if (args[i] == "--json") json = true;
        else if (args[i] == "--sheet" && i + 1 < args.size()) sheet = std::string(args[++i]);
        else if (args[i] == "--rule" && i + 1 < args.size()) {
            const std::string r(args[++i]);
            if (std::sscanf(r.c_str(), "%lf,%lf,%lf", &rule[0], &rule[1], &rule[2]) != 3) { std::printf("--rule takes three numbers: %s\n", r.c_str()); return 2; }
            ruled = true;
        } else if (args[i] == "--region" && i + 1 < args.size()) {
            const std::string r(args[++i]);
            if (std::sscanf(r.c_str(), "%u,%u,%u,%u", &region[0], &region[1], &region[2], &region[3]) != 4 || region[2] == 0 || region[3] == 0) { std::printf("--region takes x,y,width,height: %s\n", r.c_str()); return 2; }
            regioned = true;
        } else { std::printf("unknown option %s\n", std::string(args[i]).c_str()); return 2; }
    }
    assets::Image a, b;
    std::string error;
    if (!read_png(args[1], a, error) || !read_png(args[2], b, error)) { std::printf("%s\n", error.c_str()); return 1; }
    if (regioned) {
        // both images cut to the region: a check on what moved, not on the frame around it
        for (assets::Image* img : {&a, &b}) {
            if (region[0] + region[2] > img->width || region[1] + region[3] > img->height) { std::printf("--region %u,%u,%u,%u is outside the %ux%u image\n", region[0], region[1], region[2], region[3], img->width, img->height); return 2; }
            const std::size_t bpp = img->bytes_per_pixel();
            std::vector<std::uint8_t> cut;
            cut.reserve(static_cast<std::size_t>(region[2]) * region[3] * bpp);
            for (std::uint32_t y = region[1]; y < region[1] + region[3]; ++y) {
                const auto row = img->pixels.begin() + static_cast<std::ptrdiff_t>((static_cast<std::size_t>(y) * img->width + region[0]) * bpp);
                cut.insert(cut.end(), row, row + static_cast<std::ptrdiff_t>(region[2] * bpp));
            }
            img->pixels = std::move(cut);
            img->width = region[2];
            img->height = region[3];
        }
    }
    const bool same_size = a.width == b.width && a.height == b.height;
    const PerceptualDifference d = perceptual_difference(a.pixels, b.pixels, a.width, same_size ? a.height : 0);
    const bool pass = !ruled || (same_size && d.mssim >= rule[0] && d.delta_e_mean <= rule[1] && d.delta_e_over <= rule[2]);
    if (!sheet.empty() && same_size && !platform::write_file(sheet, assets::encode_png(comparison_sheet(a, b)))) { std::printf("cannot write %s\n", sheet.c_str()); return 1; }
    if (json) {
        core::json::Object o;
        o.emplace_back("a", core::json::Value(std::string(args[1])));
        o.emplace_back("b", core::json::Value(std::string(args[2])));
        o.emplace_back("width", core::json::Value(static_cast<std::int64_t>(a.width)));
        o.emplace_back("height", core::json::Value(static_cast<std::int64_t>(a.height)));
        o.emplace_back("same_size", core::json::Value(same_size));
        o.emplace_back("mssim", core::json::Value(d.mssim));
        o.emplace_back("delta_e_mean", core::json::Value(d.delta_e_mean));
        o.emplace_back("delta_e_max", core::json::Value(d.delta_e_max));
        o.emplace_back("delta_e_over", core::json::Value(d.delta_e_over));
        if (ruled) {
            core::json::Object r;
            r.emplace_back("mssim_min", core::json::Value(rule[0]));
            r.emplace_back("delta_e_mean_max", core::json::Value(rule[1]));
            r.emplace_back("delta_e_over_max", core::json::Value(rule[2]));
            o.emplace_back("rule", core::json::Value(std::move(r)));
            o.emplace_back("pass", core::json::Value(pass));
        }
        std::printf("%s\n", core::json::write(core::json::Value(std::move(o))).c_str());
    } else {
        std::printf("%ux%u%s: SSIM %.5f, delta E mean %.3f, largest %.2f, %.3f%% over %.1f%s\n", a.width, a.height, same_size ? "" : " (sizes differ)", d.mssim, d.delta_e_mean, d.delta_e_max, d.delta_e_over * 100, kVisibleDeltaE,
                    ruled ? (pass ? ", within the rule" : ", outside the rule") : "");
    }
    return pass ? 0 : 3;
}

}  // namespace
}  // namespace jage::renderer

JAGE_COMMAND("image", "renderer", "compare two PNG images with the perceptual metric (mean SSIM of the luma, CIEDE2000) and write a side-by-side sheet, or check a frame for far-field holes", "compare <a.png> <b.png> [--json] [--rule <ssim>,<mean delta E>,<share over 2.0>] [--region <x>,<y>,<w>,<h>] [--sheet <png>] | holes <frame.png> <sources.png> <proxies.png> <empty.png> [--tolerance N] [--json]", &jage::renderer::cmd_image, None,
             {.values = "rule region tolerance", .paths = "sheet", .flags = "json", .start = [](auto a) -> std::size_t { return a[0] == "holes" ? 5 : 3; }});
