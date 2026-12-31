#include <cstdint>
#include <cstring>
#include <limits>
#include <span>
#include <string>
#include <vector>

#include "jage/assets/audio.hpp"
#include "jage/assets/font.hpp"
#include "jage/assets/image.hpp"
#include "jage/assets/mesh.hpp"
#include "jage/assets/texture_table.hpp"
#include "jage/assets/model.hpp"
#include "jage/assets/texture.hpp"
#include "jage/assets/vector.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/test/test.hpp"

namespace a = jage::assets;

namespace {
using Bytes = std::vector<std::uint8_t>;

void put32(Bytes& b, std::uint32_t v) { for (int i = 0; i < 4; ++i) b.push_back(static_cast<std::uint8_t>(v >> (8 * i))); }

// a JAGETEX3 header without a mean, with the mips it names, followed by `payload` bytes
Bytes texture_blob(std::uint32_t faces, const std::vector<std::uint32_t>& mip_sizes, std::size_t payload) {
    Bytes b(reinterpret_cast<const std::uint8_t*>("JAGETEX3"), reinterpret_cast<const std::uint8_t*>("JAGETEX3") + 8);
    put32(b, 1); put32(b, 4); put32(b, 4); put32(b, 0); put32(b, faces); put32(b, static_cast<std::uint32_t>(mip_sizes.size()));
    b.insert(b.end(), 20, 0);  // the mean's flag and the mean
    for (const std::uint32_t s : mip_sizes) { put32(b, 4); put32(b, 4); put32(b, s); }
    b.insert(b.end(), payload, 0xAB);
    return b;
}
}  // namespace

JAGE_TEST(blob_malformed, a_texture_mip_size_above_the_bytes_that_follow_is_refused_before_it_is_allocated) {
    a::TextureBlob blob;
    // under 100 bytes that declare a 2.9 GB mip
    JAGE_CHECK(!a::deserialize_texture(texture_blob(1, {2919235583u}, 20), blob) && blob.mips.empty());
    JAGE_CHECK(!a::deserialize_texture(texture_blob(6, {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu}, 0), blob));
    // sizes that add up past the payload, each one alone within it
    JAGE_CHECK(!a::deserialize_texture(texture_blob(1, {30, 30}, 50), blob));
    JAGE_CHECK(a::deserialize_texture(texture_blob(1, {30, 20}, 50), blob) && blob.mips.size() == 2 && blob.mips[0].bytes.size() == 30 && blob.mips[1].bytes.size() == 20);
}

JAGE_TEST(blob_malformed, a_texture_mip_with_fewer_bytes_than_its_format_and_size_need_is_refused) {
    a::TextureBlob blob;
    // R8 at 4 x 4 needs 16 bytes
    JAGE_CHECK(!a::deserialize_texture(texture_blob(1, {0, 0}, 0), blob) && blob.mips.empty());
    JAGE_CHECK(!a::deserialize_texture(texture_blob(1, {16, 15}, 31), blob));
    JAGE_CHECK(a::deserialize_texture(texture_blob(1, {16, 16}, 32), blob) && blob.mips.size() == 2);
    // a cube holds the same chain for each of its six faces
    JAGE_CHECK(!a::deserialize_texture(texture_blob(6, {16, 16, 16, 16, 16, 16, 16}, 112), blob) && a::deserialize_texture(texture_blob(6, {16, 16, 16, 16, 16, 16}, 96), blob) && blob.mips.size() == 6);
    // a format outside the table, a depth format and a side above the decoders' limit
    Bytes unknown = texture_blob(1, {16}, 16);
    unknown[8] = 200;
    JAGE_CHECK(!a::deserialize_texture(unknown, blob));
    Bytes depth = texture_blob(1, {16}, 16);
    depth[8] = static_cast<std::uint8_t>(jage::rhi::Format::D32Float);
    JAGE_CHECK(!a::deserialize_texture(depth, blob));
    Bytes wide = texture_blob(1, {16}, 16);
    wide[12] = 0x01; wide[13] = 0x40;  // a width of 16385
    JAGE_CHECK(!a::deserialize_texture(wide, blob));
}

JAGE_TEST(blob_malformed, a_model_header_length_that_wraps_a_32_bit_sum_is_refused) {
    // 12 + 0xFFFFFFF8 wraps to 4 in 32 bits
    Bytes b(reinterpret_cast<const std::uint8_t*>("JAGEMDL1"), reinterpret_cast<const std::uint8_t*>("JAGEMDL1") + 8);
    put32(b, 0xFFFFFFF8u);
    put32(b, 0);
    a::Model m;
    JAGE_CHECK(!a::deserialize_model(b, m));
    Bytes at_the_end(reinterpret_cast<const std::uint8_t*>("JAGEMDL1"), reinterpret_cast<const std::uint8_t*>("JAGEMDL1") + 8);
    put32(at_the_end, 5);
    at_the_end.insert(at_the_end.end(), {'{', '}'});
    JAGE_CHECK(!a::deserialize_model(at_the_end, m));
}

// a JAGEMDL1 file of `header` and no streams
Bytes model_blob(const std::string& header) {
    Bytes b(reinterpret_cast<const std::uint8_t*>("JAGEMDL1"), reinterpret_cast<const std::uint8_t*>("JAGEMDL1") + 8);
    put32(b, static_cast<std::uint32_t>(header.size()));
    b.insert(b.end(), header.begin(), header.end());
    return b;
}

JAGE_TEST(blob_malformed, a_model_header_number_beyond_the_float_range_or_null_is_refused) {
    // tools/fuzz/seeds/assets_blob_model/emissive-beyond-float.bin is the first of these
    a::Model m;
    JAGE_CHECK(!a::deserialize_model(model_blob(R"({"materials":[{"name":"m","emissive":[1e39,0,0]}]})"), m) && m.materials.empty());
    JAGE_CHECK(!a::deserialize_model(model_blob(R"({"materials":[{"name":"m","emissive":[null,0,0]}]})"), m));
    JAGE_CHECK(!a::deserialize_model(model_blob(R"({"materials":[{"name":"m","metallic":-1e39}]})"), m));
    JAGE_CHECK(!a::deserialize_model(model_blob(R"({"materials":[{"name":"m","base_color_texture":{"image":"a.png","uv_scale":[1e39,1]}}]})"), m));
    JAGE_CHECK(!a::deserialize_model(model_blob(R"({"meshes":[{"name":"m","primitives":[{"bounds_min":[0,0,0],"bounds_max":[1e39,0,0]}]}]})"), m));
    JAGE_CHECK(!a::deserialize_model(model_blob(R"({"nodes":[{"name":"n","rotation":[0,0,0,1e39]}]})"), m));
    JAGE_CHECK(!a::deserialize_model(model_blob(R"({"clips":[{"name":"c","duration":1e39}]})"), m));
    JAGE_CHECK(!a::deserialize_model(model_blob(R"({"clips":[{"name":"c","settings":{"cycle_offset":1e39}}]})"), m));
    JAGE_CHECK(!a::deserialize_model(model_blob(R"({"clips":[{"name":"c","settings":{"speed":1e39}}]})"), m));
    JAGE_CHECK(!a::deserialize_model(model_blob(R"({"clips":[{"name":"c","decision":{"travel":[1e39,0,0]}}]})"), m));
    JAGE_CHECK(a::deserialize_model(model_blob(R"({"materials":[{"name":"m","emissive":[3.4028234663852886e+38,0,0]}]})"), m) && m.materials.size() == 1 && m.materials[0].emissive.x == std::numeric_limits<float>::max() && m.materials[0].metallic == 1.0f);
}

JAGE_TEST(blob_malformed, a_model_stream_whose_count_wraps_the_size_check_is_refused) {
    // tools/fuzz/seeds/assets_blob_model/stream-count-wraps.bin is the first of these
    a::Model m;
    JAGE_CHECK(!a::deserialize_model(model_blob(R"({"meshes":[{"name":"m","primitives":[{"positions":{"offset":0,"count":4611686018427387904}}]}]})"), m));
    JAGE_CHECK(!a::deserialize_model(model_blob(R"({"meshes":[{"name":"m","primitives":[{"positions":{"offset":0,"count":-1}}]}]})"), m));
    JAGE_CHECK(!a::deserialize_model(model_blob(R"({"meshes":[{"name":"m","primitives":[{"positions":{"offset":-16,"count":1}}]}]})"), m));
    // 2^32: a size_t of 32 bits holds 0
    JAGE_CHECK(!a::deserialize_model(model_blob(R"({"meshes":[{"name":"m","primitives":[{"positions":{"offset":4294967296,"count":0}}]}]})"), m));
    JAGE_CHECK(!a::deserialize_model(model_blob(R"({"meshes":[{"name":"m","primitives":[{"positions":{"offset":0,"count":4294967296}}]}]})"), m));
}

JAGE_TEST(blob_malformed, a_mesh_list_whose_bytes_wrap_a_32_bit_size_is_refused) {
    a::MeshBlob mesh, back;
    mesh.lods.resize(1);
    mesh.lods[0].mesh.positions = {{0, 0, 0}, {1, 0, 0}, {0, 1, 0}};
    Bytes b = a::serialize_mesh_blob(mesh);
    JAGE_CHECK(a::deserialize_mesh_blob(b, back) && back.lods.size() == 1 && back.lods[0].mesh.positions.size() == 3);
    // the first list's count, behind the magic, the level count, the error and the screen fraction
    const std::uint32_t wraps = 0x40000000u;
    std::memcpy(b.data() + 20, &wraps, 4);
    JAGE_CHECK(!a::deserialize_mesh_blob(b, back));
}

JAGE_TEST(blob_malformed, a_model_with_a_non_finite_number_is_not_written_and_the_reason_names_it) {
    a::Model m;
    std::string error;
    JAGE_CHECK(!a::deserialize_model(model_blob(R"({"nodes":[{"name":"Tail","scale":[1,1e39,1]}]})"), m, error) && error.find("node Tail") != std::string::npos);
    a::Model bad;
    bad.materials.emplace_back();
    bad.materials[0].name = "Fur";
    bad.materials[0].emissive.y = std::numeric_limits<float>::infinity();
    Bytes out;
    JAGE_CHECK(!a::serialize_model_checked(bad, out, error) && out.empty() && error.find("material Fur") != std::string::npos);
    bad.materials[0].emissive.y = 2.0f;
    JAGE_CHECK(a::serialize_model_checked(bad, out, error) && out == a::serialize_model(bad));
}

JAGE_TEST(blob_malformed, an_audio_intermediate_whose_sample_count_wraps_the_size_check_is_refused) {
    // 4294967294 frames of 2147483649 channels: the product wraps past the length of the file in four-byte sizes
    Bytes b(reinterpret_cast<const std::uint8_t*>("JAGEAUD1"), reinterpret_cast<const std::uint8_t*>("JAGEAUD1") + 8);
    put32(b, 22050); put32(b, 0x80000001u); put32(b, 0xFFFFFFFEu);
    b.insert(b.end(), 13, 0x6B);
    a::AudioClip clip;
    JAGE_CHECK(!a::deserialize_audio(b, clip) && clip.samples.empty());
    // 65535 channels of 65537 frames are within the width of a channel count and still more than the file holds
    Bytes wide(reinterpret_cast<const std::uint8_t*>("JAGEAUD1"), reinterpret_cast<const std::uint8_t*>("JAGEAUD1") + 8);
    put32(wide, 22050); put32(wide, 0xFFFFu); put32(wide, 65537u);
    wide.insert(wide.end(), 64, 0);
    JAGE_CHECK(!a::deserialize_audio(wide, clip) && clip.samples.empty());
    // two frames of one channel in the eight bytes they take
    Bytes ok(reinterpret_cast<const std::uint8_t*>("JAGEAUD1"), reinterpret_cast<const std::uint8_t*>("JAGEAUD1") + 8);
    put32(ok, 22050); put32(ok, 1); put32(ok, 2);
    ok.insert(ok.end(), 8, 0);
    JAGE_CHECK(a::deserialize_audio(ok, clip) && clip.samples.size() == 2 && clip.channels == 1);
}

JAGE_TEST(blob_malformed, an_audio_blob_that_declares_more_samples_than_its_bytes_hold_is_refused_before_they_are_allocated) {
    a::AudioClip clip;
    std::string error;
    for (const a::AudioFormat format : {a::AudioFormat::Pcm16, a::AudioFormat::AdpcmIma, a::AudioFormat::Float32, a::AudioFormat::Opus}) {
        a::AudioBlob blob;
        blob.format = format;
        blob.sample_rate = 48000;
        blob.channels = 2;
        blob.frames = 1u << 20;
        blob.bytes.assign(64, 1);
        error.clear();
        JAGE_CHECK(!a::decode_audio_blob(blob, clip, error) && error == "audio blob: short" && clip.samples.empty());
        // more samples than the decode limit: refused before the payload is looked at
        blob.frames = 0xFFFFFFFFu;
        JAGE_CHECK(!a::decode_audio_blob(blob, clip, error) && error.find("decode limit") != std::string::npos && clip.samples.empty());
        blob.frames = 0x80000000u;  // times two channels: 0 in 32 bits
        error.clear();
        JAGE_CHECK(!a::decode_audio_blob(blob, clip, error) && error.find("decode limit") != std::string::npos);
    }
    // an Opus blob of 65535 channels is refused by its channel count
    a::AudioBlob wide;
    wide.format = a::AudioFormat::Opus;
    wide.sample_rate = 48000;
    wide.channels = 0xFFFF;
    wide.frames = 1000;
    wide.bytes.assign(1112, 1);
    JAGE_CHECK(!a::decode_audio_blob(wide, clip, error) && error == "opus: decoder failed" && clip.samples.empty());
    // a bed: a channel's byte count past the payload, bytes behind the last channel, seek states no channel owns, a payload too short for a count
    a::AudioClip pcm;
    pcm.sample_rate = 48000;
    pcm.channels = 6;
    pcm.samples.assign(std::size_t{64} * 6, 0.25f);
    a::AudioTarget target;
    target.format = a::AudioFormat::Pcm16;
    a::AudioBlob bed;
    JAGE_CHECK(a::encode_audio(pcm, target, bed, error) && a::decode_audio_blob(bed, clip, error) && clip.samples.size() == pcm.samples.size());
    const auto refused = [&](auto&& change, std::string_view why) {
        a::AudioBlob b = bed;
        change(b);
        std::vector<a::AudioBlob> parts;
        error.clear();
        const bool split = a::split_bed_blob(b, parts, error);
        if (split || error.find(why) == std::string::npos) std::printf("    a bed blob: %s, expected %.*s\n", split ? "taken" : error.c_str(), static_cast<int>(why.size()), why.data());
        return !split && parts.empty() && error.find(why) != std::string::npos && !a::decode_audio_blob(b, clip, error) && clip.samples.empty();
    };
    JAGE_CHECK(refused([](a::AudioBlob& b) { b.bytes[3] = 0xFF; }, "short"));
    JAGE_CHECK(refused([](a::AudioBlob& b) { b.bytes.resize(b.bytes.size() - 1); }, "short"));
    JAGE_CHECK(refused([](a::AudioBlob& b) { b.bytes.resize(2); }, "short"));
    JAGE_CHECK(refused([](a::AudioBlob& b) { b.bytes.push_back(0); }, "behind a bed's last channel"));
    JAGE_CHECK(refused([](a::AudioBlob& b) { b.seek.resize(5); }, "do not divide"));
    std::vector<a::AudioBlob> parts;
    bed.channels = 4;
    JAGE_CHECK(!a::split_bed_blob(bed, parts, error) && parts.empty() && error.find("6 or 8 channels") != std::string::npos);
    // the declared count within what the payload can hold still decodes
    a::AudioBlob ok;
    ok.format = a::AudioFormat::Pcm16;
    ok.sample_rate = 48000;
    ok.channels = 1;
    ok.frames = 8;
    ok.bytes.assign(16, 0);
    JAGE_CHECK(a::decode_audio_blob(ok, clip, error) && clip.samples.size() == 8);
}

JAGE_TEST(blob_malformed, a_font_atlas_whose_sizes_wrap_a_64_bit_sum_is_refused) {
    // 238609294 glyphs of 36 bytes and a 4294967295 x 4294967295 bitmap add up to 2^64 + 37 in 64 bits: a 44 byte file
    Bytes b(reinterpret_cast<const std::uint8_t*>("JAGEFNT2"), reinterpret_cast<const std::uint8_t*>("JAGEFNT2") + 8);
    put32(b, 0xFFFFFFFFu); put32(b, 0xFFFFFFFFu);
    for (int i = 0; i < 5; ++i) put32(b, 0);
    put32(b, 238609294u); put32(b, 0);
    JAGE_CHECK(b.size() == 44);
    a::FontAtlas atlas;
    JAGE_CHECK(!a::deserialize_atlas(b, atlas));
    // sides above the decoders' limit, with a payload that would hold them
    Bytes tall(b.begin(), b.begin() + 8);
    put32(tall, 16385u); put32(tall, 1u);
    for (int i = 0; i < 5; ++i) put32(tall, 0);
    put32(tall, 0); put32(tall, 0);
    tall.insert(tall.end(), 16385, 0);
    JAGE_CHECK(!a::deserialize_atlas(tall, atlas));
    a::FontAtlas small;
    small.width = small.height = 4;
    small.pixels.assign(16, 7);
    small.glyphs = {{0x41, 1, 0, 0, 2, 2, 0, 0, 3}};
    JAGE_CHECK(a::deserialize_atlas(a::serialize_atlas(small), atlas) && atlas.pixels.size() == 16 && atlas.glyphs.size() == 1);
}

JAGE_TEST(blob_malformed, an_image_whose_sides_and_format_wrap_the_pixel_size_is_refused) {
    const auto header = [](std::uint32_t width, std::uint32_t height, std::uint32_t format, std::uint32_t role) {
        Bytes b(reinterpret_cast<const std::uint8_t*>("JAGEIMG1"), reinterpret_cast<const std::uint8_t*>("JAGEIMG1") + 8);
        put32(b, width); put32(b, height); put32(b, format); put32(b, 0); put32(b, role);
        return b;
    };
    a::Image image;
    a::TextureRole role = a::TextureRole::Color;
    // 2^31 x 2^31 RGBA8 and 2^30 x 2^30 of an unknown format both multiply to 0 modulo 2^64
    JAGE_CHECK(!a::deserialize_image(header(0x80000000u, 0x80000000u, 0, 0), image, role));
    JAGE_CHECK(!a::deserialize_image(header(0x40000000u, 0x40000000u, 77, 0), image, role));
    JAGE_CHECK(!a::deserialize_image(header(0, 4, 0, 0), image, role));
    JAGE_CHECK(!a::deserialize_image(header(2, 2, 0, 99), image, role));
    Bytes ok = header(2, 2, 0, 1);
    ok.insert(ok.end(), 16, 9);
    JAGE_CHECK(a::deserialize_image(ok, image, role) && image.pixels.size() == 16 && role == a::TextureRole::Normal);
}

JAGE_TEST(blob_malformed, an_audio_blob_header_keeps_its_channel_count_in_16_bits) {
    Bytes b(reinterpret_cast<const std::uint8_t*>("JAGESND2"), reinterpret_cast<const std::uint8_t*>("JAGESND2") + 8);
    put32(b, 0); put32(b, 48000); put32(b, 0x10001u); put32(b, 4); put32(b, 0);
    b.insert(b.end(), 8, 0);
    a::AudioBlob blob;
    JAGE_CHECK(!a::deserialize_audio_blob(b, blob));
    b[16] = 1; b[17] = 0; b[18] = 0; b[19] = 0;
    JAGE_CHECK(a::deserialize_audio_blob(b, blob) && blob.channels == 1);
}

// Acceptance: the seek states belong to ADPCM, fit the payload and hold valid IMA indices; a blob of the format before them is refused.
JAGE_TEST(blob_malformed, an_audio_blob_refuses_seek_states_it_cannot_have_and_the_format_before_them) {
    const auto header = [](std::uint32_t format, std::uint32_t states) {
        Bytes b(reinterpret_cast<const std::uint8_t*>("JAGESND2"), reinterpret_cast<const std::uint8_t*>("JAGESND2") + 8);
        put32(b, format); put32(b, 48000); put32(b, 1); put32(b, 2048); put32(b, states);
        return b;
    };
    a::AudioBlob blob;
    Bytes ok = header(static_cast<std::uint32_t>(a::AudioFormat::AdpcmIma), 2);
    ok.insert(ok.end(), {0x10, 0x00, 88, 0, 0xF0, 0xFF, 3, 0});
    ok.insert(ok.end(), 1024, 0);
    JAGE_CHECK(a::deserialize_audio_blob(ok, blob) && blob.seek.size() == 2 && blob.seek[0].predictor == 16 && blob.seek[0].index == 88 && blob.seek[1].predictor == -16 && blob.bytes.size() == 1024);
    Bytes index = ok;
    index[30] = 89;
    JAGE_CHECK(!a::deserialize_audio_blob(index, blob));
    Bytes pcm = ok;
    pcm[8] = static_cast<std::uint8_t>(a::AudioFormat::Pcm16);
    JAGE_CHECK(!a::deserialize_audio_blob(pcm, blob));
    Bytes past = header(static_cast<std::uint32_t>(a::AudioFormat::AdpcmIma), 0x40000000u);
    past.insert(past.end(), 64, 0);
    JAGE_CHECK(!a::deserialize_audio_blob(past, blob));
    Bytes before(reinterpret_cast<const std::uint8_t*>("JAGESND1"), reinterpret_cast<const std::uint8_t*>("JAGESND1") + 8);
    put32(before, 0); put32(before, 48000); put32(before, 1); put32(before, 4);
    before.insert(before.end(), 8, 0);
    JAGE_CHECK(!a::deserialize_audio_blob(before, blob));
}

JAGE_TEST(blob_malformed, an_opus_blob_decodes_packet_by_packet_and_refuses_what_the_header_cannot_have) {
    a::AudioClip pcm;
    pcm.sample_rate = 48000;
    pcm.channels = 1;
    for (int i = 0; i < 9600; ++i) pcm.samples.push_back(0.3f * static_cast<float>((i * 7) % 100 - 50) / 50.0f);
    a::AudioTarget target;
    target.format = a::AudioFormat::Opus;
    a::AudioBlob blob;
    std::string error;
    JAGE_CHECK(a::encode_audio(pcm, target, blob, error));
    a::AudioClip clip;
    JAGE_CHECK(a::decode_audio_blob(blob, clip, error) && clip.samples.size() == std::size_t{blob.frames});
    // a zero-length packet conceals a whole frame: refused
    a::AudioBlob silent = blob;
    silent.bytes.insert(silent.bytes.begin() + 4, {0, 0});
    JAGE_CHECK(!a::decode_audio_blob(silent, clip, error) && error == "opus: empty packet" && clip.samples.empty());
    // frames the packets cannot hold: refused after the packets, not by allocating the declared samples first
    a::AudioBlob more = blob;
    more.frames = 0xFFFFFFFFu;
    JAGE_CHECK(!a::decode_audio_blob(more, clip, error) && clip.samples.empty());
    a::AudioBlob over = blob;
    over.frames = blob.frames + 5760;
    JAGE_CHECK(!a::decode_audio_blob(over, clip, error) && clip.samples.empty());
    // the sample limit of the siblings
    JAGE_CHECK(!a::decode_audio_blob(blob, clip, error, 100) && clip.samples.empty());
}

JAGE_TEST(blob_malformed, a_vector_number_beyond_the_float_range_is_refused_so_what_loads_writes_back) {
    // tools/fuzz/seeds/assets_blob_vector/matrix-number-beyond-float.bin: a gradient matrix entry of about 1e39
    const std::string finding = "JAGEVEC5{\"width\":0,\"height\":2,\"gradients\":[{\"radial\":false,\"x1\":0,\"y1\":0,\"x2\":0,\"y2\":0,\"cx\":0, \"cy\":4,\"r\":0,\"fx\":0,\"fy\": 0,\n\"fr\": 0,\"matrix\":[0, 999999999999999999999999999999999999990,0,0,0,0],\"spread\":0,\"stops\":[{\"offset\":0,\"rgba\":5}]}],\"clips\":[],\"clip_paths\":[],\"patterns\":[],\"filters\":[],\"masks\":[],\"layers\":[],\"paths\":[]}";
    JAGE_CHECK(finding.size() == 327);
    auto load = [](const std::string& text, a::VectorDocument& d) { return a::deserialize_vector(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(text.data()), text.size()), d); };
    a::VectorDocument doc;
    JAGE_CHECK(!load(finding, doc));
    const std::string wide = "999999999999999999999999999999999999990";
    std::string largest = finding;
    largest.replace(largest.find(wide), wide.size(), "3.4028234663852886e+38");
    JAGE_CHECK(load(largest, doc) && doc.gradients.size() == 1 && doc.gradients[0].matrix[1] == std::numeric_limits<float>::max());
    a::VectorDocument again;
    JAGE_CHECK(a::deserialize_vector(a::serialize_vector(doc), again) && again.gradients.size() == 1 && again.gradients[0].matrix[1] == std::numeric_limits<float>::max());
    for (const char* bad : {"\"x1\":0", "\"cy\":4", "\"offset\":0"}) {
        std::string beyond = largest;
        const std::string key(bad);
        beyond.replace(beyond.find(key), key.size(), key.substr(0, key.size() - 1) + "-1e39");
        JAGE_CHECK(!load(beyond, doc));
    }
    std::string clip = largest;
    clip.replace(clip.find("\"clips\":[]"), 10, "\"clips\":[[0,0,1e39,0,0,1]]");
    JAGE_CHECK(!load(clip, doc));
}

JAGE_TEST(blob_malformed, a_filter_parameter_beyond_the_int_range_is_refused_before_it_is_cast) {
    // tools/fuzz/seeds/assets_blob_vector/filter-parameter-beyond-int.bin: a component transfer type of 3e9
    a::VectorDocument doc;
    std::string error;
    JAGE_CHECK(a::parse_svg(R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8"><filter id="f"><feComponentTransfer><feFuncR type="identity"/></feComponentTransfer></filter><rect width="8" height="8" fill="#f00" filter="url(#f)"/></svg>)svg", doc, error));
    const std::vector<std::uint8_t> bytes = a::serialize_vector(doc);
    const std::string good(bytes.begin(), bytes.end());
    auto load = [](const std::string& text, a::VectorDocument& d) { return a::deserialize_vector(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(text.data()), text.size()), d); };
    a::VectorDocument back;
    JAGE_CHECK(load(good, back) && back.filters.size() == 1 && back.filters[0].primitives.size() == 1 && back.filters[0].primitives[0].op == a::VecFilterOp::ComponentTransfer);
    const std::size_t v = good.find("\"v\": [", good.find("\"op\": 8"));
    const std::size_t at = v == std::string::npos ? v : good.find("0.0", v);
    JAGE_CHECK(at != std::string::npos);
    if (at == std::string::npos) return;
    for (const char* value : {"3000000000.0", "-3000000000.0", "5.0", "-1.0"}) {
        std::string wide = good;
        wide.replace(at, 3, value);
        JAGE_CHECK(!load(wide, back));
    }
}

// Acceptance: a texture table refuses every member it cannot have and names it; one it reads writes back sorted and the same.
JAGE_TEST(blob_malformed, a_texture_table_refuses_what_it_cannot_have_and_names_the_member) {
    const std::string k(64, 'a'), k2(64, 'b');
    const auto entry = [](const std::string& body) { return "{\"format\": 3, \"profile\": \"desktop\", \"model_textures\": {}, \"textures\": {\"t/a.png\": " + body + "}}"; };
    a::TextureTable t;
    std::string error;
    const std::pair<std::string, std::string> bad[] = {
        {"{\"format\": 2, \"profile\": ", "is not JSON"},
        {"[1, 2]", "is not an object"},
        {"{\"format\": \"2\", \"profile\": \"desktop\", \"textures\": {}, \"model_textures\": {}}", "'format'"},
        {"{\"format\": 1, \"profile\": \"desktop\", \"textures\": {}}", "is format 1, this player reads format 2 or 3"},
        {"{\"format\": 4, \"profile\": \"desktop\", \"textures\": {}, \"model_textures\": {}}", "is format 4, this player reads format 2 or 3"},
        {"{\"format\": 2, \"profile\": \"desktop\", \"model_textures\": {}, \"textures\": {\"t/a.png\": {\"source\": false, \"keys\": [\"" + k + "\"]}}}", "has source false without 'by_path'"},
        {"{\"format\": 2, \"profile\": 7, \"textures\": {}, \"model_textures\": {}}", "'profile'"},
        {"{\"format\": 2, \"profile\": \"desktop\", \"textures\": [], \"model_textures\": {}}", "'textures'"},
        {"{\"format\": 2, \"profile\": \"desktop\", \"textures\": {}}", "'model_textures'"},
        {"{\"format\": 2, \"profile\": \"desktop\", \"textures\": {}, \"model_textures\": []}", "'model_textures'"},
        {"{\"format\": 2, \"profile\": \"desktop\", \"textures\": {}, \"model_textures\": {\"../m.glb\": {}}}", "not a path inside assets/"},
        {"{\"format\": 2, \"profile\": \"desktop\", \"textures\": {}, \"model_textures\": {\"m/ship.glb\": {\"bad:embedded:0\": \"" + k + "\"}}}", "invalid role key"},
        {"{\"format\": 2, \"profile\": \"desktop\", \"textures\": {}, \"model_textures\": {\"m/ship.glb\": {\"color:embedded:0\": \"xyz\"}}}", "not 64 hex digits"},
        {entry("{\"source\": true, \"keys\": [\"abc\"]}"), "a key that is not 64 hex digits"},
        {entry("{\"source\": \"no\", \"keys\": [\"" + k + "\"]}"), "'source'"},
        {entry("{\"source\": false, \"keys\": []}"), "'keys'"},
        {entry("{\"source\": false, \"keys\": [\"" + k + "\"], \"by_path\": \"" + k2 + "\"}"), "a 'by_path' its keys do not list"},
        {"{\"format\": 2, \"profile\": \"desktop\", \"model_textures\": {}, \"textures\": {\"../a.png\": {\"source\": true, \"keys\": [\"" + k + "\"]}}}", "not a path inside assets/"},
        {"{\"format\": 2, \"profile\": \"desktop\", \"model_textures\": {}, \"textures\": {}, \"terrain_arrays\": []}", "non-object member 'terrain_arrays'"},
        {"{\"format\": 2, \"profile\": \"desktop\", \"model_textures\": {}, \"textures\": {}, \"terrain_arrays\": {\"../t.material.json\": {}}}", "not a path inside assets/"},
        {"{\"format\": 2, \"profile\": \"desktop\", \"model_textures\": {}, \"textures\": {}, \"terrain_arrays\": {\"m/t.material.json\": {\"bogus\": {\"width\": 4, \"height\": 4, \"format\": \"rgba8-srgb\", \"keys\": [\"" + k + "\"]}}}}", "invalid array kind"},
        {"{\"format\": 2, \"profile\": \"desktop\", \"model_textures\": {}, \"textures\": {}, \"terrain_arrays\": {\"m/t.material.json\": {\"splat\": {\"width\": 0, \"height\": 4, \"format\": \"rgba8-srgb\", \"keys\": [\"" + k + "\"]}}}}", "invalid width or height"},
        {"{\"format\": 2, \"profile\": \"desktop\", \"model_textures\": {}, \"textures\": {}, \"terrain_arrays\": {\"m/t.material.json\": {\"splat\": {\"width\": 4, \"height\": 4, \"format\": \"bc7-srgb\", \"keys\": [\"" + k + "\"]}}}}", "invalid format"},
        {"{\"format\": 2, \"profile\": \"desktop\", \"model_textures\": {}, \"textures\": {}, \"terrain_arrays\": {\"m/t.material.json\": {\"splat\": {\"width\": 4, \"height\": 4, \"format\": \"rgba8-srgb\", \"keys\": [\"xyz\"]}}}}", "not 64 hex digits"},
    };
    for (const auto& [text, why] : bad) {
        error.clear();
        JAGE_CHECK(!a::parse_texture_table(text, t, error) && error.find(why) != std::string::npos);
    }
    const std::string good = "{\"format\": 3, \"profile\": \"low\", \"model_textures\": {\"m/ship.glb\": {\"normal:embedded:1\": \"" + k2 + "\", \"color:embedded:0\": \"" + k + "\"}}, "
                             "\"terrain_arrays\": {\"m/t.material.json\": {\"splat\": {\"width\": 16, \"height\": 16, \"format\": \"rgba8-srgb\", \"keys\": [\"" + k + "\", \"" + k2 + "\"]}}}, "
                             "\"textures\": {\"t/b.png\": {\"source\": true, \"keys\": [\"" + k2 + "\", \"" + k + "\"]}, "
                             "\"t/a.png\": {\"source\": false, \"keys\": [\"" + k + "\"], \"by_path\": \"" + k + "\"}, \"t/c.png\": {\"source\": false, \"keys\": [\"" + k + "\"]}}}";
    JAGE_CHECK(a::parse_texture_table(good, t, error) && t.profile == "low" && t.textures.size() == 3 && !t.textures.at("t/a.png").source && t.textures.at("t/a.png").has_by_path && !t.textures.at("t/c.png").source && !t.textures.at("t/c.png").has_by_path &&
               t.model_textures.size() == 1 && t.model_textures.at("m/ship.glb").size() == 2 &&
               t.terrain_arrays.size() == 1 && t.terrain_arrays.at("m/t.material.json").at("splat").keys.size() == 2);
    // a table of an older build, with the PNG maps of an MR and an occlusion texture beside the blobs, still reads as format 2
    a::TextureTable older;
    const std::string older_text = "{\"format\": 2, \"profile\": \"desktop\", \"textures\": {}, \"model_textures\": {\"m/ship.glb\": {\"mr:embedded:1\": \"" + k +
                                   "\", \"map-mr:embedded:1\": \"" + k2 + "\", \"map-occlusion:embedded:3\": \"" + k2 + "\"}}}";
    JAGE_CHECK(a::parse_texture_table(older_text, older, error) && older.model_textures.at("m/ship.glb").size() == 3 && older.model_textures.at("m/ship.glb").contains("map-mr:embedded:1"));
    const std::string written = a::texture_table_json(t);
    const std::size_t at_b = written.find("t/b.png");
    JAGE_CHECK(written.find("t/a.png") < at_b && written.find(k, at_b) < written.find(k2, at_b));
    JAGE_CHECK(written.find("color:embedded:0") < written.find("normal:embedded:1"));
    a::TextureTable again;
    JAGE_CHECK(a::parse_texture_table(written, again, error) && a::texture_table_json(again) == written);
    // format 3 is written when a stripped entry omits by_path, format 2 when none omits by_path
    JAGE_CHECK(written.find("\"format\":3") != std::string::npos || written.find("\"format\": 3") != std::string::npos);
    a::TextureTable kept_all = t;
    kept_all.textures.erase("t/c.png");
    const std::string written_v2 = a::texture_table_json(kept_all);
    JAGE_CHECK(written_v2.find("\"format\":2") != std::string::npos || written_v2.find("\"format\": 2") != std::string::npos);
    a::TextureTable parsed_v2;
    JAGE_CHECK(a::parse_texture_table(written_v2, parsed_v2, error) && a::texture_table_json(parsed_v2) == written_v2);
}
