// ASTC (manual chapter 10, "ASTC"): JAGE's decoder against astcenc's, the error per role, bytes at any thread count, the container.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#include "jage/assets/image.hpp"
#include "jage/assets/texture.hpp"
#include "jage/core/sha256.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/test/test.hpp"

namespace a = jage::assets;
namespace p = jage::platform;
namespace r = jage::rhi;

namespace {
constexpr r::Format kAstc[] = {r::Format::ASTC4x4Unorm, r::Format::ASTC4x4Srgb, r::Format::ASTC5x5Unorm, r::Format::ASTC5x5Srgb,
                               r::Format::ASTC6x6Unorm, r::Format::ASTC6x6Srgb, r::Format::ASTC8x8Unorm, r::Format::ASTC8x8Srgb};

struct Lcg {
    std::uint32_t s;
    std::uint32_t next() { s = s * 1664525u + 1013904223u; return s; }
};

bool is_srgb(r::Format f) { return r::format_name(f).ends_with("-srgb"); }

// Gradients, hard edges, noise and a varying alpha: every endpoint mode family has something to fit.
a::Image pattern(std::uint32_t w, std::uint32_t h, bool srgb) {
    a::Image img;
    img.width = w; img.height = h; img.format = a::PixelFormat::RGBA8; img.srgb = srgb;
    img.pixels.resize(static_cast<std::size_t>(w) * h * 4);
    Lcg rng{12345u};
    for (std::uint32_t y = 0; y < h; ++y) for (std::uint32_t x = 0; x < w; ++x) {
        std::uint8_t* px = img.pixels.data() + (static_cast<std::size_t>(y) * w + x) * 4;
        const std::uint32_t n = rng.next() >> 24;
        px[0] = static_cast<std::uint8_t>(x * 255 / std::max(1u, w - 1));
        px[1] = static_cast<std::uint8_t>((y * 255 / std::max(1u, h - 1) + ((x / 5 + y / 3) % 2 ? 50 : 0)) & 0xFF);
        px[2] = static_cast<std::uint8_t>(x > w / 2 ? n : 255 - y * 3);
        px[3] = static_cast<std::uint8_t>(y < h / 3 ? 255 : 128 + (x * 127 / std::max(1u, w - 1)));
    }
    return img;
}

// A tangent-space normal map of overlapping domes, x and y in red and green as the shaders read them, z in blue, alpha not one.
a::Image domes(std::uint32_t w, std::uint32_t h) {
    a::Image img;
    img.width = w; img.height = h; img.format = a::PixelFormat::RGBA8; img.srgb = false;
    img.pixels.resize(static_cast<std::size_t>(w) * h * 4);
    for (std::uint32_t y = 0; y < h; ++y) for (std::uint32_t x = 0; x < w; ++x) {
        const double u = (static_cast<double>(x) + 0.5) / 12.0, v = (static_cast<double>(y) + 0.5) / 9.0;
        const double dx = 0.6 * std::cos(u * 2.1) * std::sin(v * 1.3), dy = 0.6 * std::sin(u * 0.7) * std::cos(v * 2.4);
        const double len = std::sqrt(dx * dx + dy * dy + 1.0);
        std::uint8_t* px = img.pixels.data() + (static_cast<std::size_t>(y) * w + x) * 4;
        px[0] = static_cast<std::uint8_t>(std::lround((-dx / len * 0.5 + 0.5) * 255.0));
        px[1] = static_cast<std::uint8_t>(std::lround((-dy / len * 0.5 + 0.5) * 255.0));
        px[2] = static_cast<std::uint8_t>(std::lround((1.0 / len * 0.5 + 0.5) * 255.0));
        px[3] = 77;
    }
    return img;
}

std::string fixtures() {
    std::string dir;
    if (p::get_env("JAGE_ASSETS_FIXTURES", dir)) return dir;
    return p::normalize(p::join(p::executable_directory(), "../../../engine/assets/tests/fixtures"));
}

// Blocks laid out 16 to a row; JAGE's decode and astcenc's of the same bytes, the number of texels that differ.
std::size_t decoders_differ(r::Format f, const std::vector<std::uint8_t>& blocks, std::size_t& valid) {
    const std::uint32_t bw = r::format_block_width(f), bh = r::format_block_height(f);
    const std::uint32_t count = static_cast<std::uint32_t>(blocks.size() / 16), columns = 16, rows = (count + columns - 1) / columns;
    std::vector<std::uint8_t> grid(static_cast<std::size_t>(columns) * rows * 16, 0);
    std::copy(blocks.begin(), blocks.end(), grid.begin());
    a::Image own, theirs;
    std::string error;
    if (!a::decode_texture(f, columns * bw, rows * bh, grid, own, error) || !a::decode_astc_reference(f, columns * bw, rows * bh, grid, theirs, error)) { std::printf("    %s\n", error.c_str()); return ~std::size_t{0}; }
    std::vector<std::uint8_t> ok;
    valid = 0;
    if (a::astc_reference_valid_blocks(f, grid, ok)) for (std::size_t i = 0; i < count; ++i) valid += ok[i];
    std::size_t differ = 0;
    for (std::size_t i = 0; i < own.pixels.size(); i += 4)
        if (!std::equal(own.pixels.begin() + static_cast<std::ptrdiff_t>(i), own.pixels.begin() + static_cast<std::ptrdiff_t>(i) + 4, theirs.pixels.begin() + static_cast<std::ptrdiff_t>(i))) ++differ;
    return differ;
}

a::Image round_trip(const a::Image& img, a::TextureRole role, r::Format f, int quality) {
    std::vector<std::uint8_t> enc;
    a::Image back;
    std::string error;
    if (!a::encode_texture(img, role, f, quality, enc, error) || !a::decode_texture(f, img.width, img.height, enc, back, error)) std::printf("    %s: %s\n", std::string(r::format_name(f)).c_str(), error.c_str());
    back.srgb = img.srgb;
    return back;
}
}  // namespace

JAGE_TEST(astc, jages_decoder_matches_astcenc_bit_for_bit) {
    if (!a::astc_encoder_available()) { std::printf("    a build without the ASTC encoder: skipped\n"); return; }
    for (const r::Format f : kAstc) {
        // encoded blocks of three roles (RGBA, luminance, two channels), every one with bits flipped, and random bytes
        std::vector<std::uint8_t> blocks;
        std::string error;
        a::Image colour = pattern(53, 37, is_srgb(f));
        for (const a::TextureRole role : {a::TextureRole::Color, a::TextureRole::Roughness, a::TextureRole::Normal}) {
            std::vector<std::uint8_t> enc;
            JAGE_CHECK(a::encode_texture(role == a::TextureRole::Normal ? domes(53, 37) : colour, role, f, 1, enc, error));
            blocks.insert(blocks.end(), enc.begin(), enc.end());
        }
        const std::size_t encoded = blocks.size();
        Lcg rng{static_cast<std::uint32_t>(f) * 7919u};
        for (std::size_t b = 0; b < encoded; b += 16)
            for (int k = 0; k < 6; ++k) {
                std::vector<std::uint8_t> block(blocks.begin() + static_cast<std::ptrdiff_t>(b), blocks.begin() + static_cast<std::ptrdiff_t>(b) + 16);
                const std::uint32_t bit = rng.next() >> 25;
                block[bit / 8] = static_cast<std::uint8_t>(block[bit / 8] ^ (1u << (bit % 8)));
                blocks.insert(blocks.end(), block.begin(), block.end());
            }
        for (int i = 0; i < 4096 * 16; ++i) blocks.push_back(static_cast<std::uint8_t>(rng.next() >> 24));
        std::size_t valid = 0;
        const std::size_t differ = decoders_differ(f, blocks, valid);
        std::printf("    %s: %zu blocks (%zu valid for astcenc), %zu texels differ\n", std::string(r::format_name(f)).c_str(), blocks.size() / 16, valid, differ);
        JAGE_CHECK(differ == 0 && valid > encoded / 16);
    }
}

JAGE_TEST(astc, each_role_keeps_its_error_bound) {
    if (!a::astc_encoder_available()) { std::printf("    a build without the ASTC encoder: skipped\n"); return; }
    a::Image photo;
    std::vector<std::uint8_t> png;
    std::string error;
    JAGE_CHECK(p::read_file(p::join(fixtures(), "tiff/rgb8_lzw_noise.tif.png"), png) && a::decode_image(png, photo, error));
    const a::Image colour = pattern(96, 64, true), normal = domes(96, 64);
    // colour PSNR in dB per footprint at medium quality, BC7 and BC1 beside them
    struct Bound { r::Format f; double pattern_db; };
    const Bound colour_bounds[] = {{r::Format::ASTC4x4Srgb, 31.5}, {r::Format::ASTC5x5Srgb, 27.5}, {r::Format::ASTC6x6Srgb, 23.0}, {r::Format::ASTC8x8Srgb, 20.0}};
    for (const Bound& b : colour_bounds) {
        const double db = a::psnr(colour, round_trip(colour, a::TextureRole::Color, b.f, 1));
        std::printf("    colour %s: %.2f dB, noise photo %.2f dB\n", std::string(r::format_name(b.f)).c_str(), db, a::psnr(photo, round_trip(photo, a::TextureRole::Color, b.f, 1)));
        JAGE_CHECK(db > b.pattern_db);
    }
    std::printf("    colour bc7-srgb: %.2f dB, bc1-srgb %.2f dB\n", a::psnr(colour, round_trip(colour, a::TextureRole::Color, r::Format::BC7Srgb, 1)), a::psnr(colour, round_trip(colour, a::TextureRole::Color, r::Format::BC1Srgb, 1)));
    // normals: x and y kept, alpha exactly one (the shaders' unpack multiplies x by it, as with BC5's implicit one)
    const r::Format normal_formats[] = {r::Format::ASTC4x4Unorm, r::Format::ASTC5x5Unorm, r::Format::ASTC6x6Unorm};
    const double normal_bounds[] = {0.6, 0.9, 1.1};
    for (std::size_t i = 0; i < std::size(normal_formats); ++i) {
        const a::Image back = round_trip(normal, a::TextureRole::Normal, normal_formats[i], 1);
        const a::NormalError e = a::normal_angular_error(normal, back);
        // the source's alpha (77) and z (blue) are replaced by one and zero, as BC5 decodes
        bool alpha_one = back.pixels.size() == normal.pixels.size();
        double blue = 0;
        for (std::size_t t = 3; t < back.pixels.size(); t += 4) { alpha_one = alpha_one && back.pixels[t] == 255; blue += back.pixels[t - 1]; }
        blue /= static_cast<double>(back.pixels.size() / 4);
        std::printf("    normal %s: %.3f deg mean, %.2f max\n", std::string(r::format_name(normal_formats[i])).c_str(), e.mean_degrees, e.max_degrees);
        JAGE_CHECK(e.mean_degrees < normal_bounds[i] && alpha_one && blue < 8.0);
    }
    const a::NormalError bc5 = a::normal_angular_error(normal, round_trip(normal, a::TextureRole::Normal, r::Format::BC5Unorm, 1));
    std::printf("    normal bc5-unorm: %.3f deg mean, %.2f max\n", bc5.mean_degrees, bc5.max_degrees);
    // single channel: red carried, green and blue equal to it so a mask read of any channel sees the value
    const a::Image back = round_trip(colour, a::TextureRole::Roughness, r::Format::ASTC6x6Unorm, 1);
    double err = 0;
    bool grey = back.pixels.size() == colour.pixels.size();
    for (std::size_t t = 0; grey && t < back.pixels.size(); t += 4) { err += std::abs(static_cast<int>(back.pixels[t]) - static_cast<int>(colour.pixels[t])); grey = back.pixels[t + 1] == back.pixels[t] && back.pixels[t + 2] == back.pixels[t]; }
    std::printf("    roughness astc-6x6-unorm: mean red error %.2f levels\n", err / (static_cast<double>(back.pixels.size()) / 4.0));
    JAGE_CHECK(grey && err / (static_cast<double>(back.pixels.size()) / 4.0) < 3.0);
}

JAGE_TEST(astc, bytes_are_the_same_at_any_thread_count) {
    if (!a::astc_encoder_available()) { std::printf("    a build without the ASTC encoder: skipped\n"); return; }
    // 75 block rows of 4x4: ten strips, the last one short
    const a::Image img = pattern(70, 300, true);
    std::vector<std::uint8_t> inline_bytes, pooled;
    std::string error;
    JAGE_CHECK(!jage::jobs::started() && a::encode_texture(img, a::TextureRole::Color, r::Format::ASTC4x4Srgb, 1, inline_bytes, error));
    jage::jobs::start(4);
    JAGE_CHECK(a::encode_texture(img, a::TextureRole::Color, r::Format::ASTC4x4Srgb, 1, pooled, error));
    jage::jobs::stop();
    jage::jobs::start(13);
    std::vector<std::uint8_t> wide;
    JAGE_CHECK(a::encode_texture(img, a::TextureRole::Color, r::Format::ASTC4x4Srgb, 1, wide, error));
    jage::jobs::stop();
    std::printf("    inline, 4 and 13 workers: sha256 %s\n", jage::core::sha256(inline_bytes).hex().c_str());
    JAGE_CHECK(!inline_bytes.empty() && inline_bytes == pooled && inline_bytes == wide);
    // a block reads only its own texels: the top 9 rows of blocks alone (one strip and a row of the next) are the whole image's first blocks
    a::Image top = img;
    top.height = 36;
    top.pixels.resize(static_cast<std::size_t>(70) * 36 * 4);
    std::vector<std::uint8_t> top_bytes;
    JAGE_CHECK(a::encode_texture(top, a::TextureRole::Color, r::Format::ASTC4x4Srgb, 1, top_bytes, error));
    JAGE_CHECK(top_bytes.size() == 18 * 9 * 16 && std::equal(top_bytes.begin(), top_bytes.end(), inline_bytes.begin()));
}

JAGE_TEST(astc, the_mobile_derivation_carries_partial_blocks_at_every_mip) {
    if (!a::astc_encoder_available()) { std::printf("    a build without the ASTC encoder: skipped\n"); return; }
    a::Image img = pattern(40, 24, true);
    for (std::size_t i = 3; i < img.pixels.size(); i += 4) img.pixels[i] = 255;
    const a::TextureTarget t = a::texture_target(img, a::TextureRole::Color, "mobile-astc", {}, {});
    JAGE_CHECK(t.format == r::Format::ASTC6x6Srgb && t.max_size == 2048);
    const jage::test::TempDir dir("astc-derive", false);
    a::TextureBlob blob, again;
    std::string error;
    {
        a::DerivationCache cache(dir.path());
        const jage::core::Sha256 hash = jage::core::sha256(img.pixels);
        JAGE_CHECK(a::derive_texture(cache, img, a::TextureRole::Color, hash, t, blob, error) && a::derive_texture(cache, img, a::TextureRole::Color, hash, t, again, error) && cache.hits() == 1);
        // the ASTC key differs from the same target's in another format
        a::TextureTarget bc = t;
        bc.format = r::Format::BC7Srgb;
        JAGE_CHECK(a::texture_derivation_key(hash, t) != a::texture_derivation_key(hash, bc));
    }
    // 40x24, 20x12, 10x6, 5x3, 2x1, 1x1: 7x4, 4x2, 2x1 and then one block per level
    const std::uint32_t blocks[] = {28, 8, 2, 1, 1, 1};
    JAGE_CHECK(blob.format == r::Format::ASTC6x6Srgb && blob.mips.size() == 6);
    for (std::size_t m = 0; m < std::min<std::size_t>(6, blob.mips.size()); ++m) JAGE_CHECK(blob.mips[m].bytes.size() == blocks[m] * 16);
    a::TextureBlob rt;
    const std::vector<std::uint8_t> bytes = a::serialize_texture(blob);
    JAGE_CHECK(a::deserialize_texture(bytes, rt) && a::serialize_texture(rt) == bytes && a::serialize_texture(again) == bytes);
    // a mip one block short does not read
    a::TextureBlob shortened = blob;
    shortened.mips[0].bytes.resize(27 * 16);
    JAGE_CHECK(!a::deserialize_texture(a::serialize_texture(shortened), rt));
    // the round trip stays near the source
    a::Image back;
    JAGE_CHECK(a::decode_texture(blob.format, 40, 24, blob.mips[0].bytes, back, error) && back.width == 40 && back.height == 24);
    back.srgb = true;
    std::printf("    40x24 astc-6x6-srgb mip 0: %.2f dB\n", a::psnr(img, back));
    JAGE_CHECK(a::psnr(img, back) > 20.0);
}
