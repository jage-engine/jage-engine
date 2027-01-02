// Derivation digests: one pinned SHA-256 per family, the same on macOS, Linux and Windows.
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <string>
#include <vector>

#include "jage/assets/audio.hpp"
#include "jage/assets/font.hpp"
#include "jage/assets/image.hpp"
#include "jage/assets/mesh.hpp"
#include "jage/assets/sprite.hpp"
#include "jage/assets/sprite_atlas.hpp"
#include "jage/assets/texture.hpp"
#include "jage/core/sha256.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/test/test.hpp"

namespace a = jage::assets;
namespace p = jage::platform;
namespace r = jage::rhi;

namespace {

struct Pin { const char* name; std::string actual; const char* expected; };

// A mismatch prints the hash this platform computed, which is what a pin is updated from.
void check_pins(std::initializer_list<Pin> pins) {
    for (const Pin& pin : pins) {
        if (pin.actual != pin.expected) std::printf("    digest %s on this platform: %s\n", pin.name, pin.actual.c_str());
        JAGE_CHECK(pin.actual == pin.expected);
    }
}

std::string hex_of(std::span<const std::uint8_t> bytes) { return jage::core::sha256(bytes).hex(); }
std::string hex_of_floats(const std::vector<float>& v) { return hex_of(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(v.data()), v.size() * sizeof(float))); }

std::string fixtures() {
    std::string dir;
    if (p::get_env("JAGE_ASSETS_FIXTURES", dir)) return dir;
    return p::normalize(p::join(p::executable_directory(), "../../../engine/assets/tests/fixtures"));
}

// integer-only colour ramps: no library math enters the inputs
a::Image ramp(std::uint32_t w, std::uint32_t h) {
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

std::string encoded_hash(const a::Image& img, a::TextureRole role, r::Format format, int quality) {
    std::vector<std::uint8_t> out;
    std::string error;
    if (!a::encode_texture(img, role, format, quality, out, error)) return "encode failed: " + error;
    return hex_of(out);
}

// a curved grid from polynomials, with uvs
a::MeshPrimitive curved_grid(int n) {
    a::MeshPrimitive m;
    m.name = "grid";
    for (int y = 0; y <= n; ++y) for (int x = 0; x <= n; ++x) {
        const float fx = static_cast<float>(x) / static_cast<float>(n), fy = static_cast<float>(y) / static_cast<float>(n);
        m.positions.push_back(a::Vec3{fx * 10, fy * 10, (fx * fx - fy * fy * fx) * 1.5f});
        m.normals.push_back(a::Vec3{0, 0, 1});
        m.uv0.push_back(a::Vec2{fx, fy});
    }
    for (int y = 0; y < n; ++y) for (int x = 0; x < n; ++x) {
        const std::uint32_t i = static_cast<std::uint32_t>(y * (n + 1) + x), s = static_cast<std::uint32_t>(n) + 1;
        m.indices.insert(m.indices.end(), {i, i + 1, i + s, i + 1, i + s + 1, i + s});
    }
    m.bounds_min = a::Vec3{0, 0, -1.5f}; m.bounds_max = a::Vec3{10, 10, 1.5f};
    return m;
}

// two seconds of a sawtooth sweep plus noise from an integer generator: exact dyadic samples, no library math
a::AudioClip tone(std::uint32_t rate, std::uint16_t channels) {
    a::AudioClip c;
    c.sample_rate = rate;
    c.channels = channels;
    std::uint32_t lcg = 12345u, phase = 0;
    const std::size_t frames = static_cast<std::size_t>(rate) * 2;
    for (std::size_t i = 0; i < frames; ++i) {
        phase += 220u + static_cast<std::uint32_t>(i / 64);
        lcg = lcg * 1664525u + 1013904223u;
        const float saw = static_cast<float>(phase & 1023u) / 512.0f - 1.0f;
        const float noise = static_cast<float>(static_cast<std::int32_t>(lcg >> 20) - 2048) / 16384.0f;
        for (std::uint16_t ch = 0; ch < channels; ++ch) c.samples.push_back(saw * (ch == 0 ? 0.5f : 0.375f) + noise);
    }
    return c;
}

std::string audio_hash(const a::AudioClip& clip, a::AudioFormat format, std::uint32_t rate, std::uint32_t bitrate) {
    a::AudioTarget t;
    t.format = format; t.sample_rate = rate; t.bitrate = bitrate;
    a::AudioBlob blob;
    std::string error;
    if (!a::encode_audio(clip, t, blob, error)) return "encode failed: " + error;
    return hex_of(a::serialize_audio_blob(blob));
}

void block_codecs() {
    const a::Image img = ramp(64, 48);
    a::Image hdr;
    hdr.width = 32; hdr.height = 16; hdr.format = a::PixelFormat::RGBA32F; hdr.srgb = false;
    hdr.pixels.resize(32 * 16 * 16);
    auto* f = reinterpret_cast<float*>(hdr.pixels.data());
    for (int i = 0; i < 32 * 16; ++i) { const float t = static_cast<float>(i % 16) / 15.0f, u = static_cast<float>(i / 32) / 15.0f; f[i * 4] = 0.25f + 6.0f * t; f[i * 4 + 1] = 12.0f - 3.0f * u; f[i * 4 + 2] = 0.5f + t * u; f[i * 4 + 3] = 1; }
    a::TextureTarget t;
    t.format = r::Format::BC7Srgb;
    a::TextureBlob blob;
    std::string error;
    const jage::test::TempDir dir_tmp_1("digest-bc", false);
    const std::string& dir = dir_tmp_1.path();
    {
        a::DerivationCache cache(dir);
        JAGE_CHECK(a::derive_texture(cache, img, a::TextureRole::Color, jage::core::sha256(img.pixels), t, blob, error));
    }
    (void)p::remove_directory(dir);
    a::Image sentinel_img = img;
    sentinel_img.srgb = false;
    for (std::uint32_t y = 0; y < sentinel_img.height; ++y) for (std::uint32_t x = 0; x < sentinel_img.width; ++x) {
        std::uint8_t* px = sentinel_img.pixels.data() + (static_cast<std::size_t>(y) * sentinel_img.width + x) * 4;
        const bool empty = ((x / 2 + y / 3) % 3 == 0) || (x < 8 && y < 8);
        const std::uint8_t v = empty ? 0u : static_cast<std::uint8_t>(1u + ((x * 5u + y * 7u) % 255u));
        px[0] = px[1] = px[2] = v; px[3] = 255;
    }
    std::vector<std::uint8_t> sentinel_bytes;
    JAGE_CHECK(a::encode_bc4_sentinel(sentinel_img, sentinel_bytes, error));
    check_pins({
        {"bc1", encoded_hash(img, a::TextureRole::Color, r::Format::BC1Srgb, 1), "9d63d5207732c7e06c293e77646233f1886ee39f18983216b43b0f813c2f871c"},
        {"bc4-sentinel", hex_of(sentinel_bytes), "57428245588e730ca2e535eae74105dba60722a34d560d5c699fae6addba98e2"},
        {"bc3", encoded_hash(img, a::TextureRole::Color, r::Format::BC3Srgb, 1), "5f6091c778133667466fd52d3a2b0868bbf8ca92cb1885cb10bdcefffc5bddae"},
        {"bc4", encoded_hash(img, a::TextureRole::Roughness, r::Format::BC4Unorm, 1), "d6773a5f0cab762d57c2bd3babf02365477b0d2966ec273839480f42bdb77baf"},
        {"bc5", encoded_hash(img, a::TextureRole::Normal, r::Format::BC5Unorm, 1), "d29a3b9aa57c57afba262a76be012c04de5a84d58ac082a264dc4281f3bdfb52"},
        {"bc7-fast", encoded_hash(img, a::TextureRole::Color, r::Format::BC7Srgb, 0), "8e362dfd39bf3370f27345f72e961a0a7b4398b8ac9fd1de30f45e6c77d1f18c"},
        {"bc7", encoded_hash(img, a::TextureRole::Color, r::Format::BC7Srgb, 1), "e52c981689f28c767cf11190c1964fe608ccbd27c8d4ee5ea6fc2d7aaa2c35d9"},
        {"bc7-high", encoded_hash(img, a::TextureRole::Color, r::Format::BC7Srgb, 2), "7d460554e88420dd158284bf986d2dfc19b4ffe222c6bfe72dbd75182ebe5473"},
        {"bc6h", encoded_hash(hdr, a::TextureRole::Color, r::Format::BC6HFloat, 1), "c216c4ccb0ef321b9b3546b476ed098a8dad9b3e3627625a0b7e047c858537db"},
        {"bc7-container-with-mips", hex_of(a::serialize_texture(blob)), "27642ff4d5671bb62c28abb68eb1f6f15bd4d628a7c3762446af908aaf8e43bb"},
        {"etc2-rgb8-srgb-fast", encoded_hash(img, a::TextureRole::Color, r::Format::Etc2Rgb8Srgb, 0), "8d93d0ede959183cc5a5f81a27f8a9e3cc261ae05697012624a707b2b4851412"},
        {"etc2-rgb8-srgb", encoded_hash(img, a::TextureRole::Color, r::Format::Etc2Rgb8Srgb, 1), "26576ca7eaa04fc544526aeeecde783aacada8ec1fe37860cb0cab190c8007e6"},
        {"etc2-rgb8-unorm-high", encoded_hash(img, a::TextureRole::Color, r::Format::Etc2Rgb8Unorm, 2), "43fc9f9461385a2ac20650d0578f4fa299f929bb5c613a30f116bf187ea0f02b"},
        {"etc2-rgba8-srgb", encoded_hash(img, a::TextureRole::Color, r::Format::Etc2Rgba8Srgb, 1), "4bafd6826f37ad9e9c526e9539388d171bbd11b9c45ece068f989b7b8ea6a14d"},
        {"eac-r11-unorm", encoded_hash(img, a::TextureRole::Roughness, r::Format::EacR11Unorm, 1), "8b6afcc27fe1376e236f0417fdc570c75650432d59b664efcd0a5ca143b6145a"},
        {"eac-rg11-unorm", encoded_hash(img, a::TextureRole::Normal, r::Format::EacRg11Unorm, 1), "ba7cf44ddaf049791fab8cf2962a24bfb742d99fe244a46004498120e8cc1d9b"},
    });
    // astcenc's invariant build: NEON on arm64, SSE4.1 on x86-64, the same bytes
    if (!a::astc_encoder_available()) { std::printf("    a build without the ASTC encoder: the ASTC digests skipped\n"); return; }
    a::Image normal = img;
    normal.srgb = false;
    check_pins({
        {"astc-4x4-srgb-thorough", encoded_hash(img, a::TextureRole::Color, r::Format::ASTC4x4Srgb, 2), "0264250931824cfc40f1ea6f73cac09129aa921c2526240b39b9532284129131"},
        {"astc-6x6-srgb", encoded_hash(img, a::TextureRole::Color, r::Format::ASTC6x6Srgb, 1), "03ed53bec0f690b88c99b27e68e15bc65f7379c34fe80510ab2aab7f91584aca"},
        {"astc-8x8-srgb-fast", encoded_hash(img, a::TextureRole::Color, r::Format::ASTC8x8Srgb, 0), "de9d07aa8948a7859ebc1b1f891fade257fee289710d8f3d00b7f866486c6bd8"},
        {"astc-5x5-normal", encoded_hash(normal, a::TextureRole::Normal, r::Format::ASTC5x5Unorm, 1), "1bf9bfd712f6cc9f570a0157493c0aeed5152d23ac4db8f483250559a404788c"},
        {"astc-6x6-roughness", encoded_hash(normal, a::TextureRole::Roughness, r::Format::ASTC6x6Unorm, 1), "6746ca06e2630ba56a2d205c0420c27ee3be9c1c98d083b8014a0a0bd207f008"},
    });
}

// The mean linear colour each texture carries (JAGETEX3), which stochastic sampling blends around: sRGB and linear, a white fallback
void texture_means() {
    const a::Image img = ramp(64, 48);
    a::Image data = img;
    data.srgb = false;
    std::vector<float> means;
    for (const a::Image* i : {&img, static_cast<const a::Image*>(&data)}) {
        float m[4];
        a::texture_mean(std::span<const a::Image>(i, 1), m);
        means.insert(means.end(), m, m + 4);
    }
    float none[4];
    a::texture_mean({}, none);
    means.insert(means.end(), none, none + 4);
    check_pins({{"texture-mean", hex_of_floats(means), "75ff91951e225b2f78a19e232693495a429a3d51627d1f5df95a6e6921e7fb2c"}});
}

void lod_chain() {
    const a::MeshPrimitive grid = curved_grid(24);
    a::MeshTarget t;
    t.meshlets = false;
    const jage::test::TempDir dir_tmp_2("digest-lod", false);
    const std::string& dir = dir_tmp_2.path();
    a::MeshBlob blob;
    std::string error;
    {
        a::DerivationCache cache(dir);
        JAGE_CHECK(a::derive_mesh(cache, grid, jage::core::sha256(std::string_view("digest grid")), t, blob, error));
    }
    (void)p::remove_directory(dir);
    JAGE_CHECK(blob.lods.size() == 4 && blob.lods[1].mesh.indices.size() < blob.lods[0].mesh.indices.size());
    check_pins({{"lod-chain", hex_of(a::serialize_mesh_blob(blob)), "eaaeb132cb334302dc6fbc1e03be8bdea9fdb1e88994c1f66c5b8fb713285c59"}});
}

// 240 bent blades of three quads and a tip, the last `cards` of them square cards, made without a function of the platform's library
a::MeshPrimitive blades_and_cards(int cards) {
    a::MeshPrimitive m;
    std::uint32_t seed = 9;
    const auto next = [&seed] { seed = seed * 1664525u + 1013904223u; return static_cast<float>(seed >> 12) / 1048576.0f; };
    for (int i = 0; i < 240; ++i) {
        const bool card = i >= 240 - cards;
        const float x = next(), z = next(), side = next() - 0.5f, deep = 0.75f - side * side, tall = 0.05f + 0.05f * next(), bow = 0.03f * next(), half = card ? 0.03f : 0.004f, tint = 0.5f + 0.5f * next();
        const auto b = static_cast<std::uint32_t>(m.positions.size());
        const auto put = [&](float up, float across) {
            m.positions.push_back(a::Vec3{x + side * across - deep * bow * up * up, tall * up, z + deep * across + side * bow * up * up});
            m.normals.push_back(a::Vec3{0, 0, 1});
            m.uv0.push_back(a::Vec2{0.5f + across, up});
            m.colors.push_back(a::Vec4{tint, tint, tint, up});
        };
        const std::uint32_t rows = card ? 1 : 3;
        for (std::uint32_t row = 0; row <= rows; ++row) { const float up = static_cast<float>(row) / static_cast<float>(card ? 1 : 4), wide = card ? half : half * (1.0f - 0.5f * up); put(up, -wide); put(up, wide); }
        for (std::uint32_t row = 0; row < rows; ++row) { const std::uint32_t q = b + row * 2; m.indices.insert(m.indices.end(), {q, q + 1, q + 3, q, q + 3, q + 2}); }
        if (!card) { put(1.0f, 0.0f); m.indices.insert(m.indices.end(), {b + 6, b + 7, b + 8}); }
    }
    m.bounds_min = {-1, 0, -1};
    m.bounds_max = {2, 0.1f, 2};
    return m;
}

void lod_chain_of_cards() {
    a::MeshTarget t;
    t.meshlets = false;
    const a::MeshBlob cards = a::build_lod_chain(blades_and_cards(30), t);
    t.lod_levels = 5;
    const a::MeshBlob blades = a::build_lod_chain(blades_and_cards(0), t);
    JAGE_CHECK(cards.lods.size() == 4 && cards.lods[3].mesh.indices.size() * 4 < cards.lods[0].mesh.indices.size());
    // four levels keep every blade, at last as one triangle; the fifth has fewer ones of two triangles, with four corners for six
    JAGE_CHECK(blades.lods.size() == 5 && blades.lods[4].mesh.positions.size() * 4 < blades.lods[4].mesh.indices.size() * 3);
    check_pins({{"lod-cards", hex_of(a::serialize_mesh_blob(cards)), "def064cdf9b961377105755d1e7d0efe8432fa6ac9e191c38e9befde6e45eab6"},
                {"lod-blades", hex_of(a::serialize_mesh_blob(blades)), "fa55d1802f38aefc85bd7786f40de0f767db5e38279fb5c6da74b8f0f72bb070"}});
    a::MeshPrimitive both = blades_and_cards(30);
    const auto front = both.indices;
    for (std::size_t i = 0; i < front.size(); i += 3) both.indices.insert(both.indices.end(), {front[i], front[i + 2], front[i + 1]});
    t.lod_levels = 4;
    const a::MeshBlob paired = a::build_lod_chain(both, t);
    JAGE_CHECK(paired.lods.size() == cards.lods.size());
    for (std::size_t i = 1; i < paired.lods.size(); ++i) {
        JAGE_CHECK(paired.lods[i].mesh.indices.size() == 2 * cards.lods[i].mesh.indices.size());
        JAGE_CHECK(paired.lods[i].error == cards.lods[i].error);
    }
    check_pins({{"lod-paired", hex_of(a::serialize_mesh_blob(paired)), "11c38a5ae12f20031f74238ec8e230629d67dff4c82f2700ef945457b3d25563"}});
}

void meshlets() {
    a::MeshBlob blob;
    blob.meshlets = a::build_meshlets(curved_grid(24), 64, 124);
    JAGE_CHECK(!blob.meshlets.meshlets.empty());
    check_pins({{"meshlets", hex_of(a::serialize_mesh_blob(blob)), "0952a5e02249e0d58e97a68108edb714adcbb45b0dcedfbb24c3cd05a1fdb652"}});
}

void adpcm_streams() {
    check_pins({
        {"adpcm-stereo", audio_hash(tone(44100, 2), a::AudioFormat::AdpcmIma, 0, 0), "2da1f61e88f7f11c3b5db0a62893b417fb0c5488f4cef4e665d76e254b065112"},
        {"adpcm-mono-22k", audio_hash(tone(44100, 1), a::AudioFormat::AdpcmIma, 22050, 0), "5a89414849e48743d5a083ba136e57c07be89db35c1a91962ecd4d1fe80fbc75"},
    });
}

void opus_streams() {
    check_pins({
        {"opus-stereo-96k", audio_hash(tone(48000, 2), a::AudioFormat::Opus, 48000, 96000), "78a7da1b2af9ee055d5f475f2646760ae5e38f278f8b249b4f0f57bc99d4c1b7"},
        {"opus-mono-32k", audio_hash(tone(48000, 1), a::AudioFormat::Opus, 48000, 32000), "7189ac3439c1b9b226fcb948753cdb153339bdd664b11e0fe6822cdce22cdc36"},
    });
}

void mp3_decode() {
    std::vector<std::uint8_t> bytes;
    a::AudioClip c;
    std::string error;
    const bool ok = p::read_file(p::join(p::join(fixtures(), "audio"), "tone.mp3"), bytes) && a::decode_audio(bytes, c, error);
    check_pins({{"mp3-decode", ok ? hex_of_floats(c.samples) : "decode failed: " + error, "8fd36b0b4cdb971e7abe558efafaf987b0192455a0c73df41592188dbb26da4e"}});
}

void resampled_clips() {
    const a::AudioClip clip = tone(44100, 2);
    check_pins({
        {"resample-22050", hex_of_floats(a::resample(clip, 22050).samples), "edca1ec026e0f349ba713df73a6a33288764ad6b1a7752783fd4cb8cfdde37d3"},
        {"resample-48000", hex_of_floats(a::resample(clip, 48000).samples), "2653afb41d31fe52a8c7a9d607faedb2e879decff66a1b216c1cc191c2a32a53"},
        {"resample-32000", hex_of_floats(a::resample(clip, 32000).samples), "ac4460ed07e177d7632037b116a77558f8e3aaefbcc9b656cd30502355eb1eac"},
    });
}

void sdf_atlases() {
    const auto atlas_hash = [](const char* name) {
        std::vector<std::uint8_t> bytes;
        a::Font font;
        std::string error;
        a::AtlasTarget t;
        t.pixel_size = 28; t.radius = 5;
        t.ranges = a::script_ranges("latin");
        a::FontAtlas atlas;
        if (!p::read_file(p::join(p::join(fixtures(), "font"), name), bytes) || !font.load(bytes, error) || !a::build_atlas(font, t, atlas, error)) return std::string("atlas failed");
        return hex_of(a::serialize_atlas(atlas));
    };
    check_pins({{"truetype-atlas", atlas_hash("Roboto-Regular.ttf"), "fb97f49ad739f968c2f072d3ae66356872cf2c9a0d30a90ca37ab46fab3ba454"}, {"cff-atlas", atlas_hash("STIXGeneral.otf"), "c5151dad999d3477ed5c129469bd27c0367d14e9debf8b31c5b319a7088db073"}});
}

void cube_faces() {
    const auto faces_hash = [](const a::Image& src, a::CubeMapping mapping) {
        std::array<a::Image, 6> faces;
        std::string error;
        if (!a::cube_faces(src, mapping, faces, error)) return "faces failed: " + error;
        jage::core::Sha256Stream stream;
        for (const a::Image& f : faces) stream.update(f.pixels);
        return stream.finish().hex();
    };
    const a::Image wide = ramp(256, 128), square = ramp(128, 128), strip = ramp(384, 64);
    check_pins({
        {"cube-latlong", faces_hash(wide, a::CubeMapping::Auto), "34fd6e9ca610835adc31019359e23d9929dde094915767abc58d770dbc0304cd"},
        {"cube-spheremap", faces_hash(square, a::CubeMapping::Spheremap), "40614f6735066c443d8f2f4de9451a23821b7cef0c78f3f4014e2693ed156d11"},
        {"cube-cylindrical", faces_hash(square, a::CubeMapping::Cylindrical), "56a5dd906162499e36740bbc3f63715d75b9ba170ebfa411f43ac08a331f99b0"},
        {"cube-strip", faces_hash(strip, a::CubeMapping::Auto), "8f9ef35a8d71818d4d75680f38ceee525ba4cd0a15307673024bb9f66ecf8c7b"},
    });
}

// the import key of a texture without sprite keys: the one it had before sprite mode
void texture_keys_without_sprites() {
    a::register_basic_importers();
    const a::Importer* imp = a::importer_for("tex/rock.png");
    JAGE_CHECK(imp != nullptr && imp->name == "texture");
    if (imp == nullptr) return;
    jage::core::json::Value settings(jage::core::json::Object{{"filter_mode", jage::core::json::Value(std::string("point"))}});
    const jage::core::Sha256 content = jage::core::sha256(std::string_view("digest texture"));
    jage::core::json::Value sprites = settings;
    sprites.set("sprite_mode", jage::core::json::Value(std::string("multiple")));
    check_pins({
        {"texture-keys-without-sprites", a::import_key(*imp, content, settings, "tex/rock.png").hex(), "2dadfc4c137ebcf20d1b07fd6c594792c89c7833ae39efb122715aa38a55c63b"},
        {"texture-keys-with-sprites", a::import_key(*imp, content, sprites, "tex/rock.png").hex(), "9741c1daf3acad8ae482f4d3cea1e31f636d3c6eb476da8229aca3d9fe4f805f"},
    });
}

// a packed atlas of two ramps with alpha, the small one framed by alpha-0 rows and columns: trim, dilation, per-cell mips, the encoders
void sprite_atlases() {
    const a::Image big = ramp(64, 48), inner = ramp(24, 20);
    a::Image small = inner;
    small.width = 31; small.height = 25;
    small.pixels.assign(static_cast<std::size_t>(small.width) * small.height * 4, 0);
    for (std::size_t i = 0; i < small.pixels.size(); i += 4) small.pixels[i + 1] = 90;
    for (std::uint32_t y = 0; y < inner.height; ++y)
        std::copy_n(inner.pixels.data() + static_cast<std::size_t>(y) * inner.width * 4, inner.width * 4, small.pixels.data() + (static_cast<std::size_t>(y + 2) * small.width + 3) * 4);
    a::SpriteAtlasInput in;
    std::string error;
    in.label = "digest.spriteatlas.json";
    JAGE_CHECK(a::parse_sprite_atlas(R"({"include": ["x"], "mipmaps": true, "mip_levels": 3, "padding": 2, "extrude": 1})", in.doc, error));
    const a::Image* images[] = {&big, &small};
    for (std::uint64_t i = 0; i < 2; ++i) {
        a::SpriteAtlasMember m;
        m.sprite = a::AssetId{i + 1};
        m.texture = a::AssetId{i + 10};
        m.def.rect = a::SpriteRect{0, 0, images[i]->width, images[i]->height};
        m.image = images[i];
        m.label = "ramp";
        in.members.push_back(m);
    }
    const auto atlas_hash = [&](const char* profile) {
        a::SpriteAtlasBlob blob;
        std::string err;
        return a::pack_sprite_atlas(in, profile, blob, err) ? hex_of(a::serialize_sprite_atlas(blob)) : "pack failed: " + err;
    };
    check_pins({{"sprite-atlas-desktop", atlas_hash("desktop"), "4678b49c5d916b3e0d77ad5547d44bdf12b6e67e8f14ad90a88eb983efbf0c3b"},
                {"sprite-atlas-mobile-etc2", atlas_hash("mobile-etc2"), "220157aae418e4f6a5e32aaf5fb9621c86fa86a85ecf873cd1b13121e2f85a35"}});
    if (!a::astc_encoder_available()) { std::printf("    a build without the ASTC encoder: the mobile-astc atlas digest skipped\n"); return; }
    check_pins({{"sprite-atlas-mobile-astc", atlas_hash("mobile-astc"), "9795ff07f92d12a55d1a6a9dc42e263987fd15da3e52086864bf955144ce49bb"}});
}

// an encrypted pack's nonce does not hold the deflated bytes: other bytes here need a new domain string in engine/build/src/pack.cpp
void deflated_packages() {
    check_pins({{"zlib-deflate", hex_of(a::zlib_deflate(ramp(64, 48).pixels)), "e7fbb7d207e27fc88cadcb462dae77ea351c57a0151c81130718c0e2c66d1c4e"}});
}

}  // namespace

JAGE_TEST(digest, every_derivation_hashes_the_same_on_every_platform) {
    block_codecs();
    texture_means();
    lod_chain();
    lod_chain_of_cards();
    meshlets();
    adpcm_streams();
    opus_streams();
    mp3_decode();
    resampled_clips();
    sdf_atlases();
    cube_faces();
    texture_keys_without_sprites();
    sprite_atlases();
    deflated_packages();
}
