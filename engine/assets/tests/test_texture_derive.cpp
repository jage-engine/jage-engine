#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <cstdio>
#include <limits>
#include <string>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/assets/image.hpp"
#include "jage/assets/sprite.hpp"
#include "jage/assets/texture.hpp"
#include "jage/assets/texture_table.hpp"
#include "jage/core/command.hpp"
#include "jage/core/json.hpp"
#include "jage/core/saturate.hpp"
#include "jage/core/sha256.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/test/test.hpp"

namespace a = jage::assets;
namespace p = jage::platform;
namespace r = jage::rhi;

namespace {
// sha256 of deterministic_bytes_pinned's chains: identical on macOS arm64, Linux x86-64 and Windows
constexpr const char* kPinnedMipHash = "d47ef1352ba6e53d0f447f39daf018514526b752b5e6f810ec15f68eafb33728";
a::Image gradient(std::uint32_t w, std::uint32_t h) {
    a::Image img;
    img.width = w; img.height = h; img.format = a::PixelFormat::RGBA8; img.srgb = true;
    img.pixels.resize(static_cast<std::size_t>(w) * h * 4);
    for (std::uint32_t y = 0; y < h; ++y) for (std::uint32_t x = 0; x < w; ++x) {
        std::uint8_t* px = img.pixels.data() + (static_cast<std::size_t>(y) * w + x) * 4;
        px[0] = static_cast<std::uint8_t>(x * 255 / (w - 1));
        px[1] = static_cast<std::uint8_t>(y * 255 / (h - 1));
        px[2] = static_cast<std::uint8_t>((x + y) * 127 / (w + h - 2) + (((x / 4 + y / 4) % 2) ? 60 : 0));
        px[3] = static_cast<std::uint8_t>(255 - x * 200 / (w - 1));
    }
    return img;
}
double roundtrip(const a::Image& img, r::Format f, int quality = 1) {
    std::vector<std::uint8_t> enc;
    std::string error;
    if (!a::encode_texture(img, a::TextureRole::Color, f, quality, enc, error)) { std::printf("    encode: %s\n", error.c_str()); return 0; }
    a::Image back;
    if (!a::decode_texture(f, img.width, img.height, enc, back, error)) { std::printf("    decode: %s\n", error.c_str()); return 0; }
    back.srgb = img.srgb;
    return a::psnr(img, back);
}
}  // namespace

// A built game's CPU readers decode a blob's top mip where a PNG decode stood (manual 15, "Impostors"): a 4096 x 4096 BC7 mip decodes,
// and its time and memory are printed beside the PNG decode of the same image
JAGE_TEST(bc, a_4k_bc7_top_mip_decodes_on_the_cpu_and_its_cost_is_printed) {
    constexpr std::uint32_t kSide = 4096;
    a::Image img;
    img.width = img.height = kSide;
    img.format = a::PixelFormat::RGBA8;
    img.channels = 4;
    img.pixels.resize(static_cast<std::size_t>(kSide) * kSide * 4);
    for (std::uint32_t y = 0; y < kSide; ++y)
        for (std::uint32_t x = 0; x < kSide; ++x) {
            std::uint8_t* p = &img.pixels[(static_cast<std::size_t>(y) * kSide + x) * 4];
            p[0] = static_cast<std::uint8_t>(x * 3 + y); p[1] = static_cast<std::uint8_t>(y * 5 ^ x); p[2] = static_cast<std::uint8_t>((x ^ y) * 7); p[3] = 255;
        }
    std::vector<std::uint8_t> bc7;
    std::string error;
    JAGE_CHECK(a::encode_texture(img, a::TextureRole::Color, jage::rhi::Format::BC7Unorm, 0, bc7, error));
    const std::vector<std::uint8_t> png = a::encode_png(img);
    a::Image out;
    const std::uint64_t r0 = jage::platform::resident_bytes();
    const std::int64_t t0 = jage::platform::monotonic_ns();
    JAGE_CHECK(a::decode_texture(jage::rhi::Format::BC7Unorm, kSide, kSide, bc7, out, error) && out.width == kSide && out.pixels.size() == img.pixels.size());
    const std::int64_t t1 = jage::platform::monotonic_ns();
    const std::uint64_t r1 = jage::platform::resident_bytes();
    out = a::Image{};
    a::Image from_png;
    const std::uint64_t r2 = jage::platform::resident_bytes();
    const std::int64_t t2 = jage::platform::monotonic_ns();
    JAGE_CHECK(a::decode_image(png, from_png, error) && from_png.width == kSide);
    const std::int64_t t3 = jage::platform::monotonic_ns();
    const std::uint64_t r3 = jage::platform::resident_bytes();
    const auto mib = [](std::uint64_t bytes) { return static_cast<double>(bytes) / 1048576.0; };
    const auto ms = [](std::int64_t ns) { return static_cast<double>(ns) / 1e6; };
    std::printf("    4096 x 4096: BC7 %.1f MiB decoded in %.0f ms (+%.0f MiB resident); PNG %.1f MiB decoded in %.0f ms (+%.0f MiB resident); RGBA8 out %.0f MiB\n",
                mib(bc7.size()), ms(t1 - t0), mib(r1 > r0 ? r1 - r0 : 0), mib(png.size()), ms(t3 - t2), mib(r3 > r2 ? r3 - r2 : 0), mib(img.pixels.size()));
}

JAGE_TEST(bc, block_codecs_round_trip_with_quality) {
    const a::Image img = gradient(64, 48);
    const double bc1 = roundtrip(img, r::Format::BC1Srgb), bc3 = roundtrip(img, r::Format::BC3Srgb), bc7 = roundtrip(img, r::Format::BC7Srgb);
    std::printf("    psnr bc1 %.1f bc3 %.1f bc7 %.1f\n", bc1, bc3, bc7);
    JAGE_CHECK(bc1 > 30.0 && bc3 > 30.0 && bc7 > 38.0);
    // BC7 beats BC1 on the same content and quality 2 is at least as good as quality 0
    JAGE_CHECK(bc7 > bc1 && roundtrip(img, r::Format::BC7Srgb, 2) >= roundtrip(img, r::Format::BC7Srgb, 0) - 0.1);
    // BC4 and BC5 carry single and dual channels exactly enough for masks and normals
    std::vector<std::uint8_t> enc;
    std::string error;
    JAGE_CHECK(a::encode_texture(img, a::TextureRole::Normal, r::Format::BC5Unorm, 1, enc, error));
    a::Image back;
    JAGE_CHECK(a::decode_texture(r::Format::BC5Unorm, img.width, img.height, enc, back, error));
    double err = 0;
    for (std::size_t i = 0; i < img.pixels.size(); i += 4) err += std::abs(static_cast<int>(img.pixels[i]) - static_cast<int>(back.pixels[i])) + std::abs(static_cast<int>(img.pixels[i + 1]) - static_cast<int>(back.pixels[i + 1]));
    JAGE_CHECK(err / static_cast<double>(img.pixels.size() / 2) < 2.0);
    // a flat block is exact in every format
    a::Image flat = gradient(8, 8);
    for (std::size_t i = 0; i < flat.pixels.size(); i += 4) { flat.pixels[i] = 200; flat.pixels[i + 1] = 100; flat.pixels[i + 2] = 50; flat.pixels[i + 3] = 255; }
    JAGE_CHECK(roundtrip(flat, r::Format::BC1Srgb) > 35 && roundtrip(flat, r::Format::BC7Srgb) > 50);  // BC1 is bound by its 5:6:5 endpoints, BC7 reaches the exact colour
    // BC6H keeps HDR values within a few percent
    a::Image hdr;
    hdr.width = hdr.height = 8; hdr.format = a::PixelFormat::RGBA32F; hdr.srgb = false;
    hdr.pixels.resize(8 * 8 * 16);
    auto* f = reinterpret_cast<float*>(hdr.pixels.data());
    // a smooth HDR gradient within half an octave per block (mode 11 interpolates sixteen levels in the half domain)
    for (int i = 0; i < 64; ++i) { const float t = static_cast<float>(i % 16) / 15.0f; f[i * 4] = 2.0f + 0.8f * t; f[i * 4 + 1] = 12.0f - 1.1f * t; f[i * 4 + 2] = 0.3f + 0.12f * t; f[i * 4 + 3] = 1; }
    JAGE_CHECK(a::encode_texture(hdr, a::TextureRole::Color, r::Format::BC6HFloat, 1, enc, error));
    JAGE_CHECK(a::decode_texture(r::Format::BC6HFloat, 8, 8, enc, back, error) && back.format == a::PixelFormat::RGBA32F);
    const auto* g = reinterpret_cast<const float*>(back.pixels.data());
    double rel = 0;
    for (int i = 0; i < 64; ++i) for (int d = 0; d < 3; ++d) rel = std::max(rel, static_cast<double>(std::fabs(g[i * 4 + d] - f[i * 4 + d]) / f[i * 4 + d]));
    std::printf("    bc6h max relative error %.3f\n", rel);
    JAGE_CHECK(rel < 0.05);
}

JAGE_TEST(bc, bc6h_keeps_the_hue_of_a_sun_brighter_than_half_float) {
    float rgb[48];
    for (int i = 0; i < 48; i += 3) {
        rgb[i] = 140000.0f;
        rgb[i + 1] = 65380.0f;
        rgb[i + 2] = 15680.0f;
    }
    std::uint8_t block[16];
    float back[48];
    a::encode_bc6h_block(rgb, block);
    a::decode_bc6h_block(block, back);
    // HSV hue in degrees from red to yellow, where red >= green >= blue.
    const auto hue = [](const float* c) { return 60.0f * (c[1] - c[2]) / (c[0] - c[2]); };
    float worst = 0;
    for (int i = 0; i < 48; i += 3) {
        JAGE_CHECK(back[i] == 65504.0f && back[i] >= back[i + 1] && back[i + 1] > back[i + 2]);
        worst = std::max(worst, std::abs(hue(back + i) - hue(rgb)));
    }
    std::printf("    bc6h sun hue %.3f -> %.3f degrees, max error %.3f\n", static_cast<double>(hue(rgb)), static_cast<double>(hue(back)), static_cast<double>(worst));
    JAGE_CHECK(worst <= 2.0f);
}

JAGE_TEST(bc, bc6h_keeps_every_byte_of_an_in_range_block) {
    float rgb[48];
    for (int i = 0; i < 16; ++i) {
        rgb[3 * i] = i % 2 == 0 ? 32768.0f : 4096.0f;
        rgb[3 * i + 1] = 16384.0f;
        rgb[3 * i + 2] = i % 2 == 0 ? 4096.0f : 32768.0f;
    }
    constexpr std::array<std::uint8_t, 16> expected = {0xe3, 0x7b, 0xdf, 0xf9, 0xe6, 0xdb, 0xf7, 0xef, 0xf1, 0xf0, 0xf0, 0xf0, 0xf0, 0xf0, 0xf0, 0xf0};
    std::array<std::uint8_t, 16> block;
    a::encode_bc6h_block(rgb, block.data());
    JAGE_CHECK(block == expected);
}

JAGE_TEST(bc, bc6h_scales_only_the_texel_that_exceeds_the_limit) {
    float rgb[48] = {8192.0f, 32768.0f, 65504.0f};
    for (int i = 3; i < 48; ++i) rgb[i] = 16.0f;
    std::array<std::uint8_t, 16> expected, block;
    a::encode_bc6h_block(rgb, expected.data());
    for (int i = 0; i < 3; ++i) rgb[i] *= 2.0f;
    a::encode_bc6h_block(rgb, block.data());
    JAGE_CHECK(block == expected);
}

// Blocks whose colours differ orthogonally to (1,1,1,1) keep both colours in every format that uses fit_line (BC1, BC3, BC7, BC6H).
JAGE_TEST(bc, orthogonal_to_grey_blocks_preserve_both_colours_in_every_fit_line_format) {
    auto two_colour_u8 = [](std::array<std::uint8_t, 4> c0, std::array<std::uint8_t, 4> c1) {
        a::Image img;
        img.width = 4; img.height = 4; img.format = a::PixelFormat::RGBA8; img.srgb = true;
        img.pixels.resize(16 * 4);
        for (int i = 0; i < 16; ++i) {
            const auto& c = (i & 1) == 0 ? c0 : c1;
            for (int d = 0; d < 4; ++d) img.pixels[static_cast<std::size_t>(i * 4 + d)] = c[static_cast<std::size_t>(d)];
        }
        return img;
    };
    auto check_u8 = [&](const char* label, r::Format fmt, std::array<std::uint8_t, 4> c0, std::array<std::uint8_t, 4> c1, int tol, bool check_alpha) {
        const a::Image src = two_colour_u8(c0, c1);
        std::vector<std::uint8_t> enc;
        a::Image back;
        std::string error;
        JAGE_CHECK(a::encode_texture(src, a::TextureRole::Color, fmt, 1, enc, error));
        JAGE_CHECK(a::decode_texture(fmt, 4, 4, enc, back, error));
        int max_err = 0;
        for (int i = 0; i < 16; ++i) {
            const auto& want = (i & 1) == 0 ? c0 : c1;
            for (int d = 0; d < (check_alpha ? 4 : 3); ++d)
                max_err = std::max(max_err, std::abs(static_cast<int>(back.pixels[static_cast<std::size_t>(i * 4 + d)]) - static_cast<int>(want[static_cast<std::size_t>(d)])));
        }
        std::printf("    %s: max channel error %d (tol %d)\n", label, max_err, tol);
        JAGE_CHECK(max_err <= tol);
    };
    // pure red vs pure blue: diff = (+255, 0, -255, 0), orthogonal to (1,1,1,1)
    const std::array<std::uint8_t, 4> red{255, 0, 0, 255}, blue{0, 0, 255, 255};
    // non-axis pair with zero RGB channel sum: diff = (+120, -90, -30, 0)
    const std::array<std::uint8_t, 4> z3a{220, 40, 80, 255}, z3b{100, 130, 110, 255};
    // 4-channel pair with zero RGBA channel sum: diff = (+80, -110, -80, +110)
    const std::array<std::uint8_t, 4> z4a{210, 60, 90, 240}, z4b{130, 170, 170, 130};
    // BC1 (5:6:5 RGB endpoints -> <= 8 per channel)
    check_u8("bc1 red/blue", r::Format::BC1Srgb, red, blue, 8, false);
    check_u8("bc1 zero-sum", r::Format::BC1Srgb, z3a, z3b, 8, false);
    // BC3 (BC1 RGB + BC4 alpha)
    check_u8("bc3 red/blue", r::Format::BC3Srgb, {255, 0, 0, 240}, {0, 0, 255, 60}, 8, true);
    check_u8("bc3 zero-sum", r::Format::BC3Srgb, {220, 40, 80, 220}, {100, 130, 110, 40}, 8, true);
    // BC7 sRGB and Unorm (mode 6: 7-bit + p-bit RGBA endpoints -> exact within <= 2)
    check_u8("bc7srgb red/blue", r::Format::BC7Srgb, red, blue, 2, true);
    check_u8("bc7srgb zero-sum-4d", r::Format::BC7Srgb, z4a, z4b, 2, true);
    check_u8("bc7unorm red/blue", r::Format::BC7Unorm, red, blue, 2, true);
    check_u8("bc7unorm zero-sum-4d", r::Format::BC7Unorm, z4a, z4b, 2, true);
    // BC6H (unsigned HDR half): pure red vs pure blue, and a zero-sum-in-half-domain pair
    auto check_bc6h = [&](const char* label, std::array<float, 3> c0, std::array<float, 3> c1) {
        a::Image hdr;
        hdr.width = 4; hdr.height = 4; hdr.format = a::PixelFormat::RGBA32F; hdr.srgb = false;
        hdr.pixels.resize(16 * 16);
        auto* f = reinterpret_cast<float*>(hdr.pixels.data());
        for (int i = 0; i < 16; ++i) {
            const auto& c = (i & 1) == 0 ? c0 : c1;
            f[i * 4 + 0] = c[0]; f[i * 4 + 1] = c[1]; f[i * 4 + 2] = c[2]; f[i * 4 + 3] = 1.0f;
        }
        std::vector<std::uint8_t> enc;
        a::Image back;
        std::string error;
        JAGE_CHECK(a::encode_texture(hdr, a::TextureRole::Color, r::Format::BC6HFloat, 1, enc, error));
        JAGE_CHECK(a::decode_texture(r::Format::BC6HFloat, 4, 4, enc, back, error) && back.format == a::PixelFormat::RGBA32F);
        const auto* g = reinterpret_cast<const float*>(back.pixels.data());
        double max_abs = 0;
        for (int i = 0; i < 16; ++i) {
            const auto& want = (i & 1) == 0 ? c0 : c1;
            for (int d = 0; d < 3; ++d) max_abs = std::max(max_abs, static_cast<double>(std::fabs(g[i * 4 + d] - want[static_cast<std::size_t>(d)])));
        }
        std::printf("    %s: max abs error %.4f\n", label, max_abs);
        JAGE_CHECK(max_abs < 0.15);
    };
    check_bc6h("bc6h red/blue", {4.0f, 0.0f, 0.0f}, {0.0f, 0.0f, 4.0f});
    check_bc6h("bc6h zero-sum", {4.0f, 1.0f, 2.0f}, {1.0f, 2.0f, 4.0f});
    // red vs blue with 1-LSB green perturbation must not trap power iteration on the tiny green axis
    {
        a::Image noisy = two_colour_u8(red, blue);
        noisy.pixels[1] = 1;
        std::vector<std::uint8_t> enc;
        a::Image back;
        std::string error;
        JAGE_CHECK(a::encode_texture(noisy, a::TextureRole::Color, r::Format::BC7Srgb, 1, enc, error));
        JAGE_CHECK(a::decode_texture(r::Format::BC7Srgb, 4, 4, enc, back, error));
        int max_err = 0;
        for (int i = 0; i < 16; ++i) for (int d = 0; d < 4; ++d)
            max_err = std::max(max_err, std::abs(static_cast<int>(back.pixels[static_cast<std::size_t>(i * 4 + d)]) - static_cast<int>(noisy.pixels[static_cast<std::size_t>(i * 4 + d)])));
        std::printf("    bc7srgb red/blue+1g: max channel error %d (tol 4)\n", max_err);
        JAGE_CHECK(max_err <= 4);
    }
}

namespace {
int bc7_block_mode(const std::uint8_t* blk) noexcept {
    for (int m = 0; m < 8; ++m)
        if ((blk[0] >> m) & 1u) return m;
    return 8;
}
std::uint64_t block_ssd(const std::uint8_t* a_px, const std::uint8_t* b_px, int* max_ch = nullptr) noexcept {
    std::uint64_t sum = 0;
    int mx = 0;
    for (int i = 0; i < 64; ++i) {
        const int d = static_cast<int>(a_px[i]) - static_cast<int>(b_px[i]);
        sum += static_cast<std::uint64_t>(d * d);
        if (std::abs(d) > mx) mx = std::abs(d);
    }
    if (max_ch != nullptr) *max_ch = mx;
    return sum;
}
}  // namespace

// Two colour clusters in one opaque 4x4 block choose a two-subset BC7 mode (1 or 3) at far lower error than mode 6's single line.
JAGE_TEST(bc, bc7_two_colour_clusters_choose_two_subset_mode_below_mode6_error) {
    std::uint8_t blk[64];
    // top half: saturated green gradient; bottom half: saturated orange-red gradient (horizontal split, opaque)
    for (int y = 0; y < 4; ++y) for (int x = 0; x < 4; ++x) {
        std::uint8_t* px = blk + (y * 4 + x) * 4;
        if (y < 2) {
            px[0] = static_cast<std::uint8_t>(20 + x * 20);
            px[1] = static_cast<std::uint8_t>(200 + y * 25);
            px[2] = static_cast<std::uint8_t>(30 + x * 10);
        } else {
            px[0] = static_cast<std::uint8_t>(210 + x * 12);
            px[1] = static_cast<std::uint8_t>(40 + (y - 2) * 30);
            px[2] = static_cast<std::uint8_t>(20 + x * 25);
        }
        px[3] = 255;
    }
    // second block: two crisp 1D colour ramps (top: teal -> lime, bottom: crimson -> gold)
    std::uint8_t blk_crisp[64];
    for (int y = 0; y < 4; ++y) for (int x = 0; x < 4; ++x) {
        std::uint8_t* px = blk_crisp + (y * 4 + x) * 4;
        const int t = y < 2 ? (x + y) : (x + (y - 2));
        if (y < 2) {
            px[0] = static_cast<std::uint8_t>(16 + t * 20);
            px[1] = static_cast<std::uint8_t>(180 + t * 14);
            px[2] = static_cast<std::uint8_t>(190 - t * 28);
        } else {
            px[0] = static_cast<std::uint8_t>(210 + t * 8);
            px[1] = static_cast<std::uint8_t>(32 + t * 34);
            px[2] = static_cast<std::uint8_t>(24 + t * 6);
        }
        px[3] = 255;
    }
    for (int q = 0; q <= 2; ++q) {
        std::uint8_t enc[16], dec[64];
        a::encode_bc7_block(blk, enc, q);
        a::decode_bc7_block(enc, dec);
        const int mode = bc7_block_mode(enc);
        int max_ch = 0;
        const std::uint64_t ssd = block_ssd(blk, dec, &max_ch);
        std::printf("    two-cluster q=%d: mode=%d ssd=%llu max_ch=%d\n", q, mode, static_cast<unsigned long long>(ssd), max_ch);
        JAGE_CHECK(mode == 1 || mode == 3);
        // Mode 6 on this block produces ssd=11466, max_ch=39; two-subset lowers SSD > 3.5x
        JAGE_CHECK(ssd < 4000 && max_ch <= 18);

        a::encode_bc7_block(blk_crisp, enc, q);
        a::decode_bc7_block(enc, dec);
        const int cmode = bc7_block_mode(enc);
        int cmax = 0;
        const std::uint64_t cssd = block_ssd(blk_crisp, dec, &cmax);
        std::printf("    two-cluster-crisp q=%d: mode=%d ssd=%llu max_ch=%d\n", q, cmode, static_cast<unsigned long long>(cssd), cmax);
        JAGE_CHECK(cmode == 1 || cmode == 3);
        JAGE_CHECK(cssd < 1000 && cmax <= 10);
    }
}

// Independent alpha (orthogonal to RGB variation) chooses BC7 mode 5 at far lower error than mode 6.
JAGE_TEST(bc, bc7_independent_alpha_chooses_mode5_below_mode6_error) {
    std::uint8_t blk[64];
    // RGB varies horizontally (red -> blue), alpha varies vertically (20 -> 240): 2D rectangle impossible for a single 4D line
    for (int y = 0; y < 4; ++y) for (int x = 0; x < 4; ++x) {
        std::uint8_t* px = blk + (y * 4 + x) * 4;
        px[0] = static_cast<std::uint8_t>(240 - x * 70);
        px[1] = 24;
        px[2] = static_cast<std::uint8_t>(30 + x * 70);
        px[3] = static_cast<std::uint8_t>(y < 2 ? 20 : 240);
    }
    for (int q = 0; q <= 2; ++q) {
        std::uint8_t enc[16], dec[64];
        a::encode_bc7_block(blk, enc, q);
        a::decode_bc7_block(enc, dec);
        const int mode = bc7_block_mode(enc);
        int max_ch = 0;
        const std::uint64_t ssd = block_ssd(blk, dec, &max_ch);
        std::printf("    indep-alpha q=%d: mode=%d ssd=%llu max_ch=%d\n", q, mode, static_cast<unsigned long long>(ssd), max_ch);
        JAGE_CHECK(mode == 5);
        JAGE_CHECK(ssd < 1000 && max_ch <= 10);
    }
}

// Multi-mode BC7 produces bit-identical bytes across repeated runs at every quality level and handles two-subset RGBA blocks.
JAGE_TEST(bc, bc7_is_deterministic_across_runs_at_every_quality) {
    a::Image img;
    img.width = 16; img.height = 16; img.format = a::PixelFormat::RGBA8; img.srgb = true;
    img.pixels.resize(16 * 16 * 4);
    for (std::uint32_t y = 0; y < 16; ++y) for (std::uint32_t x = 0; x < 16; ++x) {
        std::uint8_t* px = img.pixels.data() + (y * 16 + x) * 4;
        const bool right = x >= 8, bottom = y >= 8;
        if (!right && !bottom) {
            // two-subset opaque block
            const bool hi = ((x % 4) + (y % 4)) >= 3;
            px[0] = hi ? 230 : 30; px[1] = hi ? 70 : 210; px[2] = hi ? 40 : 60; px[3] = 255;
        } else if (right && !bottom) {
            // independent alpha block
            px[0] = static_cast<std::uint8_t>(20 + (x % 4) * 75); px[1] = 40; px[2] = static_cast<std::uint8_t>(240 - (x % 4) * 70);
            px[3] = static_cast<std::uint8_t>(15 + (y % 4) * 75);
        } else if (!right && bottom) {
            // two-subset varying-alpha block (mode 7 candidate)
            const bool top = (y % 4) < 2;
            px[0] = top ? 240 : 20; px[1] = top ? 200 : 180; px[2] = top ? 20 : 230;
            px[3] = static_cast<std::uint8_t>(top ? 40 + (x % 4) * 20 : 180 + (x % 4) * 20);
        } else {
            // smooth gradient block (mode 6 candidate)
            px[0] = static_cast<std::uint8_t>(x * 16); px[1] = static_cast<std::uint8_t>(y * 16); px[2] = 128; px[3] = 255;
        }
    }
    for (int q = 0; q <= 2; ++q) {
        std::vector<std::uint8_t> a_enc, b_enc;
        std::string err;
        JAGE_CHECK(a::encode_texture(img, a::TextureRole::Color, r::Format::BC7Srgb, q, a_enc, err));
        JAGE_CHECK(a::encode_texture(img, a::TextureRole::Color, r::Format::BC7Srgb, q, b_enc, err));
        JAGE_CHECK(a_enc == b_enc);
        a::Image dec;
        JAGE_CHECK(a::decode_texture(r::Format::BC7Srgb, img.width, img.height, a_enc, dec, err));
        JAGE_CHECK(a::psnr(img, dec) > 34.0);
    }
}

// Two-cluster RGBA block with varying alpha in both subsets chooses BC7 mode 7 below mode 6 error.
JAGE_TEST(bc, bc7_two_cluster_rgba_chooses_mode7_below_mode6_error) {
    std::uint8_t blk[64];
    for (int y = 0; y < 4; ++y) for (int x = 0; x < 4; ++x) {
        std::uint8_t* px = blk + (y * 4 + x) * 4;
        if (y < 2) {
            px[0] = static_cast<std::uint8_t>(220 - x * 12);
            px[1] = static_cast<std::uint8_t>(30 + x * 8);
            px[2] = static_cast<std::uint8_t>(20 + x * 6);
            px[3] = static_cast<std::uint8_t>(30 + x * 35);
        } else {
            px[0] = static_cast<std::uint8_t>(20 + x * 8);
            px[1] = static_cast<std::uint8_t>(210 - x * 14);
            px[2] = static_cast<std::uint8_t>(230 - x * 10);
            px[3] = static_cast<std::uint8_t>(240 - x * 35);
        }
    }
    for (int q = 0; q <= 2; ++q) {
        std::uint8_t enc[16], dec[64];
        a::encode_bc7_block(blk, enc, q);
        a::decode_bc7_block(enc, dec);
        const int mode = bc7_block_mode(enc);
        int max_ch = 0;
        const std::uint64_t ssd = block_ssd(blk, dec, &max_ch);
        std::printf("    two-cluster-rgba q=%d: mode=%d ssd=%llu max_ch=%d\n", q, mode, static_cast<unsigned long long>(ssd), max_ch);
        JAGE_CHECK(mode == 7);
        JAGE_CHECK(ssd < 2500 && max_ch <= 16);
    }
}

// Known-answer BC7 blocks from the format bit layout across all eight modes, reserved mode 8, anchors 2/6/8/15 and both p-bit values.
JAGE_TEST(bc, bc7_known_answer_blocks_pin_all_eight_modes_anchors_and_pbits) {
    struct Vector {
        const char* name;
        std::array<std::uint8_t, 16> block;
        std::array<std::uint8_t, 64> expected;
    };
    static constexpr Vector kVectors[] = {
        {"mode0_p14_a3_15", {0x3Du,0x7Cu,0xB8u,0x56u,0x5Au,0xE9u,0xE1u,0x43u,0xDCu,0xD2u,0xAAu,0xC0u,0xE1u,0x55u,0xCCu,0x21u}, {47,60,216,255,176,169,87,255,57,173,41,255,57,173,41,255,208,195,55,255,77,158,68,255,139,111,151,255,181,0,148,255,97,143,94,255,158,96,178,255,90,255,107,255,128,147,124,255,178,81,204,255,103,219,113,255,143,108,131,255,90,255,107,255}},
        {"mode1_p0_a15_p01", {0x02u,0x04u,0xCFu,0xD0u,0x37u,0x42u,0xB1u,0x8Au,0xACu,0x1Bu,0xEAu,0xA1u,0x3Au,0xE3u,0xA1u,0x7Au}, {79,168,85,255,209,59,178,255,118,123,147,255,50,82,235,255,178,85,156,255,79,168,85,255,211,179,26,255,143,138,114,255,48,194,63,255,209,59,178,255,118,123,147,255,50,82,235,255,178,85,156,255,79,168,85,255,211,179,26,255,73,96,206,255}},
        {"mode1_p17_a2_p10", {0x46u,0x04u,0xCFu,0xD0u,0x37u,0x42u,0xB1u,0x8Au,0xACu,0x1Bu,0x69u,0x50u,0x9Du,0xF1u,0x50u,0x9Du}, {81,170,87,255,186,163,53,255,48,80,233,255,48,80,233,255,180,87,158,255,81,170,87,255,243,34,203,255,141,136,112,255,50,196,65,255,211,61,180,255,113,143,110,255,18,223,42,255,180,87,158,255,81,170,87,255,243,34,203,255,148,114,135,255}},
        {"mode1_p34_a6_p01", {0x8Au,0x04u,0xCFu,0xD0u,0x37u,0x42u,0xB1u,0x8Au,0xACu,0x1Bu,0xEAu,0xA1u,0x82u,0xF1u,0x50u,0x9Du}, {79,168,85,255,188,165,55,255,111,141,108,255,50,82,235,255,166,152,85,255,79,168,85,255,50,82,235,255,146,112,133,255,48,194,63,255,188,165,55,255,111,141,108,255,50,82,235,255,166,152,85,255,79,168,85,255,211,179,26,255,146,112,133,255}},
        {"mode1_p18_a8_p11", {0x4Au,0x04u,0xCFu,0xD0u,0x37u,0x42u,0xB1u,0x8Au,0xACu,0x1Bu,0xEBu,0xA1u,0x3Au,0xF5u,0x50u,0x9Du}, {81,170,87,255,211,61,180,255,113,143,110,255,18,223,42,255,180,87,158,255,81,170,87,255,243,34,203,255,148,114,135,255,95,109,176,255,211,61,180,255,113,143,110,255,18,223,42,255,166,152,85,255,95,109,176,255,211,179,26,255,148,114,135,255}},
        {"mode2_p38_a8_9", {0x34u,0x45u,0x3Fu,0x79u,0xD1u,0x4Du,0xE6u,0xF0u,0xA1u,0x60u,0x8Eu,0xC4u,0xE7u,0xE4u,0x38u,0x39u}, {16,222,41,255,157,67,120,255,165,8,255,255,16,222,41,255,115,169,94,255,166,95,146,255,206,24,66,255,90,247,16,255,57,156,231,255,115,169,94,255,239,33,198,255,57,156,231,255,89,160,93,255,157,67,120,255,165,8,255,255,16,222,41,255}},
        {"mode3_p21_a8_p0110", {0x58u,0x29u,0xECu,0x18u,0x33u,0x1Cu,0x82u,0xE2u,0x4Au,0xC8u,0x78u,0x86u,0x65u,0x63u,0xB3u,0xB1u}, {91,161,90,255,20,224,36,255,237,33,201,255,166,96,147,255,100,115,170,255,20,224,36,255,237,33,201,255,166,96,147,255,100,115,170,255,49,81,241,255,237,33,201,255,166,96,147,255,100,115,170,255,49,81,241,255,204,184,24,255,166,96,147,255}},
        {"mode3_p34_a6_p1001", {0x28u,0x2Au,0xECu,0x18u,0x33u,0x1Cu,0x82u,0xE2u,0x4Au,0xC8u,0x78u,0x46u,0x66u,0xA3u,0xB1u,0xB1u}, {92,162,90,255,48,80,240,255,236,32,200,255,153,151,96,255,100,114,169,255,21,225,37,255,100,114,169,255,165,95,147,255,92,162,90,255,48,80,240,255,236,32,200,255,153,151,96,255,100,114,169,255,21,225,37,255,205,185,25,255,165,95,147,255}},
        {"mode4_r1_i0", {0x30u,0x83u,0xE7u,0x72u,0xBAu,0xA1u,0x9Fu,0x9Cu,0x9Cu,0x9Cu,0xE4u,0x55u,0xCCu,0xE1u,0x55u,0xCCu}, {83,152,117,92,146,41,239,231,235,206,57,24,83,152,117,92,176,95,179,163,24,41,239,231,113,206,57,24,205,152,117,92,54,95,179,163,146,41,239,231,235,206,57,24,83,152,117,92,176,95,179,163,24,41,239,231,113,206,57,24,205,152,117,92}},
        {"mode4_r2_i1", {0xD0u,0x83u,0xE7u,0x72u,0xBAu,0xA1u,0x9Fu,0x9Cu,0x9Cu,0x9Cu,0xE4u,0x55u,0xCCu,0xE1u,0x55u,0xCCu}, {82,93,108,160,144,235,162,111,231,24,239,41,82,93,108,160,173,166,188,87,24,235,57,206,111,24,134,136,202,93,213,64,53,166,83,183,144,235,162,111,231,24,239,41,82,93,108,160,173,166,188,87,24,235,57,206,111,24,134,136,202,93,213,64}},
        {"mode5_r0", {0x20u,0x08u,0xBCu,0xDBu,0x61u,0x11u,0x53u,0xACu,0x77u,0x72u,0x72u,0x72u,0xDCu,0xDDu,0xDDu,0xDDu}, {90,158,94,20,167,91,147,235,241,28,197,91,16,221,44,235,90,158,94,91,167,91,147,235,241,28,197,91,16,221,44,235,90,158,94,91,167,91,147,235,241,28,197,91,16,221,44,235,90,158,94,91,167,91,147,235,241,28,197,91,16,221,44,235}},
        {"mode5_r3", {0xE0u,0x08u,0xBCu,0xDBu,0x61u,0x11u,0x53u,0xACu,0x77u,0x72u,0x72u,0x72u,0xDCu,0xDDu,0xDDu,0xDDu}, {90,158,20,94,167,91,235,147,241,28,91,197,16,221,235,44,90,158,91,94,167,91,235,147,241,28,91,197,16,221,235,44,90,158,91,94,167,91,235,147,241,28,91,197,16,221,235,44,90,158,91,94,167,91,235,147,241,28,91,197,16,221,235,44}},
        {"mode6_p01", {0xC0u,0xC4u,0x3Du,0xFDu,0xA0u,0xC0u,0x3Du,0x7Cu,0x8Bu,0x2Du,0xC7u,0x61u,0x0Bu,0xA5u,0x4Fu,0xE9u}, {91,151,101,122,135,115,138,160,208,56,199,222,49,185,66,87,122,126,127,149,194,67,187,211,32,199,52,72,108,137,115,137,180,79,176,199,18,210,40,60,91,151,101,122,166,90,164,187,239,31,225,249,77,162,89,110,149,104,150,172,225,42,213,237}},
        {"mode7_p19_a2_p1001", {0x80u,0x93u,0xE8u,0x46u,0xF3u,0xA1u,0x2Cu,0xC9u,0x3Eu,0x94u,0x8Du,0x4Fu,0x7Eu,0x4Eu,0x4Eu,0x4Eu}, {91,163,91,101,215,182,12,60,103,114,167,151,103,114,167,151,164,92,148,162,235,24,203,219,48,81,243,195,103,114,167,151,164,92,148,162,235,24,203,219,20,231,36,44,103,114,167,151,164,92,148,162,235,24,203,219,20,231,36,44,91,163,91,101}},
        {"mode7_p50_a6_p0110", {0x80u,0xB2u,0xE8u,0x46u,0xF3u,0xA1u,0x2Cu,0xC9u,0x3Eu,0x94u,0x8Du,0x8Fu,0x9Du,0x7Cu,0x4Eu,0x4Eu}, {89,162,89,100,239,28,207,223,16,227,32,40,89,162,89,100,166,93,150,163,239,28,207,223,104,116,169,152,89,162,89,100,166,93,150,163,211,178,8,56,52,85,247,199,104,116,169,152,166,93,150,163,239,28,207,223,52,85,247,199,89,162,89,100}},
        {"mode8_reserved", {0x00u,0x00u,0x00u,0x00u,0x00u,0x00u,0x00u,0x00u,0x00u,0x00u,0x00u,0x00u,0x00u,0x00u,0x00u,0x00u}, {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0}},
    };
    for (const Vector& v : kVectors) {
        std::array<std::uint8_t, 64> got{};
        a::decode_bc7_block(v.block.data(), got.data());
        int diffs = 0;
        for (std::size_t i = 0; i < 64; ++i)
            if (got[i] != v.expected[i]) ++diffs;
        if (diffs != 0) std::printf("    known-answer %s: %d differing bytes\n", v.name, diffs);
        JAGE_CHECK(diffs == 0);
    }
}

// The BC7 encoder emits only Modes 1, 3, 5, 6 and 7, never reserved mode 8 (byte 0 == 0), at every quality and on flat, noisy and clustered blocks.
JAGE_TEST(bc, bc7_encoder_never_emits_the_reserved_mode) {
    a::Image img;
    img.width = 64;
    img.height = 64;
    img.format = a::PixelFormat::RGBA8;
    img.pixels.resize(64u * 64u * 4u);
    std::uint32_t s = 0x5EEDu;
    auto next = [&s]() { s = s * 1664525u + 1013904223u; return static_cast<std::uint8_t>(s >> 24); };
    for (std::uint32_t b = 0; b < 256; ++b) {
        const std::uint8_t c0[4] = {next(), next(), next(), next()}, c1[4] = {next(), next(), next(), next()};
        for (std::uint32_t t = 0; t < 16; ++t) {
            std::uint8_t* px = img.pixels.data() + (((b / 16) * 4 + t / 4) * 64 + (b % 16) * 4 + t % 4) * 4;
            const std::uint8_t* c = (t % 4) < 2 ? c0 : c1;
            switch (b % 8) {
                case 0: px[0] = px[1] = px[2] = px[3] = 0; break;
                case 1: px[0] = px[1] = px[2] = 0; px[3] = 255; break;
                case 2: px[0] = px[1] = px[2] = 255; px[3] = static_cast<std::uint8_t>((b & 8u) != 0u ? 0 : 255); break;
                case 3: for (int k = 0; k < 4; ++k) px[k] = next(); break;
                case 4: for (int k = 0; k < 3; ++k) px[k] = next(); px[3] = 255; break;
                case 5: std::memcpy(px, c, 3); px[3] = 255; break;
                case 6: std::memcpy(px, c, 4); break;
                default: for (int k = 0; k < 4; ++k) px[k] = static_cast<std::uint8_t>(c0[k] + t * static_cast<std::uint32_t>(k + 3)); break;
            }
        }
    }
    for (int q = 0; q <= 2; ++q) {
        std::vector<std::uint8_t> enc;
        std::string error;
        JAGE_CHECK(a::encode_texture(img, a::TextureRole::Mask, r::Format::BC7Unorm, q, enc, error));
        JAGE_CHECK(enc.size() == 256u * 16u);
        std::array<int, 9> modes{};
        for (std::size_t i = 0; i + 16 <= enc.size(); i += 16) ++modes[static_cast<std::size_t>(bc7_block_mode(enc.data() + i))];
        std::printf("    q=%d modes 1/3/5/6/7: %d/%d/%d/%d/%d, others %d\n", q, modes[1], modes[3], modes[5], modes[6], modes[7], modes[0] + modes[2] + modes[4] + modes[8]);
        JAGE_CHECK(modes[8] == 0 && modes[0] == 0 && modes[2] == 0 && modes[4] == 0);
    }
}

// Parallel encode_texture over block rows matches serial output byte-for-byte (also nested inside worker lanes) and distinguishes q=1 from q=2.
JAGE_TEST(bc, bc7_parallel_encode_matches_serial_byte_for_byte) {
    a::Image img;
    img.width = 64;
    img.height = 64;
    img.format = a::PixelFormat::RGBA8;
    img.srgb = true;
    img.pixels.resize(64u * 64u * 4u);
    for (std::uint32_t y = 0; y < 64; ++y) for (std::uint32_t x = 0; x < 64; ++x) {
        std::uint8_t* px = img.pixels.data() + (y * 64 + x) * 4;
        const std::uint32_t h = (x * 73856093u) ^ (y * 19349663u);
        const bool right = x >= 32, bottom = y >= 32;
        if (!right && !bottom) {
            const bool hi = ((x % 4) + (y % 4)) >= 3;
            px[0] = static_cast<std::uint8_t>(hi ? 220 - (h & 31u) : 25 + (h & 31u));
            px[1] = static_cast<std::uint8_t>(hi ? 60 + ((h >> 5) & 31u) : 200 - ((h >> 5) & 31u));
            px[2] = static_cast<std::uint8_t>(40 + ((h >> 10) & 63u));
            px[3] = 255;
        } else if (right && !bottom) {
            px[0] = static_cast<std::uint8_t>(20 + (x % 4) * 70);
            px[1] = static_cast<std::uint8_t>(30 + ((h >> 4) & 31u));
            px[2] = static_cast<std::uint8_t>(235 - (x % 4) * 65);
            px[3] = static_cast<std::uint8_t>(15 + (y % 4) * 75);
        } else if (!right && bottom) {
            const bool top = (y % 4) < 2;
            px[0] = static_cast<std::uint8_t>(top ? 235 - (h & 31u) : 20 + (h & 31u));
            px[1] = static_cast<std::uint8_t>(top ? 190 - ((h >> 6) & 31u) : 175 + ((h >> 6) & 31u));
            px[2] = static_cast<std::uint8_t>(top ? 25 + ((h >> 12) & 31u) : 220 - ((h >> 12) & 31u));
            px[3] = static_cast<std::uint8_t>(top ? 35 + (x % 4) * 25 : 175 + (x % 4) * 25);
        } else {
            px[0] = static_cast<std::uint8_t>(x * 4);
            px[1] = static_cast<std::uint8_t>(y * 4);
            px[2] = static_cast<std::uint8_t>(128 + ((h >> 8) & 15u));
            px[3] = 255;
        }
    }
    const bool was_started = jage::jobs::started();
    if (was_started) jage::jobs::stop();
    std::array<std::vector<std::uint8_t>, 3> serial_enc;
    std::string err;
    for (int q = 0; q <= 2; ++q) {
        JAGE_CHECK(a::encode_texture(img, a::TextureRole::Color, r::Format::BC7Srgb, q, serial_enc[static_cast<std::size_t>(q)], err));
    }
    jage::jobs::start(4);
    std::uint64_t pool_jobs = 0;
    for (int q = 0; q <= 2; ++q) {
        std::vector<std::uint8_t> pool_enc;
        const jage::jobs::Stats before = jage::jobs::stats();
        JAGE_CHECK(a::encode_texture(img, a::TextureRole::Color, r::Format::BC7Srgb, q, pool_enc, err));
        const jage::jobs::Stats after = jage::jobs::stats();
        JAGE_CHECK(after.taken > before.taken);
        pool_jobs += after.taken - before.taken;
        JAGE_CHECK(pool_enc == serial_enc[static_cast<std::size_t>(q)]);
    }
    // Nested inside busy pool lanes (as prederive_textures runs): must not deadlock and must match serial byte-for-byte.
    std::array<std::vector<std::uint8_t>, 4> nested_enc;
    std::array<bool, 4> nested_ok{};
    jage::jobs::Counter done;
    for (std::size_t lane = 0; lane < 4; ++lane) {
        jage::jobs::run(jage::jobs::JobDesc{"bc7-nested", "assets", [&, lane] {
            std::string lerr;
            nested_ok[lane] = a::encode_texture(img, a::TextureRole::Color, r::Format::BC7Srgb, 1, nested_enc[lane], lerr);
        }, &done});
    }
    jage::jobs::wait(done);
    for (std::size_t lane = 0; lane < 4; ++lane) JAGE_CHECK(nested_ok[lane] && nested_enc[lane] == serial_enc[1]);

    // High (q=2) searches more candidates than Normal (q=1) and lowers error on multi-cluster noisy input.
    JAGE_CHECK(serial_enc[1] != serial_enc[2]);
    a::Image dec1, dec2;
    JAGE_CHECK(a::decode_texture(r::Format::BC7Srgb, img.width, img.height, serial_enc[1], dec1, err));
    JAGE_CHECK(a::decode_texture(r::Format::BC7Srgb, img.width, img.height, serial_enc[2], dec2, err));
    const double p1 = a::psnr(img, dec1), p2 = a::psnr(img, dec2);
    std::printf("    parallel-vs-serial 64x64: q1_psnr=%.2f dB q2_psnr=%.2f dB pool_jobs=%llu (0 diffs across pool & nested)\n",
                p1, p2, static_cast<unsigned long long>(pool_jobs));
    JAGE_CHECK(p2 >= p1);

    jage::jobs::stop();
    if (was_started) jage::jobs::start();
}

namespace {
// Reference Mode 6 encoder matching the single-mode baseline bit-for-bit to verify multi-mode never regresses any block.
void encode_bc7_mode6_baseline(const std::uint8_t* rgba, std::uint8_t* out, int quality) {
    static constexpr std::uint8_t kW4[16] = {0, 4, 9, 13, 17, 21, 26, 30, 34, 38, 43, 47, 51, 55, 60, 64};
    auto interp = [](int a0, int b0, int w) { return (a0 * (64 - w) + b0 * w + 32) >> 6; };
    auto expand7 = [](int v, int pb) { return static_cast<std::uint8_t>((v << 1) | pb); };
    float pts[64];
    for (int i = 0; i < 64; ++i) pts[i] = rgba[i];
    float mean[4] = {}, bmin[4] = {}, bmax[4] = {};
    for (int d = 0; d < 4; ++d) bmin[d] = bmax[d] = pts[d];
    for (int i = 0; i < 16; ++i) for (int d = 0; d < 4; ++d) {
        const float v = pts[i * 4 + d];
        mean[d] += v; bmin[d] = std::min(bmin[d], v); bmax[d] = std::max(bmax[d], v);
    }
    for (int d = 0; d < 4; ++d) mean[d] /= 16.0f;
    float cov[16] = {};
    for (int i = 0; i < 16; ++i) for (int a0 = 0; a0 < 4; ++a0) for (int b0 = 0; b0 < 4; ++b0)
        cov[a0 * 4 + b0] += (pts[i * 4 + a0] - mean[a0]) * (pts[i * 4 + b0] - mean[b0]);
    float ext[4] = {}, ext_sq = 0;
    for (int d = 0; d < 4; ++d) { ext[d] = bmax[d] - bmin[d]; ext_sq += ext[d] * ext[d]; }
    int best_d = 0;
    for (int d = 1; d < 4; ++d) if (cov[d * 4 + d] > cov[best_d * 4 + best_d]) best_d = d;
    float ext_rayleigh = -1.0f;
    if (ext_sq >= 1e-16f) {
        float c_ext = 0;
        for (int a0 = 0; a0 < 4; ++a0) for (int b0 = 0; b0 < 4; ++b0) c_ext += ext[a0] * cov[a0 * 4 + b0] * ext[b0];
        ext_rayleigh = c_ext / ext_sq;
    }
    float dir[4] = {};
    if (ext_rayleigh > cov[best_d * 4 + best_d] && ext_rayleigh >= 1e-8f) {
        const float elen = std::sqrt(ext_sq);
        for (int d = 0; d < 4; ++d) dir[d] = ext[d] / elen;
    } else dir[best_d] = 1.0f;
    for (int it = 0; it < 8; ++it) {
        float nd[4] = {};
        for (int a0 = 0; a0 < 4; ++a0) for (int b0 = 0; b0 < 4; ++b0) nd[a0] += cov[a0 * 4 + b0] * dir[b0];
        float len = 0;
        for (int d = 0; d < 4; ++d) len += nd[d] * nd[d];
        len = std::sqrt(len);
        if (len < 1e-8f) break;
        for (int d = 0; d < 4; ++d) dir[d] = nd[d] / len;
    }
    float tmin = 1e9f, tmax = -1e9f;
    for (int i = 0; i < 16; ++i) {
        float t = 0;
        for (int d = 0; d < 4; ++d) t += (pts[i * 4 + d] - mean[d]) * dir[d];
        tmin = std::min(tmin, t); tmax = std::max(tmax, t);
    }
    float lo[4], hi[4], best_lo[4], best_hi[4], best_total = 1e30f;
    for (int d = 0; d < 4; ++d) { lo[d] = best_lo[d] = mean[d] + dir[d] * tmin; hi[d] = best_hi[d] = mean[d] + dir[d] * tmax; }
    std::uint8_t idx[16] = {};
    const int iterations = quality >= 2 ? 8 : quality == 1 ? 4 : 2;
    for (int it = 0; it <= iterations; ++it) {
        float total = 0;
        for (int i = 0; i < 16; ++i) {
            float best = 1e30f; int bi = 0;
            for (int k = 0; k < 16; ++k) {
                float e = 0;
                for (int d = 0; d < 4; ++d) { const float p0 = lo[d] + (hi[d] - lo[d]) * static_cast<float>(kW4[k]) / 64.0f; const float diff = p0 - pts[i * 4 + d]; e += diff * diff; }
                if (e < best) { best = e; bi = k; }
            }
            idx[i] = static_cast<std::uint8_t>(bi); total += best;
        }
        if (total < best_total) { best_total = total; for (int d = 0; d < 4; ++d) { best_lo[d] = lo[d]; best_hi[d] = hi[d]; } }
        if (it == iterations) break;
        float a00 = 0, a01 = 0, a11 = 0, bx[4] = {}, by[4] = {};
        for (int i = 0; i < 16; ++i) {
            const float w = static_cast<float>(kW4[idx[i]]) / 64.0f, u = 1.0f - w;
            a00 += u * u; a01 += u * w; a11 += w * w;
            for (int d = 0; d < 4; ++d) { bx[d] += u * pts[i * 4 + d]; by[d] += w * pts[i * 4 + d]; }
        }
        const float det = a00 * a11 - a01 * a01;
        if (std::fabs(det) < 1e-6f) break;
        for (int d = 0; d < 4; ++d) {
            lo[d] = std::clamp((a11 * bx[d] - a01 * by[d]) / det, 0.0f, 255.0f);
            hi[d] = std::clamp((a00 * by[d] - a01 * bx[d]) / det, 0.0f, 255.0f);
        }
    }
    int e[2][4], pb[2];
    for (int ep = 0; ep < 2; ++ep) {
        const float* src = ep == 0 ? best_lo : best_hi;
        int best_err = 1 << 30;
        for (int pbit = 0; pbit < 2; ++pbit) {
            int cand[4], err = 0;
            for (int d = 0; d < 4; ++d) {
                const int target = static_cast<int>(jage::core::saturate_cast<long>(std::round(src[d])));
                const int q = std::clamp((target - pbit) >> 1, 0, 127);
                int bestq = q, beste = 1 << 30;
                for (int dq = -1; dq <= 1; ++dq) {
                    const int qq = std::clamp(q + dq, 0, 127);
                    const int er = std::abs(static_cast<int>(expand7(qq, pbit)) - target);
                    if (er < beste) { beste = er; bestq = qq; }
                }
                cand[d] = bestq; err += beste * beste;
            }
            if (err < best_err) { best_err = err; pb[ep] = pbit; for (int d = 0; d < 4; ++d) e[ep][d] = cand[d]; }
        }
    }
    int pal[16][4];
    for (int k = 0; k < 16; ++k) for (int d = 0; d < 4; ++d) pal[k][d] = interp(expand7(e[0][d], pb[0]), expand7(e[1][d], pb[1]), kW4[k]);
    for (int i = 0; i < 16; ++i) {
        int best = 0, be = 1 << 30;
        for (int k = 0; k < 16; ++k) {
            int er = 0;
            for (int d = 0; d < 4; ++d) { const int diff = pal[k][d] - rgba[i * 4 + d]; er += diff * diff; }
            if (er < be) { be = er; best = k; }
        }
        idx[i] = static_cast<std::uint8_t>(best);
    }
    if (idx[0] >= 8) {
        std::swap(e[0], e[1]); std::swap(pb[0], pb[1]);
        for (int i = 0; i < 16; ++i) idx[i] = static_cast<std::uint8_t>(15 - idx[i]);
    }
    std::memset(out, 0, 16);
    int pos = 0;
    auto put = [&](std::uint32_t v, int n) { for (int i = 0; i < n; ++i, ++pos) if ((v >> i) & 1u) out[pos >> 3] |= static_cast<std::uint8_t>(1u << (pos & 7)); };
    put(1u << 6, 7);
    for (int d = 0; d < 4; ++d) { put(static_cast<std::uint32_t>(e[0][d]), 7); put(static_cast<std::uint32_t>(e[1][d]), 7); }
    put(static_cast<std::uint32_t>(pb[0]), 1); put(static_cast<std::uint32_t>(pb[1]), 1);
    put(idx[0], 3);
    for (int i = 1; i < 16; ++i) put(idx[i], 4);
}
}  // namespace

// No block of the seven tree fixtures decodes worse than Mode 6 alone at q=0..2.
JAGE_TEST(bc, bc7_never_decodes_worse_than_mode6_on_tree_fixtures) {
    std::string fixtures;
    JAGE_CHECK(p::get_env("JAGE_ASSETS_FIXTURES", fixtures));
    if (fixtures.empty()) return;
    const std::string root = p::normalize(p::join(fixtures, "../../../.."));
    static constexpr const char* kFixtures[7] = {
        "engine/platform/icon/png/jage-256.png",
        "engine/assets/tests/fixtures/tiff/rgb8_lzw_noise.tif.png",
        "engine/vfx/tests/effects/content/textures/spark-streak.png",
        "engine/vfx/tests/effects/content/textures/water-droplet.png",
        "engine/vfx/tests/effects/content/textures/water-droplet-normal.png",
        "engine/assets/tests/fixtures/sky-strip.png",
        "engine/assets/tests/fixtures/rgba8.png",
    };
    std::size_t total_blocks = 0, worse_blocks = 0;
    for (const char* rel : kFixtures) {
        std::vector<std::uint8_t> bytes;
        a::Image img;
        std::string err;
        JAGE_CHECK(p::read_file(p::join(root, rel), bytes) && a::decode_image_rgba8(bytes, img, err));
        const std::uint32_t bw = (img.width + 3) / 4, bh = (img.height + 3) / 4;
        for (int q = 0; q <= 2; ++q) {
            for (std::uint32_t by = 0; by < bh; ++by) for (std::uint32_t bx = 0; bx < bw; ++bx) {
                std::uint8_t blk[64], enc_m6[16], enc_new[16], dec_m6[64], dec_new[64];
                for (std::uint32_t y = 0; y < 4; ++y) for (std::uint32_t x = 0; x < 4; ++x) {
                    const std::uint32_t sx = std::min(img.width - 1, bx * 4 + x), sy = std::min(img.height - 1, by * 4 + y);
                    std::memcpy(blk + (y * 4 + x) * 4, img.pixels.data() + (static_cast<std::size_t>(sy) * img.width + sx) * 4, 4);
                }
                encode_bc7_mode6_baseline(blk, enc_m6, q);
                a::encode_bc7_block(blk, enc_new, q);
                a::decode_bc7_block(enc_m6, dec_m6);
                a::decode_bc7_block(enc_new, dec_new);
                const std::uint64_t m6_ssd = block_ssd(blk, dec_m6), new_ssd = block_ssd(blk, dec_new);
                ++total_blocks;
                if (new_ssd > m6_ssd) {
                    ++worse_blocks;
                    if (worse_blocks <= 5) std::printf("    worse block %s q=%d (%u,%u): m6=%llu new=%llu\n", rel, q, bx, by, static_cast<unsigned long long>(m6_ssd), static_cast<unsigned long long>(new_ssd));
                }
            }
        }
    }
    std::printf("    7 fixtures x 3 qualities: %zu blocks checked, %zu worse than Mode 6\n", total_blocks, worse_blocks);
    JAGE_CHECK(total_blocks == 7096u * 3u && worse_blocks == 0);
}

namespace {
// an RGBA8 image from rows of texels
a::Image texels(std::uint32_t w, std::uint32_t h, bool srgb, const std::vector<std::array<std::uint8_t, 4>>& px) {
    a::Image img;
    img.width = w; img.height = h; img.format = a::PixelFormat::RGBA8; img.srgb = srgb;
    for (const auto& t : px) img.pixels.insert(img.pixels.end(), t.begin(), t.end());
    return img;
}
}  // namespace

JAGE_TEST(mips, chain_sizes_max_size_and_generate_mipmap_off) {
    const a::Image img = gradient(32, 16);
    const std::vector<a::Image> mips = a::build_mips(img, a::TextureRole::Color, 0);
    JAGE_CHECK(mips.size() == 6 && mips[0].width == 32 && mips[5].width == 1 && mips[5].height == 1 && mips[1].width == 16 && mips[1].height == 8);
    JAGE_CHECK(mips[0].pixels == img.pixels);  // mip 0 is the source as it is
    JAGE_CHECK(a::build_mips(img, a::TextureRole::Color, 8).front().width == 8);  // Max Size halves with the same filter
    a::MipSettings off;
    off.enabled = false;
    JAGE_CHECK(a::build_mips(img, a::TextureRole::Color, 0, off).size() == 1);
    // odd sides halve to the floor at their own ratio (7x5, 3x2, 1x1); weights sum to one, so a flat image stays flat
    std::vector<std::array<std::uint8_t, 4>> flat(35, {90, 160, 30, 200});
    const std::vector<a::Image> odd = a::build_mips(texels(7, 5, true, flat), a::TextureRole::Color, 0);
    JAGE_CHECK(odd.size() == 3 && odd[1].width == 3 && odd[1].height == 2 && odd[2].width == 1 && odd[2].height == 1);
    for (const a::Image& m : odd) for (std::size_t i = 0; i < m.pixels.size(); i += 4) JAGE_CHECK(m.pixels[i] == 90 && m.pixels[i + 1] == 160 && m.pixels[i + 2] == 30 && m.pixels[i + 3] == 200);
}

JAGE_TEST(mips, deterministic_bytes_pinned) {
    // every option at once on an sRGB image with alpha, then the defaults and clamped edges; the bytes are the same on every platform
    a::Image img = gradient(64, 48);
    a::MipSettings s;
    s.preserve_coverage = true;
    s.alpha_cutoff = 0.4f;
    s.border = true;
    s.fade_out = true;
    s.alpha_transparency = true;
    std::vector<std::uint8_t> all;
    for (const a::Image& m : a::build_mips(img, a::TextureRole::Color, 0, s)) all.insert(all.end(), m.pixels.begin(), m.pixels.end());
    for (const a::Image& m : a::build_mips(img, a::TextureRole::Color, 0)) all.insert(all.end(), m.pixels.begin(), m.pixels.end());
    a::MipSettings edges;
    edges.edge_u = a::TextureWrap::Clamp; edges.edge_v = a::TextureWrap::Mirror;
    for (const a::Image& m : a::build_mips(gradient(37, 23), a::TextureRole::Normal, 16, edges)) all.insert(all.end(), m.pixels.begin(), m.pixels.end());
    const std::string hex = jage::core::sha256(all).hex();
    if (hex != kPinnedMipHash) std::printf("    mip chain hash %s\n", hex.c_str());
    JAGE_CHECK(hex == kPinnedMipHash);
}

// Pixel art: a smaller level takes the colour most of its four texels have, the darker one on a tie, so no colour comes that was not there.
JAGE_TEST(mips, pixel_art_levels_hold_the_most_frequent_colour_and_no_new_one) {
    using Texel = std::array<std::uint8_t, 4>;
    const auto at = [](const a::Image& m, std::size_t i) { Texel t{}; std::copy_n(m.pixels.begin() + static_cast<std::ptrdiff_t>(i * 4), 4, t.begin()); return t; };
    a::MipSettings s;
    s.pixels = true;

    // ten colours: every level holds those only, which the filter does not
    const std::array<Texel, 10> ten{{{200, 20, 20, 255}, {20, 180, 20, 255}, {20, 20, 180, 255}, {240, 240, 250, 255}, {10, 12, 14, 255},
                                     {230, 200, 30, 255}, {30, 200, 220, 255}, {190, 40, 200, 255}, {120, 120, 120, 255}, {250, 130, 10, 128}}};
    std::vector<Texel> px;
    for (std::uint32_t y = 0; y < 40; ++y)
        for (std::uint32_t x = 0; x < 40; ++x) px.push_back(ten[(x / 3 + 7 * (y / 3)) % ten.size()]);
    const a::Image picture = texels(40, 40, true, px);
    const auto only_ten = [&](const std::vector<a::Image>& chain) {
        for (const a::Image& m : chain)
            for (std::size_t i = 0; i < m.pixels.size() / 4; ++i)
                if (std::find(ten.begin(), ten.end(), at(m, i)) == ten.end()) return false;
        return true;
    };
    const std::vector<a::Image> kept = a::build_mips(picture, a::TextureRole::Color, 0, s);
    JAGE_CHECK(kept.size() == 6 && kept.back().width == 1 && only_ten(kept));
    JAGE_CHECK(!only_ten(a::build_mips(picture, a::TextureRole::Color, 0)));
    const std::vector<a::Image> small = a::build_mips(picture, a::TextureRole::Color, 10, s);
    JAGE_CHECK(small.front().width == 10 && only_ten(small));

    // the majority wins over the darker colour, two against two and four against each other take the darker
    const Texel red = ten[0], blue = ten[2], dark = ten[4], light = ten[3];
    const std::vector<a::Image> mips = a::build_mips(texels(4, 4, true, {light, light, dark, light, light, dark, light, dark, blue, blue, red, red, blue, red, red, red}), a::TextureRole::Color, 0, s);
    JAGE_CHECK(mips.size() == 3);
    if (mips.size() != 3) return;
    JAGE_CHECK(at(mips[1], 0) == light && at(mips[1], 1) == dark && at(mips[1], 2) == blue && at(mips[1], 3) == red);
    JAGE_CHECK(at(mips[2], 0) == dark);
    // wherever the two stand, and with equal sums the one whose bytes come first
    const Texel green = ten[1];
    for (const auto& [first, second, wins] : {std::array<Texel, 3>{dark, light, dark}, std::array<Texel, 3>{light, dark, dark}, std::array<Texel, 3>{blue, green, blue}, std::array<Texel, 3>{green, blue, blue}}) {
        JAGE_CHECK(at(a::build_mips(texels(2, 2, true, {first, second, second, first}), a::TextureRole::Color, 0, s).back(), 0) == wins);
        JAGE_CHECK(at(a::build_mips(texels(2, 2, true, {first, first, second, second}), a::TextureRole::Color, 0, s).back(), 0) == wins);
    }

    // the setting is a field of the manifest, refuses other types and is written only when on
    jage::core::json::Object o;
    a::write_mip_settings(s, o);
    a::MipSettings back;
    std::string error;
    JAGE_CHECK(o.size() == 1 && o.front().first == "mip_pixels" && a::parse_mip_settings(jage::core::json::Value(std::move(o)), back, error) && back == s);
    const auto project = [](jage::core::json::Value v) {
        using jage::core::json::Object;
        using jage::core::json::Value;
        return Value(Object{{"sprites", Value(Object{{"new_pictures", Value(Object{{"mip_pixels", std::move(v)}})}})}});
    };
    JAGE_CHECK(!a::new_picture_settings(project(jage::core::json::Value(true)), error).is_null());
    JAGE_CHECK(a::new_picture_settings(project(jage::core::json::Value(std::string("yes"))), error).is_null() && error.find("mip_pixels") != std::string::npos);

    // the switch alone gives a picture other keys; every other picture keeps the ones it had
    a::TextureTarget plain, pixel;
    pixel.mips.pixels = true;
    JAGE_CHECK(a::texture_derivation_key({}, plain) != a::texture_derivation_key({}, pixel));
    a::register_basic_importers();
    const a::Importer* png = a::importer_for("a.png");
    JAGE_CHECK(png != nullptr);
    if (png == nullptr) return;
    const jage::core::json::Value on(jage::core::json::Object{{"mip_pixels", jage::core::json::Value(true)}}), off(jage::core::json::Object{{"mip_pixels", jage::core::json::Value(false)}}), none(jage::core::json::Object{});
    JAGE_CHECK(a::import_key_version(*png, &none) == 0 && a::import_key_version(*png, &off) == 0 && a::import_key_version(*png, &on) != 0);
}

namespace {
// colour ramps under an alpha of hashed noise, uniform over 0..255: filtering moves its coverage at every cutoff but 0.5
a::Image noisy_alpha(std::uint32_t side, bool srgb) {
    a::Image img;
    img.width = img.height = side; img.format = a::PixelFormat::RGBA8; img.srgb = srgb;
    for (std::uint32_t y = 0; y < side; ++y) for (std::uint32_t x = 0; x < side; ++x) {
        std::uint32_t h = x * 374761393u + y * 668265263u;
        h = (h ^ (h >> 13)) * 1274126177u;
        img.pixels.insert(img.pixels.end(), {static_cast<std::uint8_t>(x * 255 / (side - 1)), static_cast<std::uint8_t>(y * 255 / (side - 1)), static_cast<std::uint8_t>((x ^ y) * 4), static_cast<std::uint8_t>((h ^ (h >> 16)) & 0xFF)});
    }
    return img;
}
// texels whose stored alpha is above `cutoff`
std::size_t covered(const a::Image& img, float cutoff) {
    std::size_t n = 0;
    for (std::size_t i = 3; i < img.pixels.size(); i += 4) if (static_cast<float>(img.pixels[i]) / 255.0f > cutoff) ++n;
    return n;
}
}  // namespace

// Coverage preservation and the fade to grey as manual 10 states them, at cutoffs and fade ranges other than the defaults
JAGE_TEST(mips, coverage_and_fade_follow_their_settings) {
    for (const float cutoff : {0.25f, 0.33f, 0.5f, 0.8f}) for (const bool srgb : {true, false}) {
        const a::Image src = noisy_alpha(64, srgb);
        a::MipSettings s;
        s.preserve_coverage = true;
        s.alpha_cutoff = cutoff;
        const std::vector<a::Image> kept = a::build_mips(src, a::TextureRole::Color, 0), scaled = a::build_mips(src, a::TextureRole::Color, 0, s);
        JAGE_CHECK(scaled.size() == 7 && kept.size() == 7);
        const double fraction = static_cast<double>(covered(src, cutoff)) / (64.0 * 64.0);
        bool moved = false;
        for (std::size_t m = 1; m < scaled.size() && m < kept.size(); ++m) {
            // the level's target count, rounded half up; a stored byte is its alpha within half a step, so the count is bracketed
            const double texels = static_cast<double>(scaled[m].width) * scaled[m].height, target = std::floor(fraction * texels + 0.5);
            const double low = static_cast<double>(covered(scaled[m], cutoff + 0.5f / 255.0f)), high = static_cast<double>(covered(scaled[m], cutoff - 0.5f / 255.0f));
            if (low > target + 1 || high < target - 1) std::printf("    cutoff %.2f %s mip %zu: %.0f to %.0f texels above it, target %.0f\n", double(cutoff), srgb ? "sRGB" : "linear", m, low, high, target);
            JAGE_CHECK(low <= target + 1 && high >= target - 1);
            const double plain = static_cast<double>(covered(kept[m], cutoff));
            moved = moved || plain > target + 2 || plain + 2 < target;
        }
        if (cutoff != 0.5f) JAGE_CHECK(moved);
    }
    // the same share kept in the channel the cutout reads, and the other channels as without the setting
    for (std::uint8_t channel = 0; channel < 3; ++channel) {
        a::Image src = noisy_alpha(64, false);
        for (std::size_t i = 0; i < src.pixels.size(); i += 4) std::swap(src.pixels[i + 3], src.pixels[i + channel]);
        a::MipSettings s;
        s.preserve_coverage = true;
        s.alpha_cutoff = 0.33f;
        s.coverage_channel = channel;
        const std::vector<a::Image> plain = a::build_mips(src, a::TextureRole::Mask, 0), kept = a::build_mips(src, a::TextureRole::Mask, 0, s);
        const double share = a::alpha_coverage(src, 0.33f, channel);
        double worst = 0, worst_plain = 0;
        std::size_t others = 0;
        for (std::size_t m = 1; m < 5; ++m) {
            worst = std::max(worst, std::abs(a::alpha_coverage(kept[m], 0.33f, channel) - share));
            worst_plain = std::max(worst_plain, std::abs(a::alpha_coverage(plain[m], 0.33f, channel) - share));
            for (std::size_t i = 0; i < kept[m].pixels.size(); ++i) others += i % 4 != channel && kept[m].pixels[i] != plain[m].pixels[i] ? 1u : 0u;
        }
        std::printf("    channel %d: %.3f of the texels pass, the levels are off by up to %.3f, without the setting by %.3f, %zu bytes of other channels moved\n", channel, share, worst, worst_plain, others);
        JAGE_CHECK(worst < 0.05 && worst_plain > 2 * worst && others == 0);
        a::TextureTarget by_alpha, by_channel;
        by_alpha.mips = by_channel.mips = s;
        by_alpha.mips.coverage_channel = 3;
        JAGE_CHECK(!(a::texture_derivation_key({}, by_alpha, 1, a::TextureRole::Mask) == a::texture_derivation_key({}, by_channel, 1, a::TextureRole::Mask)));
    }
    // colour mixes towards 0.5 of the stored value by (level - start) / (end - start), alpha untouched
    for (const auto [start, end] : {std::array<std::uint32_t, 2>{1, 3}, std::array<std::uint32_t, 2>{0, 2}, std::array<std::uint32_t, 2>{2, 4}}) for (const bool srgb : {true, false}) {
        const a::Image src = noisy_alpha(32, srgb);
        a::MipSettings s;
        s.fade_out = true; s.fade_start = start; s.fade_end = end;
        const std::vector<a::Image> plain = a::build_mips(src, a::TextureRole::Color, 0), faded = a::build_mips(src, a::TextureRole::Color, 0, s);
        JAGE_CHECK(faded.size() == 6 && plain.size() == 6);
        for (std::size_t m = 0; m < faded.size() && m < plain.size(); ++m) {
            const double t = m < start ? 0.0 : m >= end ? 1.0 : static_cast<double>(m - start) / static_cast<double>(end - start);
            int worst = 0;
            for (std::size_t i = 0; i < faded[m].pixels.size(); ++i) {
                const int got = faded[m].pixels[i], was = plain[m].pixels[i];
                const int want = i % 4 == 3 ? was : static_cast<int>(std::floor(was * (1.0 - t) + 127.5 * t + 0.5));
                worst = std::max(worst, std::abs(got - want));
                if (i % 4 == 3 || t == 0.0 || t == 1.0) JAGE_CHECK(got == (i % 4 == 3 || t == 0.0 ? was : 128));
            }
            if (worst > 1) std::printf("    fade %u to %u %s mip %zu: %d levels from the mix\n", start, end, srgb ? "sRGB" : "linear", m, worst);
            JAGE_CHECK(worst <= 1);
        }
    }
}

JAGE_TEST(mips, import_settings_round_trip) {
    a::MipSettings s;
    s.enabled = false; s.preserve_coverage = true; s.alpha_cutoff = 0.25f; s.coverage_channel = 1; s.border = true; s.fade_out = true; s.fade_start = 2; s.fade_end = 5; s.renormalize = false; s.alpha_transparency = true;
    s.edge_u = a::TextureWrap::Clamp; s.edge_v = a::TextureWrap::MirrorOnce;
    jage::core::json::Object o;
    o.emplace_back("srgb", jage::core::json::Value(true));
    a::write_mip_settings(s, o);
    JAGE_CHECK(std::none_of(o.begin(), o.end(), [](const auto& kv) { return kv.first == "wrap_u"; }));  // the sampler writes the wrap keys
    a::SamplerSettings sampler;
    sampler.wrap_u = a::TextureWrap::Clamp; sampler.wrap_v = a::TextureWrap::MirrorOnce;
    a::write_sampler_settings(sampler, o);
    a::MipSettings back;
    std::string error;
    JAGE_CHECK(a::parse_mip_settings(jage::core::json::Value(std::move(o)), back, error) && back == s);
    // defaults write nothing; wrong values are errors
    jage::core::json::Object none;
    a::write_mip_settings(a::MipSettings{}, none);
    JAGE_CHECK(none.empty());
    jage::core::json::Object bad;
    bad.emplace_back("alpha_is_transparency", jage::core::json::Value(std::string("yes")));
    JAGE_CHECK(!a::parse_mip_settings(jage::core::json::Value(std::move(bad)), back, error) && error.find("alpha_is_transparency") != std::string::npos);
    jage::core::json::Object bad_wrap;
    bad_wrap.emplace_back("wrap_u", jage::core::json::Value(std::string("tile")));
    JAGE_CHECK(!a::parse_mip_settings(jage::core::json::Value(std::move(bad_wrap)), back, error) && error.find("wrap_u") != std::string::npos);
    jage::core::json::Object bad_channel;
    bad_channel.emplace_back("coverage_channel", jage::core::json::Value(std::string("alpha")));
    JAGE_CHECK(!a::parse_mip_settings(jage::core::json::Value(std::move(bad_channel)), back, error) && error.find("coverage_channel") != std::string::npos);
}

JAGE_TEST(derive, format_table_and_platform_settings) {
    // the table: every profile has a row per role; the low and desktop profiles decode BC, mobile-astc ASTC, mobile-etc2 ETC2 and EAC
    for (const std::string_view profile : {"desktop", "mobile-astc", "mobile-etc2", "low"})
        for (const a::TextureRole role : {a::TextureRole::Color, a::TextureRole::Normal, a::TextureRole::Roughness, a::TextureRole::Metallic, a::TextureRole::Mask, a::TextureRole::Height, a::TextureRole::Emissive, a::TextureRole::Data})
            JAGE_CHECK(a::texture_format_rule(profile, role).profile == profile && a::texture_format_rule(profile, role).role == role);
    JAGE_CHECK(a::texture_format_table().size() == 32 && a::texture_format_rule("console", a::TextureRole::Color).profile == "desktop");
    JAGE_CHECK(a::default_target(a::TextureRole::Mask, a::PixelFormat::RGBA8, "desktop").format == r::Format::BC7Unorm);  // packed masks are linear data
    JAGE_CHECK(a::default_target(a::TextureRole::Data, a::PixelFormat::RGBA16, "desktop").format == r::Format::RGBA16Unorm);
    JAGE_CHECK(a::default_target(a::TextureRole::Data, a::PixelFormat::RGBA16, "desktop", 1).format == r::Format::RGBA16Unorm);
    JAGE_CHECK(a::default_target(a::TextureRole::Data, a::PixelFormat::RGBA16, "desktop", 2).format == r::Format::RGBA16Unorm);
    // data is uncompressed at every compression: floating-point data keeps its sign in RGBA16F, never BC6H's unsigned half
    JAGE_CHECK(a::default_target(a::TextureRole::Data, a::PixelFormat::RGBA32F, "desktop").format == r::Format::RGBA16Float && a::default_target(a::TextureRole::Data, a::PixelFormat::RGBA8, "low").format == r::Format::RGBA8Unorm);
    // the import settings' compression and Max Size per profile
    a::TextureFormatSettings fs;
    fs.all = {1024, a::TextureCompression::High};
    fs.profiles = {{"low", {0, a::TextureCompression::None}}, {"mobile", {4096, a::TextureCompression::Low}}};
    const a::Image opaque_img = gradient(8, 8);
    a::Image opaque = opaque_img;
    for (std::size_t i = 3; i < opaque.pixels.size(); i += 4) opaque.pixels[i] = 255;
    const a::TextureTarget desk = a::texture_target(opaque, a::TextureRole::Color, "desktop", fs, {});
    JAGE_CHECK(desk.format == r::Format::BC7Srgb && desk.quality == 2 && desk.max_size == 1024);
    const a::TextureTarget mob = a::texture_target(opaque, a::TextureRole::Color, "mobile-astc", fs, {});
    JAGE_CHECK(mob.format == r::Format::ASTC8x8Srgb && mob.quality == 0 && mob.max_size == 2048);  // the profile's cap below the setting
    JAGE_CHECK(a::texture_target(opaque_img, a::TextureRole::Color, "mobile-astc", fs, {}).format == r::Format::ASTC6x6Srgb);  // alpha keeps 6x6 at Low
    // the mobile footprints per compression and role; a colour texture imported linear takes the linear twin
    a::TextureFormatSettings high;
    high.all = {0, a::TextureCompression::High};
    JAGE_CHECK(a::texture_target(opaque, a::TextureRole::Color, "mobile-astc", {}, {}).format == r::Format::ASTC6x6Srgb && a::texture_target(opaque, a::TextureRole::Color, "mobile-astc", high, {}).format == r::Format::ASTC4x4Srgb);
    a::Image linear = opaque;
    linear.srgb = false;
    JAGE_CHECK(a::texture_target(linear, a::TextureRole::Color, "mobile-astc", {}, {}).format == r::Format::ASTC6x6Unorm && a::texture_target(linear, a::TextureRole::Color, "desktop", {}, {}).format == r::Format::BC7Srgb);
    JAGE_CHECK(a::texture_target(linear, a::TextureRole::Normal, "mobile-astc", {}, {}).format == r::Format::ASTC5x5Unorm && a::texture_target(linear, a::TextureRole::Mask, "mobile-astc", {}, {}).format == r::Format::ASTC4x4Unorm);
    JAGE_CHECK(a::texture_target(linear, a::TextureRole::Roughness, "mobile-astc", {}, {}).format == r::Format::ASTC6x6Unorm && a::texture_target(linear, a::TextureRole::Height, "mobile-astc", {}, {}).format == r::Format::ASTC5x5Unorm);
    for (const a::TextureFormatRule& rule : a::texture_format_table())
        if (rule.profile == "mobile-astc" && rule.role != a::TextureRole::Data) JAGE_CHECK(r::format_is_astc(rule.format) && r::format_is_astc(rule.high) && r::format_is_astc(rule.low) && r::format_is_astc(rule.low_opaque) && rule.hdr == r::Format::RGBA16Float);
    const a::TextureTarget sw = a::texture_target(opaque, a::TextureRole::Normal, "low", fs, {});
    JAGE_CHECK(sw.format == r::Format::RGBA8Unorm && sw.max_size == 2048);
    a::Image hdr;
    a::convert(opaque, a::PixelFormat::RGBA32F, hdr);
    JAGE_CHECK(a::texture_target(hdr, a::TextureRole::Color, "low", fs, {}).format == r::Format::RGBA16Float && a::texture_target(hdr, a::TextureRole::Color, "desktop", fs, {}).format == r::Format::BC6HFloat);
    JAGE_CHECK(a::texture_target(hdr, a::TextureRole::Data, "desktop", fs, {}).format == r::Format::RGBA16Float && a::texture_target(hdr, a::TextureRole::Data, "mobile-astc", fs, {}).format == r::Format::RGBA16Float);
    JAGE_CHECK(a::texture_target(hdr, a::TextureRole::Color, "mobile-astc", {}, {}).format == r::Format::RGBA16Float);  // no ASTC HDR on phones
    // round trip through import settings; a profile back at a default overrides the base value
    jage::core::json::Object o;
    a::write_format_settings(fs, o);
    a::TextureFormatSettings back;
    std::string error;
    JAGE_CHECK(a::parse_format_settings(jage::core::json::Value(o), back, error) && back == fs);
    JAGE_CHECK(back.for_profile("low").max_size == 0 && back.for_profile("desktop").max_size == 1024);
    jage::core::json::Object none;
    a::write_format_settings(a::TextureFormatSettings{}, none);
    JAGE_CHECK(none.empty());
    jage::core::json::Object bad;
    bad.emplace_back("platforms", jage::core::json::Value(jage::core::json::Object{{"console", jage::core::json::Value(jage::core::json::Object{})}}));
    JAGE_CHECK(!a::parse_format_settings(jage::core::json::Value(std::move(bad)), back, error) && error.find("console") != std::string::npos);
    jage::core::json::Object bad_c;
    bad_c.emplace_back("compression", jage::core::json::Value(std::string("medium")));
    JAGE_CHECK(!a::parse_format_settings(jage::core::json::Value(std::move(bad_c)), back, error) && error.find("compression") != std::string::npos);
}

JAGE_TEST(derive, texture_derive_command_follows_the_table) {
    // the CLI twin: an opaque colour image at Low compression in the low profile is BC1 at its Max Size; none is RGBA8 sRGB
    const jage::test::TempDir dir_tmp_1("texcli", false);
    const std::string& dir = dir_tmp_1.path();
    JAGE_CHECK(p::create_directories(dir));
    a::Image img = gradient(32, 32);
    for (std::size_t i = 3; i < img.pixels.size(); i += 4) img.pixels[i] = 255;
    const std::string png = p::join(dir, "panel.png"), out = p::join(dir, "panel.jagetex");
    JAGE_CHECK(p::write_file(png, a::encode_png(img)));
    const jage::core::Command* cmd = jage::core::find_command("texture-derive");
    JAGE_CHECK(cmd != nullptr);
    if (cmd == nullptr) return;
    const std::string_view low[] = {png, "--profile", "low", "--compression", "low", "--max-size", "8", "--out", out};
    JAGE_CHECK(cmd->fn(low) == 0);
    std::vector<std::uint8_t> bytes;
    a::TextureBlob blob;
    JAGE_CHECK(p::read_file(out, bytes) && a::deserialize_texture(bytes, blob) && blob.format == r::Format::BC1Srgb && blob.width == 8 && blob.mips.size() == 4);
    const std::string_view none[] = {png, "--compression", "none", "--no-mips", "--out", out};
    JAGE_CHECK(cmd->fn(none) == 0 && p::read_file(out, bytes) && a::deserialize_texture(bytes, blob) && blob.format == r::Format::RGBA8Srgb && blob.width == 32 && blob.mips.size() == 1);
    // the mobile profile writes ASTC, the footprint the table names
    const std::string_view mobile[] = {png, "--profile", "mobile-astc", "--out", out};
    if (a::astc_encoder_available()) JAGE_CHECK(cmd->fn(mobile) == 0 && p::read_file(out, bytes) && a::deserialize_texture(bytes, blob) && blob.format == r::Format::ASTC6x6Srgb && blob.width == 32 && blob.mips.size() == 6);
    else JAGE_CHECK(cmd->fn(mobile) == 1);
    const std::string_view bad[] = {png, "--compression", "medium"};
    JAGE_CHECK(cmd->fn(bad) == 2);
    (void)p::remove_directory(dir);
}

JAGE_TEST(derive, bc6h_does_not_reuse_a_key_from_channel_clipping) {
    a::TextureTarget t;
    t.format = r::Format::BC6HFloat;
    const auto hash = jage::core::sha256("panorama");
    const auto key = a::texture_derivation_key(hash, t).hex();
    std::printf("    BC6H key %s\n", key.c_str());
    JAGE_CHECK(key != "3bfbff3d0b711ea7f8c73ac1687e0fc1e9a72f08664c9c64f8002e3f5cee274f");
}

JAGE_TEST(derive, other_formats_keep_their_version_six_keys) {
    struct Pin { r::Format format; const char* key; };
    constexpr Pin pins[] = {
        {r::Format::BC1Srgb, "338ce6895a95429aca794dc7c26786c1e4568aa87698b592305182c8dd79a3b9"},
        {r::Format::BC4Unorm, "1e63f5b3de9faed6c7c81a1943e9136cee78aa1fd1034fccb3d4d4f6e9462391"},
        {r::Format::BC5Unorm, "ccf98c293137fded2ef98fe0aa11b302307af4119ade1f8270d7ce6cfaa6a790"},
        {r::Format::BC7Srgb, "c46088e2bfb17334677ded738d5b17f848075420b5eca1e9ff12ba603e3ad5c7"},
        {r::Format::ASTC6x6Srgb, "cacce0e79731c74876172d0b60f5b28186caa111e70da7c65745307a26376222"},
        {r::Format::RGBA8Unorm, "d9babf39e417e5a67237479f1f21c579ed561b204c4a970b4229b17b3a9c671e"},
    };
    const auto hash = jage::core::sha256("panorama");
    for (const auto& pin : pins) {
        a::TextureTarget t;
        t.format = pin.format;
        const auto key = a::texture_derivation_key(hash, t).hex();
        std::printf("    %s key %s\n", std::string(r::format_name(t.format)).c_str(), key.c_str());
        JAGE_CHECK(key == pin.key);
    }
}

JAGE_TEST(derive, container_and_cache_keyed_by_target) {
    const jage::test::TempDir dir_tmp_2("texderive", false);
    const std::string& dir = dir_tmp_2.path();
    a::DerivationCache cache(dir);
    const a::Image img = gradient(40, 24);
    const jage::core::Sha256 hash = jage::core::sha256(img.pixels);
    a::TextureTarget t;
    t.format = r::Format::BC7Srgb;
    a::TextureBlob blob;
    std::string error;
    JAGE_CHECK(a::derive_texture(cache, img, a::TextureRole::Color, hash, t, blob, error));
    JAGE_CHECK(blob.format == r::Format::BC7Srgb && blob.width == 40 && blob.height == 24 && blob.mips.size() == 6 && blob.srgb);
    JAGE_CHECK(blob.mips[0].bytes.size() == 10 * 6 * 16 && blob.mips[5].width == 1);
    JAGE_CHECK(cache.misses() == 1 && cache.hits() == 0);
    a::TextureBlob again;
    JAGE_CHECK(a::derive_texture(cache, img, a::TextureRole::Color, hash, t, again, error) && cache.hits() == 1);
    JAGE_CHECK(a::serialize_texture(again) == a::serialize_texture(blob));  // deterministic bytes
    t.quality = 2;
    JAGE_CHECK(!(a::texture_derivation_key(hash, t) == a::texture_derivation_key(hash, a::TextureTarget{})));
    // the mip settings key the derivation (the edges and alpha as transparency too); Generate Mipmap off keeps mip 0 alone
    a::TextureTarget clamped = t, weighted = t, no_mips = t;
    clamped.mips.edge_v = a::TextureWrap::Clamp;
    weighted.mips.alpha_transparency = true;
    no_mips.mips.enabled = false;
    JAGE_CHECK(a::texture_derivation_key(hash, clamped) != a::texture_derivation_key(hash, t) && a::texture_derivation_key(hash, weighted) != a::texture_derivation_key(hash, t) && a::texture_derivation_key(hash, no_mips) != a::texture_derivation_key(hash, t));
    a::TextureBlob single;
    JAGE_CHECK(a::derive_texture(cache, img, a::TextureRole::Color, hash, no_mips, single, error) && single.mips.size() == 1 && single.width == 40);
    a::TextureBlob rt;
    JAGE_CHECK(a::deserialize_texture(a::serialize_texture(blob), rt) && rt.mips.size() == 6 && rt.mips[2].bytes == blob.mips[2].bytes);
    // default targets per role
    JAGE_CHECK(a::default_target(a::TextureRole::Normal, a::PixelFormat::RGBA8, "desktop").format == r::Format::BC5Unorm);
    // the low profile caps sizes like mobile; the desktop profile does not
    JAGE_CHECK(a::default_target(a::TextureRole::Color, a::PixelFormat::RGBA8, "low").max_size == 2048);
    JAGE_CHECK(a::default_target(a::TextureRole::Color, a::PixelFormat::RGBA8, "desktop").max_size != 2048);
    JAGE_CHECK(a::default_target(a::TextureRole::Color, a::PixelFormat::RGBA32F, "desktop").format == r::Format::BC6HFloat);
    JAGE_CHECK(a::default_target(a::TextureRole::Roughness, a::PixelFormat::RGBA8, "mobile-astc").format == r::Format::ASTC6x6Unorm && a::default_target(a::TextureRole::Roughness, a::PixelFormat::RGBA8, "mobile-astc").max_size == 2048);
    (void)p::remove_directory(dir);
}

// The cooker writes JAGETEX3 with the top mip's mean linear colour: sRGB channels decoded, alpha and a linear image as they are; the
// derivation key moves with the encoder version, so the key without the mean stays apart from today's.
JAGE_TEST(derive, a_derived_blob_holds_its_top_mips_mean_linear_colour) {
    const jage::test::TempDir dir_tmp("texderive-mean", false);
    a::DerivationCache cache(dir_tmp.path());
    a::Image img;
    img.width = 4; img.height = 2; img.srgb = true;
    img.pixels.resize(4 * 2 * 4);
    for (std::size_t i = 0; i < 8; ++i) {
        const bool lit = i % 2 == 0;
        img.pixels[i * 4] = lit ? 255 : 0; img.pixels[i * 4 + 1] = 0; img.pixels[i * 4 + 2] = 128; img.pixels[i * 4 + 3] = lit ? 255 : 51;
    }
    a::TextureTarget t;
    t.format = r::Format::RGBA8Srgb;
    a::TextureBlob blob;
    std::string error;
    JAGE_CHECK(a::derive_texture(cache, img, a::TextureRole::Color, jage::core::sha256(img.pixels), t, blob, error));
    const float b128 = a::srgb_to_linear(128.0f / 255.0f);
    double sum_r = 0, sum_a = 0;
    for (std::size_t i = 0; i < 8; ++i) {
        sum_r += static_cast<double>(a::srgb_to_linear(static_cast<float>(img.pixels[i * 4]) / 255.0f));
        sum_a += static_cast<double>(img.pixels[i * 4 + 3]) / 255.0;
    }
    const float red = static_cast<float>(sum_r / 8.0), alpha = static_cast<float>(sum_a / 8.0);
    std::printf("    mean %.7f %.7f %.7f %.7f\n", static_cast<double>(blob.mean[0]), static_cast<double>(blob.mean[1]), static_cast<double>(blob.mean[2]), static_cast<double>(blob.mean[3]));
    JAGE_CHECK(blob.has_mean && blob.mean[0] == red && red > 0.4999f && red < 0.5001f && blob.mean[1] == 0.0f && blob.mean[2] == b128 && blob.mean[3] == alpha);
    const std::vector<std::uint8_t> bytes = a::serialize_texture(blob);
    JAGE_CHECK(bytes.size() > 8 && std::memcmp(bytes.data(), "JAGETEX3", 8) == 0);
    a::TextureBlob back;
    JAGE_CHECK(a::deserialize_texture(bytes, back) && back.has_mean && std::memcmp(back.mean, blob.mean, 16) == 0 && a::serialize_texture(back) == bytes);
    // a linear image is not decoded: 51 is 0.2
    a::Image lin = img;
    lin.srgb = false;
    for (std::size_t i = 0; i < 8; ++i) lin.pixels[i * 4] = 51;
    a::TextureTarget tl;
    tl.format = r::Format::RGBA8Unorm;
    a::TextureBlob lblob;
    JAGE_CHECK(a::derive_texture(cache, lin, a::TextureRole::Data, jage::core::sha256(lin.pixels), tl, lblob, error));
    JAGE_CHECK(lblob.has_mean && lblob.mean[0] == static_cast<float>(51.0 / 255.0) && lblob.mean[2] == static_cast<float>(128.0 / 255.0));
    // the same mean from the RGBA8 helper the texture store uses
    float direct[4];
    a::texture_mean_rgba8(img.pixels, true, direct);
    JAGE_CHECK(std::memcmp(direct, blob.mean, 16) == 0);
    // a float texel that is not finite counts 0 in its channel and stays in the count: (inf, NaN, 1, 1) and (1, 1, 1, 1) give (0.5, 0.5, 1, 1)
    a::Image hdr;
    hdr.width = 2; hdr.height = 1; hdr.srgb = false; hdr.format = a::PixelFormat::RGBA32F;
    const float texels[8] = {std::numeric_limits<float>::infinity(), std::numeric_limits<float>::quiet_NaN(), 1, 1, 1, 1, 1, 1};
    hdr.pixels.resize(sizeof texels);
    std::memcpy(hdr.pixels.data(), texels, sizeof texels);
    float hm[4];
    a::texture_mean(std::span<const a::Image>(&hdr, 1), hm);
    std::printf("    float mean %g %g %g %g\n", static_cast<double>(hm[0]), static_cast<double>(hm[1]), static_cast<double>(hm[2]), static_cast<double>(hm[3]));
    JAGE_CHECK(hm[0] == 0.5f && hm[1] == 0.5f && hm[2] == 1.0f && hm[3] == 1.0f);
    const jage::core::Sha256 h = jage::core::sha256(img.pixels);
    JAGE_CHECK(a::texture_derivation_key(h, t) == a::texture_derivation_key(h, t, a::kTextureEncoderVersion) && a::texture_derivation_key(h, t) != a::texture_derivation_key(h, t, a::kTextureEncoderVersion - 1));
}

// A level blue channel beside three of white noise over 32 steps spans less than a sixteenth in every format masks take, a relief more
JAGE_TEST(derive, a_channels_span_tells_a_level_channel_from_a_relief) {
    std::string error;
    for (const r::Format format : {r::Format::RGBA8Unorm, r::Format::BC7Unorm, r::Format::ASTC4x4Unorm, r::Format::ASTC6x6Unorm, r::Format::ASTC8x8Unorm}) {
        float spans[2] = {};
        for (const bool relief : {false, true}) {
            a::Image img;
            img.width = img.height = 48;
            img.srgb = false;
            img.pixels.resize(48 * 48 * 4);
            std::uint32_t seed = 7;
            for (std::size_t i = 0; i < img.pixels.size(); ++i) {
                seed = seed * 1664525u + 1013904223u;
                img.pixels[i] = i % 4 == 2 ? (relief && i / 4 % 48 / 8 % 2 == 1 ? 60 : 128) : static_cast<std::uint8_t>(96 + (seed >> 27));
            }
            a::TextureBlob blob;
            blob.format = format;
            blob.width = blob.height = 48;
            blob.mips.resize(1);
            blob.mips[0].width = blob.mips[0].height = 48;
            JAGE_CHECK(a::encode_texture(img, a::TextureRole::Data, format, 1, blob.mips[0].bytes, error));
            spans[relief ? 1 : 0] = a::channel_span(blob, 2) * 255;
        }
        std::printf("    %s: level %.1f of 255, relief %.1f\n", std::string(r::format_name(format)).c_str(), static_cast<double>(spans[0]), static_cast<double>(spans[1]));
        JAGE_CHECK(spans[0] < 255.0f / 16 && spans[1] > 40);
    }
}

// A JAGETEX3 whose mean is not finite or whose flag is not 0 or 1 is refused, and so is a container of another version; one without a mean reads white.
JAGE_TEST(derive, a_container_without_a_mean_reads_white_and_a_broken_one_is_refused) {
    a::TextureBlob blob;
    blob.format = r::Format::RGBA8Unorm;
    blob.width = blob.height = 2;
    blob.mips = {{2, 2, std::vector<std::uint8_t>(16, 0x40)}, {1, 1, std::vector<std::uint8_t>(4, 0x80)}};
    blob.mean[0] = 0.25f; blob.mean[1] = -0.5f; blob.mean[2] = 2.0f; blob.mean[3] = 1.0f;
    blob.has_mean = true;
    const std::vector<std::uint8_t> v3 = a::serialize_texture(blob);
    a::TextureBlob o;
    std::vector<std::uint8_t> white = v3, other = v3;
    std::memset(white.data() + 32, 0, 4);
    JAGE_CHECK(a::deserialize_texture(white, o) && !o.has_mean && o.mean[0] == 1.0f && o.mean[1] == 1.0f && o.mean[2] == 1.0f && o.mean[3] == 1.0f && o.mips.size() == 2 && o.mips[1].bytes == blob.mips[1].bytes);
    other[7] = '2';
    JAGE_CHECK(!a::deserialize_texture(other, o));
    a::TextureBlob signed_mean;
    JAGE_CHECK(a::deserialize_texture(v3, signed_mean) && signed_mean.has_mean && signed_mean.mean[1] == -0.5f);
    std::vector<std::uint8_t> nan = v3, flag = v3;
    const float q = std::numeric_limits<float>::quiet_NaN();
    std::memcpy(nan.data() + 40, &q, 4);
    flag[32] = 2;
    a::TextureBlob refused;
    JAGE_CHECK(!a::deserialize_texture(nan, refused) && !a::deserialize_texture(flag, refused));
}

// A 16-bit grayscale PNG heightmap covering all 65536 levels derives into R16Unorm (2 B/texel) and keeps every level bit-exact;
// 2-channel normal maps take RG16Unorm (4 B/texel) and 4-channel maps take RGBA16Unorm (8 B/texel).
JAGE_TEST(derive, sixteen_bit_png_heightmap_keeps_all_65536_levels_in_r16_unorm) {
    a::Image h;
    h.width = h.height = 256;
    h.format = a::PixelFormat::RGBA16;
    h.srgb = false;
    h.channels = 1;
    h.pixels.resize(256 * 256 * 8);
    for (std::uint32_t i = 0; i < 65536u; ++i) {
        auto* q = reinterpret_cast<std::uint16_t*>(h.pixels.data() + static_cast<std::size_t>(i) * 8);
        q[0] = q[1] = q[2] = static_cast<std::uint16_t>(i);
        q[3] = 65535u;
    }
    const std::vector<std::uint8_t> png = a::encode_png(h);
    JAGE_CHECK(png.size() > 26 && png[24] == 16 && png[25] == 0);  // 16-bit grayscale PNG
    a::Image decoded;
    std::string error;
    JAGE_CHECK(a::decode_png(png, decoded, error) && decoded.format == a::PixelFormat::RGBA16 && decoded.channels == 1);
    decoded.srgb = false;
    const r::Format fmt = a::texture_precision_format(decoded.format, a::TextureRole::Height, false, a::TextureCompression::Normal, r::Format::BC4Unorm, decoded.channels);
    JAGE_CHECK(fmt == r::Format::R16Unorm);
    const jage::test::TempDir dir_tmp_3("height16-derive", false);
    const std::string& dir = dir_tmp_3.path();
    a::DerivationCache cache(dir);
    a::TextureTarget target;
    target.format = fmt;
    target.mips.enabled = false;
    a::TextureBlob blob;
    JAGE_CHECK(a::derive_texture(cache, decoded, a::TextureRole::Height, jage::core::sha256(png), target, blob, error));
    JAGE_CHECK(blob.format == r::Format::R16Unorm && blob.mips.size() == 1 && blob.mips[0].bytes.size() == 65536u * 2u);
    std::uint32_t wrong = 0;
    for (std::uint32_t i = 0; i < 65536u; ++i) {
        std::uint16_t v = 0;
        std::memcpy(&v, blob.mips[0].bytes.data() + static_cast<std::size_t>(i) * 2, 2);
        if (v != static_cast<std::uint16_t>(i)) ++wrong;
    }
    a::Image back;
    JAGE_CHECK(a::decode_texture(blob.format, blob.width, blob.height, blob.mips[0].bytes, back, error) && back.format == a::PixelFormat::RGBA16 && back.channels == 1);
    for (std::uint32_t i = 0; i < 65536u; ++i) {
        std::uint16_t v = 0;
        std::memcpy(&v, back.pixels.data() + static_cast<std::size_t>(i) * 8, 2);
        if (v != static_cast<std::uint16_t>(i)) ++wrong;
    }
    JAGE_CHECK(wrong == 0);
    // 2-channel normal -> RG16Unorm; rgb normal, metallic, roughness, mask, data, linear color stay RGBA16Unorm to preserve every channel
    JAGE_CHECK(a::texture_precision_format(a::PixelFormat::RGBA16, a::TextureRole::Normal, false, a::TextureCompression::None, r::Format::BC5Unorm, 4, false) == r::Format::RG16Unorm);
    JAGE_CHECK(a::texture_precision_format(a::PixelFormat::RGBA16, a::TextureRole::Normal, false, a::TextureCompression::None, r::Format::BC7Unorm, 4, true) == r::Format::RGBA16Unorm);
    JAGE_CHECK(a::texture_precision_format(a::PixelFormat::RGBA16, a::TextureRole::Mask, false, a::TextureCompression::None, r::Format::BC7Unorm, 4, false) == r::Format::RGBA16Unorm);
    JAGE_CHECK(a::texture_precision_format(a::PixelFormat::RGBA16, a::TextureRole::Mask, false, a::TextureCompression::None, r::Format::BC7Unorm, 1, false) == r::Format::RGBA16Unorm);
    JAGE_CHECK(a::texture_precision_format(a::PixelFormat::RGBA16, a::TextureRole::Data, false, a::TextureCompression::Normal, r::Format::RGBA16Unorm, 1, false) == r::Format::RGBA16Unorm);
    JAGE_CHECK(a::texture_precision_format(a::PixelFormat::RGBA16, a::TextureRole::Color, false, a::TextureCompression::None, r::Format::RGBA8Unorm, 1, false) == r::Format::RGBA16Unorm);
    JAGE_CHECK(a::texture_precision_format(a::PixelFormat::RGBA16, a::TextureRole::Metallic, false, a::TextureCompression::None, r::Format::BC4Unorm, 4, false) == r::Format::RGBA16Unorm);
    JAGE_CHECK(a::texture_precision_format(a::PixelFormat::RGBA16, a::TextureRole::Roughness, false, a::TextureCompression::None, r::Format::BC4Unorm, 4, false) == r::Format::RGBA16Unorm);
    JAGE_CHECK(a::texture_precision_format(a::PixelFormat::RGBA16, a::TextureRole::Height, false, a::TextureCompression::Normal, r::Format::BC7Unorm, 4, false) == r::Format::RGBA16Unorm);
    a::Image four;
    four.width = four.height = 8; four.format = a::PixelFormat::RGBA16; four.srgb = false; four.channels = 4;
    four.pixels.resize(64 * 8);
    for (std::uint32_t i = 0; i < 64; ++i) {
        auto* q = reinterpret_cast<std::uint16_t*>(four.pixels.data() + static_cast<std::size_t>(i) * 8);
        q[0] = static_cast<std::uint16_t>(i * 1023u); q[1] = static_cast<std::uint16_t>(65535u - i * 1000u); q[2] = static_cast<std::uint16_t>(i * 511u + 7u); q[3] = static_cast<std::uint16_t>(65535u - i * 13u);
    }
    std::vector<std::uint8_t> enc2, enc4;
    a::Image dec2, dec4;
    JAGE_CHECK(a::encode_texture(four, a::TextureRole::Normal, r::Format::RG16Unorm, 1, enc2, error) && enc2.size() == 64 * 4);
    JAGE_CHECK(a::decode_texture(r::Format::RG16Unorm, 8, 8, enc2, dec2, error) && dec2.format == a::PixelFormat::RGBA16 && dec2.channels == 2);
    JAGE_CHECK(a::encode_texture(four, a::TextureRole::Mask, r::Format::RGBA16Unorm, 1, enc4, error) && enc4.size() == 64 * 8);
    JAGE_CHECK(a::decode_texture(r::Format::RGBA16Unorm, 8, 8, enc4, dec4, error) && dec4.format == a::PixelFormat::RGBA16 && dec4.pixels == four.pixels);
    for (std::uint32_t i = 0; i < 64; ++i) JAGE_CHECK(std::memcmp(dec2.pixels.data() + i * 8, four.pixels.data() + i * 8, 4) == 0);
    (void)p::remove_directory(dir);
}

namespace {
// Vulkan specification, "Cube Map Face Selection", table "Cube Map Face and Coordinate Selection": per layer the major axis and its sign,
// then which component of the direction s_c and t_c take and with which sign
struct CubeRow { std::size_t axis; double sign; std::size_t s_axis; double s_sign; std::size_t t_axis; double t_sign; };
constexpr CubeRow kCubeRows[6] = {{0, 1, 2, -1, 1, -1}, {0, -1, 2, 1, 1, -1}, {1, 1, 0, 1, 2, 1}, {1, -1, 0, 1, 2, -1}, {2, 1, 0, 1, 1, -1}, {2, -1, 0, -1, 1, -1}};
using Direction = std::array<double, 3>;
// the point of the unit cube's surface behind texel (x, y): s = (s_c / |r_c| + 1) / 2 solved for the direction with |r_c| = 1
Direction cube_point(std::size_t face, std::uint32_t x, std::uint32_t y, std::uint32_t n) {
    const CubeRow& row = kCubeRows[face];
    Direction d{};
    d[row.axis] = row.sign;
    d[row.s_axis] = row.s_sign * (2 * (x + 0.5) / n - 1);
    d[row.t_axis] = row.t_sign * (2 * (y + 0.5) / n - 1);
    return d;
}
Direction unit(const Direction& d) {
    const double l = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
    return {d[0] / l, d[1] / l, d[2] / l};
}
double farthest(const Direction& a, const Direction& b) { return std::max({std::abs(a[0] - b[0]), std::abs(a[1] - b[1]), std::abs(a[2] - b[2])}); }
// a float image whose texel (x, y) holds what `colour` says of its centre (u, v), v from the top
template <class Colour> a::Image float_image(std::uint32_t w, std::uint32_t h, Colour colour) {
    a::Image img;
    img.width = w; img.height = h; img.format = a::PixelFormat::RGBA32F; img.srgb = false;
    img.pixels.resize(static_cast<std::size_t>(w) * h * 16);
    for (std::uint32_t y = 0; y < h; ++y) for (std::uint32_t x = 0; x < w; ++x) {
        const Direction c = colour((x + 0.5) / w, (y + 0.5) / h);
        const float texel[4] = {static_cast<float>(c[0]), static_cast<float>(c[1]), static_cast<float>(c[2]), 1.0f};
        std::memcpy(img.pixels.data() + (static_cast<std::size_t>(y) * w + x) * 16, texel, 16);
    }
    return img;
}
Direction texel_of(const a::Image& face, std::uint32_t x, std::uint32_t y) {
    float texel[4];
    std::memcpy(texel, face.pixels.data() + (static_cast<std::size_t>(y) * face.width + x) * 16, 16);
    return {static_cast<double>(texel[0]), static_cast<double>(texel[1]), static_cast<double>(texel[2])};
}
a::CubeMapping cube_mapping(const char* name) {
    a::CubeMapping m = a::CubeMapping::None;
    JAGE_CHECK(a::parse_cube_mapping(name, m));
    return m;
}
}  // namespace

// Each source texel holds its own column and row: a strip has the faces in layer order, a cross is the cube unfolded about +Z.
JAGE_TEST(cube, strips_and_crosses_copy_the_faces_where_the_unfolded_cube_has_them) {
    constexpr std::uint32_t n = 16;
    struct Case { std::uint32_t across, down; bool strip; };
    for (const Case& c : {Case{6, 1, true}, Case{1, 6, true}, Case{4, 3, false}, Case{3, 4, false}}) {
        const std::uint32_t w = c.across * n, h = c.down * n;
        const a::Image src = float_image(w, h, [&](double u, double v) { return Direction{u * w - 0.5, v * h - 0.5, 0}; });
        for (const char* mapping : {"auto", "full"}) {
            std::array<a::Image, 6> faces;
            std::string error;
            JAGE_CHECK(a::cube_faces(src, cube_mapping(mapping), faces, error));
            std::vector<int> face_at(static_cast<std::size_t>(w) * h, -1);
            std::vector<Direction> point_at(static_cast<std::size_t>(w) * h);
            std::size_t moved = 0, twice = 0;
            for (std::size_t f = 0; f < 6; ++f) {
                if (faces[f].width != n || faces[f].height != n || faces[f].format != a::PixelFormat::RGBA32F) { JAGE_CHECK(false); return; }
                for (std::uint32_t y = 0; y < n; ++y) for (std::uint32_t x = 0; x < n; ++x) {
                    const Direction label = texel_of(faces[f], x, y);
                    const auto sx = static_cast<std::uint32_t>(std::lround(label[0])), sy = static_cast<std::uint32_t>(std::lround(label[1]));
                    const auto layer = static_cast<std::uint32_t>(f);
                    if (c.strip) moved += sx != (c.down == 1 ? layer * n : 0) + x || sy != (c.down == 1 ? 0 : layer * n) + y;
                    else if (f == 4) moved += sx != n + x || sy != n + y;  // +Z upright in the middle, the others fold from it
                    const std::size_t at = static_cast<std::size_t>(sy) * w + sx;
                    twice += face_at[at] != -1;
                    face_at[at] = static_cast<int>(f);
                    point_at[at] = cube_point(f, x, y, n);
                }
            }
            JAGE_CHECK(moved == 0 && twice == 0);
            if (c.strip) continue;
            // texels side by side in a cross lie side by side on the cube, across every fold too: at most one texel, 2 / n, apart
            std::size_t folds = 0, torn = 0;
            const auto pair = [&](std::size_t p, std::size_t q) {
                if (face_at[p] < 0 || face_at[q] < 0) return;
                folds += face_at[p] != face_at[q];
                torn += farthest(point_at[p], point_at[q]) > 2.0 / n + 1e-9;
            };
            for (std::uint32_t y = 0; y < h; ++y) for (std::uint32_t x = 0; x < w; ++x) {
                const std::size_t p = static_cast<std::size_t>(y) * w + x;
                if (x + 1 < w) pair(p, p + 1);
                if (y + 1 < h) pair(p, p + w);
            }
            if (torn != 0) std::printf("    %u x %u: %zu torn pairs\n", w, h, torn);
            JAGE_CHECK(folds == 5 * std::size_t{n} && torn == 0);
        }
    }
}

// Each source texel holds the direction it shows, so each face texel must hold its own: a panorama's middle looks along +Z, its right half
// along +X, its rows are equal steps of the polar angle, and its first and last column meet.
JAGE_TEST(cube, a_panoramas_faces_hold_the_colour_of_their_own_direction_across_the_seam) {
    constexpr double pi = 3.14159265358979323846;
    struct Case { std::uint32_t w, h; const char* mapping; };
    for (const Case& c : {Case{256, 128, "auto"}, Case{256, 128, "cylindrical"}, Case{128, 128, "cylindrical"}}) {
        const a::Image src = float_image(c.w, c.h, [&](double u, double v) {
            const double around = 2 * pi * (u - 0.5), down = pi * v;
            return Direction{std::sin(down) * std::sin(around), std::cos(down), std::sin(down) * std::cos(around)};
        });
        std::array<a::Image, 6> faces;
        std::string error;
        JAGE_CHECK(a::cube_faces(src, cube_mapping(c.mapping), faces, error));
        const double column = 2 * pi / c.w, row = pi / c.h;
        // linear interpolation between two samples `step` apart misses a sine by at most step^2 / 8; above the first row's centre by that half row
        const double between = (column * column + row * row) / 8 + 1e-6, pole = row / 2 + between;
        double worst = 0;
        for (std::size_t f = 0; f < 6; ++f) {
            if (faces[f].width != c.w / 2 || faces[f].height != c.w / 2) { JAGE_CHECK(false); return; }
            for (std::uint32_t y = 0; y < c.w / 2; ++y) for (std::uint32_t x = 0; x < c.w / 2; ++x) {
                const Direction d = unit(cube_point(f, x, y, c.w / 2));
                const bool at_pole = std::abs(d[1]) > std::cos(row / 2);
                worst = std::max(worst, farthest(texel_of(faces[f], x, y), d) / (at_pole ? pole : between));
            }
        }
        std::printf("    %u x %u %s: the farthest texel is %.2f of its bound off\n", c.w, c.h, c.mapping, worst);
        JAGE_CHECK(worst <= 1);
    }
}

// OpenGL's sphere map (Blythe, SIGGRAPH 1999 course notes on advanced OpenGL, 11.2.1.1): s = R_x / 2p + 1/2, t = R_y / 2p + 1/2 from
// the bottom, p = sqrt(R_x^2 + R_y^2 + (R_z + 1)^2). Each source texel holds its (s, t).
JAGE_TEST(cube, a_mirror_balls_faces_read_it_at_the_sphere_map_coordinates_of_their_direction) {
    constexpr std::uint32_t size = 128;
    const a::Image src = float_image(size, size, [](double u, double v) { return Direction{u, 1 - v, 0}; });
    std::array<a::Image, 6> faces;
    std::string error;
    JAGE_CHECK(a::cube_faces(src, cube_mapping("spheremap"), faces, error));
    double worst = 0;
    for (std::size_t f = 0; f < 6; ++f) {
        if (faces[f].width != size / 2) { JAGE_CHECK(false); return; }
        for (std::uint32_t y = 0; y < size / 2; ++y) for (std::uint32_t x = 0; x < size / 2; ++x) {
            const Direction r = unit(cube_point(f, x, y, size / 2));
            const double p = std::sqrt(r[0] * r[0] + r[1] * r[1] + (r[2] + 1) * (r[2] + 1));
            constexpr double edge = 0.5 / size;  // the image's border texels hold on to their centre's coordinate
            const Direction st{std::clamp(r[0] / (2 * p) + 0.5, edge, 1 - edge), std::clamp(r[1] / (2 * p) + 0.5, edge, 1 - edge), 0};
            worst = std::max(worst, farthest(texel_of(faces[f], x, y), st));
        }
    }
    JAGE_CHECK(worst < 1e-6);
}

JAGE_TEST(cube, a_full_cube_map_without_six_faces_is_refused_and_names_the_layouts) {
    const a::Image panorama = float_image(256, 128, [](double u, double v) { return Direction{u, v, 0}; });
    std::array<a::Image, 6> faces;
    std::string error;
    JAGE_CHECK(!a::cube_faces(panorama, a::CubeMapping::FullCubemap, faces, error));
    JAGE_CHECK(error.find("6:1") != std::string::npos && error.find("4:3") != std::string::npos && error.find("256 x 128") != std::string::npos);
    JAGE_CHECK(a::cube_mapping_fits(a::CubeMapping::Auto, 256, 128, error) && a::cube_mapping_fits(a::CubeMapping::FullCubemap, 384, 64, error) && a::cube_mapping_fits(a::CubeMapping::FullCubemap, 192, 256, error));
}

JAGE_TEST(cube, a_derived_cube_keeps_every_faces_mips_and_a_key_of_its_own) {
    // the derivation keeps every face's chain, face after face, and the container round-trips
    a::Image strip;
    strip.width = 96; strip.height = 16; strip.format = a::PixelFormat::RGBA8; strip.srgb = false;
    strip.pixels.assign(static_cast<std::size_t>(96) * 16 * 4, 200);
    const jage::test::TempDir dir_tmp_4("cube-derive", false);
    const std::string& dir = dir_tmp_4.path();
    a::DerivationCache cache(dir);
    a::TextureTarget t;
    t.format = r::Format::RGBA8Unorm;
    t.cube = a::CubeMapping::Auto;
    a::TextureBlob blob;
    std::string error;
    JAGE_CHECK(a::derive_texture(cache, strip, a::TextureRole::Data, jage::core::sha256(strip.pixels), t, blob, error));
    JAGE_CHECK(blob.faces == 6 && blob.width == 16 && blob.mips.size() == 6 * 5);
    a::TextureBlob back;
    JAGE_CHECK(a::deserialize_texture(a::serialize_texture(blob), back) && back.faces == 6 && back.mips.size() == blob.mips.size());
    t.cube = a::CubeMapping::None;
    JAGE_CHECK(a::texture_derivation_key(jage::core::sha256(strip.pixels), t) != a::texture_derivation_key(jage::core::sha256(strip.pixels), a::TextureTarget{r::Format::RGBA8Unorm, a::MipSettings{}, 0, 1, a::CubeMapping::Auto}));
}

JAGE_TEST(derive, mobile_etc2_takes_the_rgb_form_for_opaque_images_eac_for_normals_and_channels_and_the_mobile_settings) {
    const a::Image alpha = gradient(8, 8);
    a::Image opaque = alpha;
    for (std::size_t i = 3; i < opaque.pixels.size(); i += 4) opaque.pixels[i] = 255;
    a::Image linear = opaque;
    linear.srgb = false;
    a::TextureFormatSettings high;
    high.all = {0, a::TextureCompression::High};
    JAGE_CHECK(a::texture_target(alpha, a::TextureRole::Color, "mobile-etc2", {}, {}).format == r::Format::Etc2Rgba8Srgb);
    JAGE_CHECK(a::texture_target(opaque, a::TextureRole::Color, "mobile-etc2", {}, {}).format == r::Format::Etc2Rgb8Srgb && a::texture_target(opaque, a::TextureRole::Color, "mobile-etc2", high, {}).format == r::Format::Etc2Rgb8Srgb);
    JAGE_CHECK(a::texture_target(linear, a::TextureRole::Color, "mobile-etc2", {}, {}).format == r::Format::Etc2Rgb8Unorm);
    JAGE_CHECK(a::texture_target(linear, a::TextureRole::Normal, "mobile-etc2", {}, {}).format == r::Format::EacRg11Unorm && a::texture_target(linear, a::TextureRole::Roughness, "mobile-etc2", {}, {}).format == r::Format::EacR11Unorm);
    JAGE_CHECK(a::texture_target(linear, a::TextureRole::Mask, "mobile-etc2", {}, {}).format == r::Format::Etc2Rgb8Unorm);
    a::Image mask_alpha = alpha;
    mask_alpha.srgb = false;
    JAGE_CHECK(a::texture_target(mask_alpha, a::TextureRole::Mask, "mobile-etc2", {}, {}).format == r::Format::Etc2Rgba8Unorm);  // smoothness in alpha stays
    a::Image hdr;
    a::convert(opaque, a::PixelFormat::RGBA32F, hdr);
    JAGE_CHECK(a::texture_target(hdr, a::TextureRole::Color, "mobile-etc2", {}, {}).format == r::Format::RGBA16Float);
    JAGE_CHECK(a::texture_target_reads_opacity("mobile-etc2", a::TextureRole::Color, a::TextureCompression::Normal) && !a::texture_target_reads_opacity("mobile-astc", a::TextureRole::Color, a::TextureCompression::Normal));
    JAGE_CHECK(!a::texture_target_reads_opacity("mobile-etc2", a::TextureRole::Normal, a::TextureCompression::Normal) && a::texture_target_reads_opacity("desktop", a::TextureRole::Color, a::TextureCompression::Low));
    // the settings key "mobile" applies to both mobile profiles; a profile's own key wins over it
    a::TextureFormatSettings fs;
    std::string error;
    jage::core::json::Object platforms;
    platforms.emplace_back("mobile", jage::core::json::Value(jage::core::json::Object{{"compression", jage::core::json::Value(std::string("none"))}}));
    platforms.emplace_back("mobile-etc2", jage::core::json::Value(jage::core::json::Object{{"max_size", jage::core::json::Value(std::int64_t{512})}}));
    JAGE_CHECK(a::parse_format_settings(jage::core::json::Value(jage::core::json::Object{{"platforms", jage::core::json::Value(std::move(platforms))}}), fs, error));
    JAGE_CHECK(a::texture_target(opaque, a::TextureRole::Color, "mobile-astc", fs, {}).format == r::Format::RGBA8Srgb);
    const a::TextureTarget etc2 = a::texture_target(opaque, a::TextureRole::Color, "mobile-etc2", fs, {});
    JAGE_CHECK(etc2.format == r::Format::Etc2Rgb8Srgb && etc2.max_size == 512);
    JAGE_CHECK(a::texture_target(opaque, a::TextureRole::Color, "desktop", fs, {}).format == r::Format::BC7Srgb);
    jage::core::json::Object bad{{"platforms", jage::core::json::Value(jage::core::json::Object{{"mobile-bc", jage::core::json::Value(jage::core::json::Object{})}})}};
    JAGE_CHECK(!a::parse_format_settings(jage::core::json::Value(std::move(bad)), fs, error) && error.find("mobile-bc") != std::string::npos);
}

// player.android_textures: distinct "astc" and "etc2", at least one; the first listed has derived.json, another derived-<format>.json.
JAGE_TEST(derive, the_texture_pack_list_reads_its_order_and_refuses_the_rest) {
    using jage::core::json::Value;
    a::TexturePacks packs;
    std::string error;
    const auto settings = [](std::string_view list) {
        Value v;
        jage::core::json::ParseError perr;
        (void)jage::core::json::parse(std::string(R"({"player": {"android_textures": )") + std::string(list) + "}}", v, perr);
        return v;
    };
    JAGE_CHECK(a::read_texture_packs(Value(jage::core::json::Object{}), packs, error) && packs.formats == std::vector<std::string>({"astc", "etc2"}));
    JAGE_CHECK(a::read_texture_packs(settings(R"(["etc2", "astc"])"), packs, error) && packs.formats == std::vector<std::string>({"etc2", "astc"}));
    JAGE_CHECK(a::texture_format_table_path(packs, "etc2") == "cache/textures/derived.json" && a::texture_format_table_path(packs, "astc") == "cache/textures/derived-astc.json");
    JAGE_CHECK(a::read_texture_packs(settings(R"(["etc2"])"), packs, error) && packs.formats == std::vector<std::string>({"etc2"}) && a::texture_format_pack("etc2") == "jage.textures-etc2");
    for (const char* bad : {R"("astc")", "[]", R"(["astc", "astc"])", R"(["astc", "bc7"])", "[1]"}) {
        error.clear();
        JAGE_CHECK(!a::read_texture_packs(settings(bad), packs, error) && error.starts_with("player.android_textures is ") && error.ends_with(R"(: a list of distinct "astc" and "etc2", at least one)"));
    }
    JAGE_CHECK(a::texture_format_profile("astc") == "mobile-astc" && a::texture_format_profile("etc2") == "mobile-etc2" && a::texture_format_profile("bc7").empty());
    JAGE_CHECK(a::texture_format_probe("astc") == r::Format::ASTC6x6Srgb && a::texture_format_probe("etc2") == r::Format::Etc2Rgb8Srgb);
}
