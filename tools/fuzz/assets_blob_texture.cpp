// The GPU texture container "JAGETEX3" a cache server hands back: deserialize_texture on any bytes returns the mips or false.
#include <algorithm>
#include <iterator>
#include <string>

#include "blob_checks.hpp"
#include "fuzz.hpp"
#include "jage/assets/texture.hpp"

namespace {

int run(std::span<const std::uint8_t> input) {
    jage::assets::TextureBlob blob;
    if (!jage::assets::deserialize_texture(input, blob)) return 0;
    jage::fuzz::blob_checks::require_texture(blob);
    // the block-compressed ones decode on the CPU where a device lacks the format: the decoder is the consumer
    jage::assets::Image decoded;
    std::string error;
    for (const jage::assets::TextureMip& m : blob.mips) if (m.width <= 256 && m.height <= 256) (void)jage::assets::decode_texture(blob.format, m.width, m.height, m.bytes, decoded, error);
    const jage::fuzz::Bytes written = jage::assets::serialize_texture(blob);
    jage::assets::TextureBlob again;
    JAGE_FUZZ_REQUIRE(jage::assets::deserialize_texture(written, again) && jage::assets::serialize_texture(again) == written);
    return 0;
}

std::vector<jage::fuzz::Bytes> seeds() {
    jage::assets::TextureBlob flat, cube, mean;
    flat.width = flat.height = 4;
    flat.mips = {{4, 4, jage::fuzz::Bytes(64, 0x40)}, {2, 2, jage::fuzz::Bytes(16, 0x80)}, {1, 1, jage::fuzz::Bytes(4, 0xC0)}};
    cube.width = cube.height = 2;
    cube.faces = 6;
    for (int i = 0; i < 6; ++i) cube.mips.push_back({2, 2, jage::fuzz::Bytes(16, static_cast<std::uint8_t>(i))});
    mean.width = mean.height = 2;
    mean.mips = {{2, 2, jage::fuzz::Bytes(16, 0x20)}, {1, 1, jage::fuzz::Bytes(4, 0x60)}};
    mean.mean[0] = 0.25f; mean.mean[1] = 0.5f; mean.mean[2] = 0.75f; mean.mean[3] = 1.0f;
    mean.has_mean = true;
    // ASTC 6x6: JAGE's own decoder reads the blocks, a void-extent and an encoded block among them
    jage::assets::TextureBlob astc;
    astc.format = jage::rhi::Format::ASTC6x6Srgb;
    astc.width = 13; astc.height = 7;
    jage::fuzz::Bytes blocks(3 * 2 * 16, 0x5A);
    const std::uint8_t void_extent[16] = {0xFC, 0xFD, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00, 0x80, 0x40, 0x20, 0x10, 0x08, 0xFF, 0xFF};
    std::copy(std::begin(void_extent), std::end(void_extent), blocks.begin());
    astc.mips = {{13, 7, blocks}};
    jage::assets::TextureBlob etc2, eac;
    etc2.format = jage::rhi::Format::Etc2Rgba8Srgb;
    etc2.width = 9; etc2.height = 5;
    etc2.mips = {{9, 5, jage::fuzz::Bytes(3 * 2 * 16, 0xA5)}};
    eac.format = jage::rhi::Format::EacRg11Unorm;
    eac.width = 9; eac.height = 5;
    eac.mips = {{9, 5, jage::fuzz::Bytes(3 * 2 * 16, 0x3C)}};
    return {jage::assets::serialize_texture(flat), jage::assets::serialize_texture(cube), jage::assets::serialize_texture(mean),
            jage::assets::serialize_texture(astc), jage::assets::serialize_texture(etc2), jage::assets::serialize_texture(eac)};
}

}  // namespace

JAGE_FUZZ_HARNESS(assets_blob_texture, run, seeds);
