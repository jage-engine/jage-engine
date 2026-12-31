// ETC2 and EAC codecs: spec known-answer vectors, all 5 ETC2 modes, encode/decode quality, thread determinism, partial mips and decode bench.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "jage/assets/texture.hpp"
#include "jage/core/command.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/json.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/test/test.hpp"

namespace a = jage::assets;
namespace r = jage::rhi;

namespace {

int etc2_mode(const std::uint8_t* b) noexcept {
    const std::uint32_t w0 = (static_cast<std::uint32_t>(b[0]) << 24) | (static_cast<std::uint32_t>(b[1]) << 16) |
                             (static_cast<std::uint32_t>(b[2]) << 8) | static_cast<std::uint32_t>(b[3]);
    if (((w0 >> 1) & 1u) == 0) return 0;  // Individual
    auto sext3 = [](std::uint32_t v) { return (v & 4u) != 0 ? static_cast<int>(v) - 8 : static_cast<int>(v); };
    const int r0 = static_cast<int>((w0 >> 27) & 31u) + sext3((w0 >> 24) & 7u);
    const int g0 = static_cast<int>((w0 >> 19) & 31u) + sext3((w0 >> 16) & 7u);
    const int b0 = static_cast<int>((w0 >> 11) & 31u) + sext3((w0 >> 8) & 7u);
    if (r0 < 0 || r0 > 31) return 2;      // T
    if (g0 < 0 || g0 > 31) return 3;      // H
    if (b0 < 0 || b0 > 31) return 4;      // Planar
    return 1;                             // Differential
}

a::Image multi_pattern(std::uint32_t w, std::uint32_t h, bool srgb) {
    a::Image img;
    img.width = w; img.height = h; img.format = a::PixelFormat::RGBA8; img.channels = 4; img.srgb = srgb;
    img.pixels.resize(static_cast<std::size_t>(w) * h * 4);
    std::uint32_t rng = 0x2155BEEFu;
    for (std::uint32_t y = 0; y < h; ++y) for (std::uint32_t x = 0; x < w; ++x) {
        rng = rng * 1664525u + 1013904223u;
        std::uint8_t* p = img.pixels.data() + (static_cast<std::size_t>(y) * w + x) * 4;
        if (x < w / 2 && y < h / 2) {
            p[0] = static_cast<std::uint8_t>((x * 255u) / std::max(1u, w / 2 - 1));
            p[1] = static_cast<std::uint8_t>((y * 255u) / std::max(1u, h / 2 - 1));
            p[2] = static_cast<std::uint8_t>(((x + y) * 127u) / std::max(1u, w / 2 + h / 2 - 2));
            p[3] = static_cast<std::uint8_t>(255u - (x * 200u) / std::max(1u, w / 2 - 1));
        } else if (x >= w / 2 && y < h / 2) {
            const bool hi = ((x / 3 + y / 5) & 1u) != 0;
            p[0] = hi ? 238 : 26;
            p[1] = hi ? 186 : 44;
            p[2] = hi ? 54 : 196;
            p[3] = hi ? 245 : 70;
        } else if (x < w / 2 && y >= h / 2) {
            p[0] = static_cast<std::uint8_t>(64 + ((x * 120u) / std::max(1u, w / 2)));
            p[1] = static_cast<std::uint8_t>(64 + (((y - h / 2) * 120u) / std::max(1u, h / 2)));
            p[2] = 220;
            p[3] = static_cast<std::uint8_t>(30 + ((x * 220u) / std::max(1u, w / 2)));
        } else {
            p[0] = static_cast<std::uint8_t>(60 + ((rng >> 25) & 127u));
            p[1] = static_cast<std::uint8_t>(80 + ((rng >> 18) & 127u));
            p[2] = static_cast<std::uint8_t>(40 + ((rng >> 11) & 127u));
            p[3] = static_cast<std::uint8_t>(100 + ((rng >> 24) & 155u));
        }
    }
    return img;
}

double channel_psnr(const a::Image& ref, const a::Image& got, std::size_t ch) noexcept {
    double mse = 0.0;
    const std::size_t n = static_cast<std::size_t>(ref.width) * ref.height;
    for (std::size_t i = 0; i < n; ++i) {
        const double d = static_cast<double>(ref.pixels[i * 4 + ch]) - static_cast<double>(got.pixels[i * 4 + ch]);
        mse += d * d;
    }
    if (n == 0 || mse == 0.0) return 99.0;
    mse /= static_cast<double>(n);
    return 10.0 * std::log10(255.0 * 255.0 / mse);
}

}  // namespace

JAGE_TEST(etc2, all_five_etc2_modes_and_eac_blocks_decode_per_spec) {
    // 1. Individual mode (diff=0, flip=0): left=(0xF->255,0,0) table 0 (+2), right=(0,0xF->255,0) table 0 (+2), all indices 00
    {
        const std::uint8_t blk[8] = {0xF0, 0x0F, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
        JAGE_CHECK(etc2_mode(blk) == 0);
        std::uint8_t px[64];
        a::decode_etc2_rgb_block(blk, px);
        JAGE_CHECK(px[0] == 255 && px[1] == 2 && px[2] == 2 && px[3] == 255);      // (0,0) left
        JAGE_CHECK(px[8] == 2 && px[9] == 255 && px[10] == 2 && px[11] == 255);    // (2,0) right
    }
    // 2. Differential mode (diff=1, flip=1): top=(16->132, 8->66, 4->33) table 0 (+2), bot=(18->148, 6->49, 4->33) table 0 (+2)
    {
        const std::uint8_t blk[8] = {0x82, 0x46, 0x20, 0x03, 0x00, 0x00, 0x00, 0x00};
        JAGE_CHECK(etc2_mode(blk) == 1);
        std::uint8_t px[64];
        a::decode_etc2_rgb_block(blk, px);
        JAGE_CHECK(px[0] == 134 && px[1] == 68 && px[2] == 35);                    // (0,0) top
        JAGE_CHECK(px[32] == 150 && px[33] == 51 && px[34] == 35);                 // (0,2) bottom
    }
    // 3. T mode (diff=1, R+dR overflows: R=0, dR=-1 -> R1=0x03, G1=0x5, B1=0xA, R2=0x8, G2=0x8, B2=0x8, d_idx=3 -> d=16)
    {
        // R1a=0, R1b=3 (neg_r: r_hi=0, dr_sign=1 -> byte0 = 0x07), G1=5,B1=A -> 0x5A, R2=8,G2=8 -> 0x88, B2=8,da=1,diff=1,db=1 -> 0x87
        const std::uint8_t blk[8] = {0x07, 0x5A, 0x88, 0x87, 0x00, 0x01, 0x00, 0x02};
        JAGE_CHECK(etc2_mode(blk) == 2);
        std::uint8_t px[64];
        a::decode_etc2_rgb_block(blk, px);
        // p=0 -> idx 2 (c1), p=1 -> idx 1 (c1+16), p=2 -> idx 0 (c0)
        JAGE_CHECK(px[0] == 136 && px[1] == 136 && px[2] == 136);
        JAGE_CHECK(px[16] == 152 && px[17] == 152 && px[18] == 152);
        JAGE_CHECK(px[32] == 51 && px[33] == 85 && px[34] == 170);
    }
    // 4. H mode (diff=1, R valid, G overflows): c0=(204,68,34), c1=(34,136,204), d_idx=5 -> d=32
    {
        const std::uint8_t spec_blk[8] = {0x62, 0x05, 0x14, 0x66, 0x00, 0x0C, 0x00, 0x0A};
        JAGE_CHECK(etc2_mode(spec_blk) == 3);
        std::uint8_t px[64];
        a::decode_etc2_rgb_block(spec_blk, px);
        JAGE_CHECK(px[0] == 236 && px[1] == 100 && px[2] == 66);   // (0,0) idx 0: c0+32
        JAGE_CHECK(px[16] == 172 && px[17] == 36 && px[18] == 2);  // (0,1) idx 1: c0-32
        JAGE_CHECK(px[32] == 66 && px[33] == 168 && px[34] == 236); // (0,2) idx 2: c1+32
        JAGE_CHECK(px[48] == 2 && px[49] == 104 && px[50] == 172);  // (0,3) idx 3: c1-32
        // Encoding the exact 4-colour H-mode palette must select H mode (mode 3) with zero error
        const std::uint8_t pal4[4][3] = {{236, 100, 66}, {172, 36, 2}, {66, 168, 236}, {2, 104, 172}};
        std::uint8_t rgba[64];
        for (int i = 0; i < 16; ++i) {
            const int k = (i + (i >> 2)) & 3;
            rgba[i * 4] = pal4[k][0]; rgba[i * 4 + 1] = pal4[k][1]; rgba[i * 4 + 2] = pal4[k][2]; rgba[i * 4 + 3] = 255;
        }
        std::uint8_t enc[8];
        a::encode_etc2_rgb_block(rgba, enc, 1);
        JAGE_CHECK(etc2_mode(enc) == 3);
        std::uint8_t dec[64];
        a::decode_etc2_rgb_block(enc, dec);
        JAGE_CHECK(std::memcmp(dec, rgba, 64) == 0);
    }
    // 5. Planar mode: known-answer 8-byte spec vector and smooth linear RGB ramp encode
    {
        const std::uint8_t spec_blk[8] = {0x10, 0x20, 0x06, 0x72, 0x41, 0x83, 0x18, 0x0C};
        JAGE_CHECK(etc2_mode(spec_blk) == 4);
        std::uint8_t px[64];
        a::decode_etc2_rgb_block(spec_blk, px);
        JAGE_CHECK(px[0] == 32 && px[1] == 32 && px[2] == 16);      // (0,0)
        JAGE_CHECK(px[12] == 178 && px[13] == 56 && px[14] == 150); // (3,0)
        JAGE_CHECK(px[48] == 81 && px[49] == 153 && px[50] == 40);  // (0,3)
        std::uint8_t rgba[64];
        for (int y = 0; y < 4; ++y) for (int x = 0; x < 4; ++x) {
            std::uint8_t* p = rgba + (y * 4 + x) * 4;
            p[0] = static_cast<std::uint8_t>(20 + x * 50 + y * 20);
            p[1] = static_cast<std::uint8_t>(10 + x * 30 + y * 45);
            p[2] = static_cast<std::uint8_t>(200 - x * 35 - y * 20);
            p[3] = 255;
        }
        std::uint8_t blk[8];
        a::encode_etc2_rgb_block(rgba, blk, 1);
        JAGE_CHECK(etc2_mode(blk) == 4);
        std::uint8_t dec[64];
        a::decode_etc2_rgb_block(blk, dec);
        int worst = 0;
        for (int i = 0; i < 64; ++i) worst = std::max(worst, std::abs(static_cast<int>(dec[i]) - static_cast<int>(rgba[i])));
        JAGE_CHECK(worst <= 3);
    }
    // 6. EAC 8-bit alpha (ETC2 RGBA8): mult=0 flat alpha and mult>0 varying alpha decode per spec
    {
        const std::uint8_t flat_a[16] = {0x55, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xF0, 0x0F, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
        std::uint8_t px[64];
        a::decode_etc2_rgba_block(flat_a, px);
        for (int i = 0; i < 16; ++i) JAGE_CHECK(px[i * 4 + 3] == 0x55);
        const std::uint8_t var_a[16] = {0x64, 0x30, 0x8F, 0x80, 0x00, 0x00, 0x00, 0x00, 0xF0, 0x0F, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
        a::decode_etc2_rgba_block(var_a, px);
        JAGE_CHECK(px[3] == 106 && px[19] == 55 && px[35] == 142);  // (0,0)=100+2*3, (0,1)=100-15*3, (0,2)=100+14*3
    }
    // 7. EAC R11 UNORM: mult=0 flat block and mult>0 ramp block decode per spec
    {
        const std::uint8_t flat[8] = {128, 0x0D, 0x92, 0x49, 0x24, 0x92, 0x49, 0x24};  // base=128, mult=0, tab=13 (idx 4 -> mod 0): (128*8+4)=1028 -> (1028*255+1023)/2047 = 128
        std::uint8_t out[16];
        a::decode_eac_r11_block(flat, out);
        for (int i = 0; i < 16; ++i) JAGE_CHECK(out[i] == 128);
        std::uint8_t ramp16[16];
        for (int i = 0; i < 16; ++i) ramp16[i] = static_cast<std::uint8_t>(i * 17);
        std::uint8_t enc[8];
        a::encode_eac_r11_block(ramp16, enc, 1);
        a::decode_eac_r11_block(enc, out);
        int worst = 0;
        for (int i = 0; i < 16; ++i) worst = std::max(worst, std::abs(static_cast<int>(out[i]) - static_cast<int>(ramp16[i])));
        std::printf("    eac-r11 16-level full ramp max error: %d\n", worst);
        JAGE_CHECK(worst <= 18);
    }
}

JAGE_TEST(etc2, every_etc2_and_eac_format_encodes_and_decodes_within_bound) {
    const a::Image img = multi_pattern(64, 48, true);
    a::Image norm;
    norm.width = 64; norm.height = 48; norm.format = a::PixelFormat::RGBA8; norm.channels = 4; norm.srgb = false;
    norm.pixels.resize(64 * 48 * 4);
    for (std::uint32_t y = 0; y < 48; ++y) for (std::uint32_t x = 0; x < 64; ++x) {
        const double nx = (static_cast<double>(x) / 63.0 - 0.5) * 1.3;
        const double ny = (static_cast<double>(y) / 47.0 - 0.5) * 1.3;
        const double nz = std::sqrt(std::max(0.01, 1.0 - nx * nx - ny * ny));
        const double len = std::sqrt(nx * nx + ny * ny + nz * nz);
        std::uint8_t* p = norm.pixels.data() + (static_cast<std::size_t>(y) * 64 + x) * 4;
        p[0] = static_cast<std::uint8_t>(std::lround((nx / len * 0.5 + 0.5) * 255.0));
        p[1] = static_cast<std::uint8_t>(std::lround((ny / len * 0.5 + 0.5) * 255.0));
        p[2] = static_cast<std::uint8_t>(std::lround((nz / len * 0.5 + 0.5) * 255.0));
        p[3] = 255;
    }

    const r::Format all[] = {r::Format::Etc2Rgb8Srgb, r::Format::Etc2Rgb8Unorm, r::Format::Etc2Rgba8Srgb, r::Format::Etc2Rgba8Unorm, r::Format::EacR11Unorm, r::Format::EacRg11Unorm};
    for (const r::Format fmt : all) JAGE_CHECK(a::texture_format_decodable(fmt));

    std::string error;
    for (const r::Format fmt : {r::Format::Etc2Rgb8Srgb, r::Format::Etc2Rgb8Unorm, r::Format::Etc2Rgba8Srgb, r::Format::Etc2Rgba8Unorm}) {
        std::vector<std::uint8_t> bytes;
        a::Image back;
        JAGE_CHECK(a::encode_texture(img, a::TextureRole::Color, fmt, 1, bytes, error));
        JAGE_CHECK(bytes.size() == (64 / 4) * (48 / 4) * r::format_bytes_per_block(fmt));
        JAGE_CHECK(a::decode_texture(fmt, 64, 48, bytes, back, error));
        JAGE_CHECK(back.width == 64 && back.height == 48 && back.srgb == r::format_is_srgb(fmt));
        const double rgb_db = a::psnr(img, back);
        std::printf("    %.*s: RGB PSNR %.2f dB", static_cast<int>(r::format_name(fmt).size()), r::format_name(fmt).data(), rgb_db);
        JAGE_CHECK(rgb_db > 25.5);
        if (fmt == r::Format::Etc2Rgba8Srgb || fmt == r::Format::Etc2Rgba8Unorm) {
            const double a_db = channel_psnr(img, back, 3);
            std::printf(", alpha PSNR %.2f dB", a_db);
            JAGE_CHECK(a_db > 36.0);
        } else {
            for (std::size_t i = 3; i < back.pixels.size(); i += 4) JAGE_CHECK(back.pixels[i] == 255);
        }
        std::printf("\n");
    }

    // EAC R11 UNORM (single channel roughness/height)
    {
        std::vector<std::uint8_t> bytes;
        a::Image back;
        JAGE_CHECK(a::encode_texture(img, a::TextureRole::Roughness, r::Format::EacR11Unorm, 1, bytes, error));
        JAGE_CHECK(bytes.size() == (64 / 4) * (48 / 4) * 8);
        JAGE_CHECK(a::decode_texture(r::Format::EacR11Unorm, 64, 48, bytes, back, error));
        const double r_db = channel_psnr(img, back, 0);
        std::printf("    eac-r11-unorm: R PSNR %.2f dB\n", r_db);
        JAGE_CHECK(r_db > 36.0);
    }

    // EAC RG11 UNORM (normal map)
    {
        std::vector<std::uint8_t> bytes;
        a::Image back;
        JAGE_CHECK(a::encode_texture(norm, a::TextureRole::Normal, r::Format::EacRg11Unorm, 1, bytes, error));
        JAGE_CHECK(bytes.size() == (64 / 4) * (48 / 4) * 16);
        JAGE_CHECK(a::decode_texture(r::Format::EacRg11Unorm, 64, 48, bytes, back, error));
        const a::NormalError ne = a::normal_angular_error(norm, back);
        std::printf("    eac-rg11-unorm: normal angle %.3f deg mean %.2f max\n", ne.mean_degrees, ne.max_degrees);
        JAGE_CHECK(ne.mean_degrees < 0.6 && ne.max_degrees < 3.0);
    }
}

JAGE_TEST(etc2, etc2_bytes_are_the_same_at_any_thread_count) {
    const a::Image img = multi_pattern(70, 54, true);
    std::vector<std::uint8_t> serial_rgba, serial_rg11, pool4_rgba, pool4_rg11, pool8_rgba, pool8_rg11;
    std::string error;
    JAGE_CHECK(!jage::jobs::started());
    JAGE_CHECK(a::encode_texture(img, a::TextureRole::Color, r::Format::Etc2Rgba8Srgb, 1, serial_rgba, error));
    JAGE_CHECK(a::encode_texture(img, a::TextureRole::Normal, r::Format::EacRg11Unorm, 1, serial_rg11, error));
    jage::jobs::start(4);
    JAGE_CHECK(a::encode_texture(img, a::TextureRole::Color, r::Format::Etc2Rgba8Srgb, 1, pool4_rgba, error));
    JAGE_CHECK(a::encode_texture(img, a::TextureRole::Normal, r::Format::EacRg11Unorm, 1, pool4_rg11, error));
    jage::jobs::stop();
    jage::jobs::start(8);
    JAGE_CHECK(a::encode_texture(img, a::TextureRole::Color, r::Format::Etc2Rgba8Srgb, 1, pool8_rgba, error));
    JAGE_CHECK(a::encode_texture(img, a::TextureRole::Normal, r::Format::EacRg11Unorm, 1, pool8_rg11, error));
    jage::jobs::stop();
    JAGE_CHECK(serial_rgba == pool4_rgba && serial_rgba == pool8_rgba);
    JAGE_CHECK(serial_rg11 == pool4_rg11 && serial_rg11 == pool8_rg11);
}

JAGE_TEST(etc2, etc2_partial_block_mips_and_container_round_trip) {
    const a::Image img = multi_pattern(29, 13, true);
    a::TextureTarget t;
    t.format = r::Format::Etc2Rgba8Srgb;
    t.quality = 0;
    const jage::test::TempDir dir("etc2-derive", false);
    a::TextureBlob blob, again;
    std::string error;
    {
        a::DerivationCache cache(dir.path());
        const jage::core::Sha256 h = jage::core::sha256(img.pixels);
        JAGE_CHECK(a::derive_texture(cache, img, a::TextureRole::Color, h, t, blob, error));
        JAGE_CHECK(a::derive_texture(cache, img, a::TextureRole::Color, h, t, again, error) && cache.hits() == 1);
    }
    // 29x13, 14x6, 7x3, 3x1, 1x1 -> 8x4, 4x2, 2x1, 1x1, 1x1 blocks
    const std::uint32_t blocks[] = {32, 8, 2, 1, 1};
    JAGE_CHECK(blob.format == r::Format::Etc2Rgba8Srgb && blob.mips.size() == 5);
    for (std::size_t m = 0; m < std::min<std::size_t>(5, blob.mips.size()); ++m) JAGE_CHECK(blob.mips[m].bytes.size() == blocks[m] * 16);
    a::TextureBlob rt;
    const std::vector<std::uint8_t> raw = a::serialize_texture(blob);
    JAGE_CHECK(a::deserialize_texture(raw, rt) && a::serialize_texture(rt) == raw && a::serialize_texture(again) == raw);
    a::TextureBlob shortened = blob;
    shortened.mips[0].bytes.resize(31 * 16);
    JAGE_CHECK(!a::deserialize_texture(a::serialize_texture(shortened), rt));
}

JAGE_TEST(etc2, texture_decode_bench_runs_and_reports_json) {
    // Validate embedded no-encoder ASTC fallback blocks for all 4 footprints
    for (const r::Format fmt : {r::Format::ASTC4x4Srgb, r::Format::ASTC5x5Unorm, r::Format::ASTC6x6Srgb, r::Format::ASTC8x8Srgb}) {
        const std::vector<std::uint8_t> blks = a::decode_bench_fallback_astc_blocks(fmt, 32, 32);
        JAGE_CHECK(!blks.empty() && (blks.size() % 16) == 0);
        for (std::size_t i = 0; i < blks.size(); i += 16) JAGE_CHECK(!(blks[i] == 0xFC && (blks[i + 1] & 1u) == 1u));
        a::Image dec;
        std::string error;
        JAGE_CHECK(a::decode_texture(fmt, 32, 32, blks, dec, error));
        if (a::astc_encoder_available()) {
            std::vector<std::uint8_t> valid;
            JAGE_CHECK(a::astc_reference_valid_blocks(fmt, blks, valid));
            for (const std::uint8_t v : valid) JAGE_CHECK(v != 0);
        }
    }
    // Synthetic JSON run
    std::string out;
    const std::string_view args[] = {"--size", "64", "--repeats", "1", "--json"};
    JAGE_CHECK(a::run_texture_decode_bench_captured(args, out) == 0);
    JAGE_CHECK(!out.empty() && out.back() == '\n');
    jage::core::json::Value doc;
    jage::core::json::ParseError pe;
    JAGE_CHECK(jage::core::json::parse(out, doc, pe));
    const auto* src = doc.find("source");
    const auto* fmts = doc.find("formats");
    JAGE_CHECK(src != nullptr && src->as_string() == "synthetic:64x64");
    JAGE_CHECK(fmts != nullptr && fmts->type() == jage::core::json::Type::Array && fmts->as_array().size() == 8);
    for (const jage::core::json::Value& row : fmts->as_array()) {
        const auto* mp = row.find("mp_per_s");
        JAGE_CHECK(mp != nullptr && mp->as_double() > 0.0);
    }
    // Pre-encoded --from-dir run on .jagetex blobs
    const jage::test::TempDir dir("etc2-bench-dir", true);
    const a::Image img = multi_pattern(32, 32, true);
    a::TextureBlob blob;
    blob.format = r::Format::Etc2Rgba8Srgb;
    blob.width = 32; blob.height = 32; blob.srgb = true;
    a::TextureMip mip;
    mip.width = 32; mip.height = 32;
    std::string err;
    JAGE_CHECK(a::encode_texture(img, a::TextureRole::Color, blob.format, 1, mip.bytes, err));
    blob.mips.push_back(std::move(mip));
    const std::vector<std::uint8_t> raw = a::serialize_texture(blob);
    JAGE_CHECK(jage::platform::write_file(jage::platform::join(dir.path(), "sample.jagetex"), raw));
    const std::string_view dir_args[] = {"--from-dir", dir.path(), "--repeats", "1", "--json"};
    JAGE_CHECK(a::run_texture_decode_bench_captured(dir_args, out) == 0);
    JAGE_CHECK(jage::core::json::parse(out, doc, pe) && doc.find("formats") != nullptr && doc.find("formats")->as_array().size() == 1);
    // Error handling: mutually exclusive flags and empty --project
    const std::string_view conflict[] = {"--size", "64", "--project", dir.path()};
    JAGE_CHECK(a::run_texture_decode_bench_captured(conflict, out) == 2);
    const jage::test::TempDir empty_dir("etc2-bench-empty", true);
    const std::string_view empty_proj[] = {"--project", empty_dir.path()};
    JAGE_CHECK(a::run_texture_decode_bench_captured(empty_proj, out) == 1);
}
