// Sprite atlases: packing, the block and mip rule, trim, dilation and extrusion, compression, profiles (manual 46, "Sprite atlases").
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/assets/image.hpp"
#include "jage/assets/sprite.hpp"
#include "jage/assets/sprite_atlas.hpp"
#include "jage/assets/texture.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/core/sha256.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/test/test.hpp"

namespace a = jage::assets;
namespace p = jage::platform;
namespace j = jage::core::json;
namespace r = jage::rhi;

namespace {

a::Image solid(std::uint32_t w, std::uint32_t h, std::uint8_t red, std::uint8_t green, std::uint8_t blue, std::uint8_t alpha = 255) {
    a::Image img;
    img.width = w; img.height = h; img.format = a::PixelFormat::RGBA8; img.srgb = true;
    img.pixels.resize(static_cast<std::size_t>(w) * h * 4);
    for (std::size_t i = 0; i < img.pixels.size(); i += 4) { img.pixels[i] = red; img.pixels[i + 1] = green; img.pixels[i + 2] = blue; img.pixels[i + 3] = alpha; }
    return img;
}
std::uint8_t* texel(a::Image& img, std::uint32_t x, std::uint32_t y) { return img.pixels.data() + (static_cast<std::size_t>(y) * img.width + x) * 4; }

a::SpriteAtlasMember member(std::uint64_t id, const a::Image& img, std::string label, a::TextureFilter filter = a::TextureFilter::Point) {
    a::SpriteAtlasMember m;
    m.sprite = a::AssetId{id};
    m.texture = a::AssetId{id + 0x1000000};
    m.def.name = label;
    m.def.rect = a::SpriteRect{0, 0, img.width, img.height};
    m.image = &img;
    m.filter = filter;
    m.label = std::move(label);
    return m;
}

a::SpriteAtlasDocument document(std::string_view text) {
    a::SpriteAtlasDocument d;
    std::string error;
    JAGE_CHECK(a::parse_sprite_atlas(text, d, error));
    if (!error.empty()) std::printf("    %s\n", error.c_str());
    return d;
}

// level k of a layer as RGBA8
a::Image level(const a::SpriteAtlasBlob& blob, std::uint32_t layer, std::uint32_t k) {
    a::Image out;
    std::string error;
    const a::TextureMip& m = blob.layers[layer].mips[k];
    JAGE_CHECK(a::decode_texture(blob.layers[layer].format, m.width, m.height, m.bytes, out, error));
    return out;
}

j::Value parse(std::string_view text) {
    j::Value v;
    j::ParseError error;
    JAGE_CHECK(j::parse(text, v, error));
    return v;
}

}  // namespace

JAGE_TEST(sprite, packing_is_byte_identical_whatever_the_input_order) {
    // the acceptance set: 800 images of 120 x 120 in cells of 122 (padding 2, b 1): 16 a layer of 512, 50 layers
    std::vector<a::Image> images;
    images.reserve(800);
    for (std::uint32_t i = 0; i < 800; ++i) {
        a::Image img = solid(120, 120, static_cast<std::uint8_t>(i), static_cast<std::uint8_t>(i >> 8), 77);
        for (std::uint32_t y = 0; y < 120; ++y) texel(img, (i + y) % 120, y)[2] = 200;
        images.push_back(std::move(img));
    }
    a::SpriteAtlasInput in;
    in.label = "acceptance.spriteatlas.json";
    in.doc = document(R"({"include": ["sprites"], "max_page_size": 512, "padding": 2, "compression": "none", "filter_mode": "point"})");
    for (std::uint32_t i = 0; i < 800; ++i) in.members.push_back(member(1000 + i, images[i], "sprite_" + std::to_string(i)));
    a::SpriteAtlasBlob blob;
    std::string error;
    JAGE_CHECK(a::pack_sprite_atlas(in, "desktop", blob, error));
    JAGE_CHECK(blob.layer_count == 50 && blob.layer_size == 512 && blob.entries.size() == 800 && blob.layers.size() == 50 && blob.layers[0].format == r::Format::RGBA8Srgb);
    if (blob.entries.size() == 800) JAGE_CHECK(std::ranges::count_if(blob.entries, [](const a::SpriteAtlasEntry& e) { return e.layer == 49; }) == 16);
    const std::vector<std::uint8_t> bytes = a::serialize_sprite_atlas(blob);
    // the same members reversed and interleaved
    a::SpriteAtlasInput shuffled = in;
    std::ranges::reverse(shuffled.members);
    for (std::size_t i = 0; i + 1 < shuffled.members.size(); i += 2) std::swap(shuffled.members[i], shuffled.members[i + 1]);
    a::SpriteAtlasBlob again;
    JAGE_CHECK(a::pack_sprite_atlas(shuffled, "desktop", again, error) && a::serialize_sprite_atlas(again) == bytes);
    a::SpriteAtlasBlob read;
    JAGE_CHECK(a::deserialize_sprite_atlas(bytes, read) && a::serialize_sprite_atlas(read) == bytes);
    // an entry's texels are its image's, at its rect
    if (!blob.entries.empty()) {
        const a::SpriteAtlasEntry& e = blob.entries.front();
        const a::Image layer = level(blob, e.layer, 0);
        JAGE_CHECK(e.width == 120 && e.height == 120 && e.trim_x == 0 && e.trim_y == 0 && layer.pixels.size() == 512u * 512u * 4u);
        if (layer.pixels.size() == 512u * 512u * 4u) {
            const std::uint8_t* got = layer.pixels.data() + (static_cast<std::size_t>(e.y + 5) * 512 + e.x + 7) * 4;
            const std::uint8_t* want = images[0].pixels.data() + (5 * 120 + 7) * 4;
            JAGE_CHECK(std::equal(got, got + 4, want));
        }
    }
    // a member twice is refused
    a::SpriteAtlasInput twice = in;
    twice.members.push_back(twice.members.front());
    JAGE_CHECK(!a::pack_sprite_atlas(twice, "desktop", again, error) && error.find("twice") != std::string::npos);
    // the reader refuses an unknown profile, a layer format other than the header's compression and a border past the untrimmed size
    const auto refused = [&](std::size_t at, std::uint8_t value) {
        std::vector<std::uint8_t> bad = bytes;
        bad[at] = value;
        a::SpriteAtlasBlob ignored;
        return !a::deserialize_sprite_atlas(bad, ignored);
    };
    constexpr std::size_t kProfileLenAt = 12, kCompressionAt = 20, kFirstBorderAt = 40 + 8 + 9 * 2;
    JAGE_CHECK(bytes.size() > kFirstBorderAt && bytes[kProfileLenAt] == 0 && bytes[kCompressionAt] == static_cast<std::uint8_t>(a::TextureCompression::None));
    JAGE_CHECK(refused(kCompressionAt, static_cast<std::uint8_t>(a::TextureCompression::Normal)) && refused(kFirstBorderAt + 1, 0xFF));
    // a block-compressed blob carries its profile name and refuses a corrupt profile name
    a::SpriteAtlasInput compressed_in = in;
    compressed_in.doc.compression = a::TextureCompression::Normal;
    compressed_in.members.resize(1);
    a::SpriteAtlasBlob compressed_blob;
    JAGE_CHECK(a::pack_sprite_atlas(compressed_in, "desktop", compressed_blob, error));
    std::vector<std::uint8_t> compressed_bytes = a::serialize_sprite_atlas(compressed_blob);
    JAGE_CHECK(compressed_bytes.size() > 16 && compressed_bytes[16] == 'd');
    compressed_bytes[16] = 'x';
    a::SpriteAtlasBlob bad_profile;
    JAGE_CHECK(!a::deserialize_sprite_atlas(compressed_bytes, bad_profile));
    // a member of another colour space, a member that is not 8-bit RGBA, and more than 256 layers fail naming the member or the atlas
    a::Image linear = images[1];
    linear.srgb = false;
    a::SpriteAtlasInput mixed = in;
    mixed.members.resize(2);
    mixed.members[1].image = &linear;
    JAGE_CHECK(!a::pack_sprite_atlas(mixed, "desktop", again, error) && error.find("sprite_1") != std::string::npos && error.find("colour space") != std::string::npos);
    a::Image wide;
    a::convert(images[1], a::PixelFormat::RGBA16, wide);
    mixed.members[1].image = &wide;
    JAGE_CHECK(!a::pack_sprite_atlas(mixed, "desktop", again, error) && error.find("sprite_1") != std::string::npos && error.find("8-bit RGBA") != std::string::npos);
    std::vector<a::Image> big;
    big.reserve(257);
    a::SpriteAtlasInput many;
    many.label = "many.spriteatlas.json";
    many.doc = document(R"({"include": ["x"], "max_page_size": 256, "padding": 2, "compression": "none"})");
    for (std::uint32_t i = 0; i < 257; ++i) {
        big.push_back(solid(254, 254, 1, 2, static_cast<std::uint8_t>(i)));
        many.members.push_back(member(5000 + i, big.back(), "big_" + std::to_string(i)));
    }
    JAGE_CHECK(!a::pack_sprite_atlas(many, "desktop", again, error) && error.find("many.spriteatlas.json") != std::string::npos && error.find("256 layers") != std::string::npos);
}

JAGE_TEST(sprite, level_two_texels_at_a_cell_edge_never_mix) {
    // red and blue side by side; with 4 levels every level's blocks stay inside one cell: b = 4 x 8 on desktop and mobile-etc2, 6 x 8 on mobile-astc
    const a::Image red = solid(60, 60, 255, 0, 0), blue = solid(60, 60, 0, 0, 255);
    a::SpriteAtlasInput in;
    in.label = "edge.spriteatlas.json";
    in.doc = document(R"({"include": ["x"], "padding": 0, "mipmaps": true, "mip_levels": 4, "filter_mode": "bilinear"})");
    in.members = {member(1, red, "red", a::TextureFilter::Bilinear), member(2, blue, "blue", a::TextureFilter::Bilinear)};
    std::vector<std::pair<const char*, std::uint32_t>> profiles{{"desktop", 32}, {"mobile-etc2", 32}};
    if (a::astc_encoder_available()) profiles.emplace_back("mobile-astc", 48);
    else std::printf("    a build without the ASTC encoder: the mobile-astc case skipped\n");
    for (const auto& [profile, b] : profiles) {
        a::SpriteAtlasBlob blob;
        std::string error;
        JAGE_CHECK(a::pack_sprite_atlas(in, profile, blob, error));
        JAGE_CHECK(blob.mip_levels == 4 && blob.layer_count == 1 && blob.entries.size() == 2);
        if (blob.entries.size() != 2 || blob.mip_levels != 4) continue;
        const a::Image l2 = level(blob, 0, 2);
        for (const a::SpriteAtlasEntry& e : blob.entries) {
            // the cell is the rect rounded up to b: 64 on desktop and mobile-etc2, 96 on mobile-astc; its level-2 texels hold one colour
            JAGE_CHECK(e.x % b == 0 && e.y % b == 0);
            const std::uint32_t side = (60 + b - 1) / b * b, x0 = e.x >> 2, y0 = e.y >> 2, n = side >> 2;
            const bool is_red = e.sprite.value == 1;
            std::uint32_t mixed = 0;
            for (std::uint32_t y = y0; y < y0 + n && y < l2.height; ++y)
                for (std::uint32_t x = x0; x < x0 + n && x < l2.width; ++x) {
                    const std::uint8_t* t = l2.pixels.data() + (static_cast<std::size_t>(y) * l2.width + x) * 4;
                    if ((is_red ? t[2] : t[0]) > 24) ++mixed;
                }
            if (mixed != 0) std::printf("    %s: %u level-2 texels of the %s cell hold the other colour\n", profile, mixed, is_red ? "red" : "blue");
            JAGE_CHECK(mixed == 0);
        }
        // the two cells touch: the edge column of one is beside the other's
        const a::SpriteAtlasEntry& p0 = blob.entries[0];
        const a::SpriteAtlasEntry& p1 = blob.entries[1];
        JAGE_CHECK((p0.x + (60 + b - 1) / b * b == p1.x && p0.y == p1.y) || (p1.x + (60 + b - 1) / b * b == p0.x && p0.y == p1.y) || p0.x == p1.x);
    }
}

JAGE_TEST(sprite, trim_dilation_and_extrusion) {
    // 16 x 16: an opaque 8 x 6 block, red left half, blue right half, at x 4..11, rows 5..10 from the top; the rest alpha 0 and black
    a::Image img = solid(16, 16, 0, 0, 0, 0);
    for (std::uint32_t y = 5; y < 11; ++y)
        for (std::uint32_t x = 4; x < 12; ++x) { std::uint8_t* t = texel(img, x, y); t[0] = x < 8 ? 255 : 0; t[2] = x < 8 ? 0 : 255; t[3] = 255; }
    a::SpriteAtlasInput in;
    in.label = "trim.spriteatlas.json";
    in.doc = document(R"({"include": ["x"], "padding": 6, "extrude": 1, "compression": "none", "filter_mode": "point"})");
    in.members = {member(1, img, "trimmed"), member(2, img, "bordered")};
    in.members[1].def.border[0] = in.members[1].def.border[2] = 1;
    a::SpriteAtlasBlob blob;
    std::string error;
    JAGE_CHECK(a::pack_sprite_atlas(in, "desktop", blob, error) && blob.entries.size() == 2);
    if (blob.entries.size() != 2) return;
    const a::SpriteAtlasEntry& t = blob.entries[0];
    const a::SpriteAtlasEntry& b = blob.entries[1];
    // trimmed: the opaque block, its offset from the untrimmed rect's bottom-left corner; a sprite with a border keeps its rect
    JAGE_CHECK(t.width == 8 && t.height == 6 && t.trim_x == 4 && t.trim_y == 5 && t.untrimmed_width == 16 && t.untrimmed_height == 16);
    JAGE_CHECK(b.width == 16 && b.height == 16 && b.trim_x == 0 && b.trim_y == 0 && b.border[0] == 1 && b.border[2] == 1);
    a::Image layer = level(blob, t.layer, 0);
    const auto at = [&](std::int64_t x, std::int64_t y) { return texel(layer, static_cast<std::uint32_t>(x), static_cast<std::uint32_t>(y)); };
    // extrusion: one texel outward, edges and corners copied with their alpha
    JAGE_CHECK(at(t.x - 1, t.y + 2)[0] == 255 && at(t.x - 1, t.y + 2)[3] == 255 && at(t.x + 8, t.y + 2)[2] == 255 && at(t.x + 8, t.y + 2)[3] == 255);
    JAGE_CHECK(at(t.x - 1, t.y - 1)[0] == 255 && at(t.x - 1, t.y - 1)[3] == 255 && at(t.x + 8, t.y + 6)[2] == 255);
    // dilation: beyond the extrusion the cell is alpha 0 in the colour of the nearest opaque texel
    JAGE_CHECK(at(t.x - 3, t.y + 2)[3] == 0 && at(t.x - 3, t.y + 2)[0] == 255 && at(t.x - 3, t.y + 2)[2] == 0);
    JAGE_CHECK(at(t.x + 10, t.y + 2)[3] == 0 && at(t.x + 10, t.y + 2)[2] == 255 && at(t.x + 10, t.y + 2)[0] == 0);
    // the bordered sprite's transparent texels took the block's colours too, its alpha stays 0
    JAGE_CHECK(at(b.x, b.y)[3] == 0 && at(b.x, b.y)[0] == 255 && at(b.x + 15, b.y + 15)[3] == 0 && at(b.x + 15, b.y + 15)[2] == 255);
    // ties go to the lowest y, then the lowest x: the texel above the red/blue seam takes red
    a::Image tie = solid(4, 3, 0, 0, 0, 0);
    texel(tie, 1, 2)[0] = 255; texel(tie, 1, 2)[3] = 255;
    texel(tie, 2, 2)[2] = 255; texel(tie, 2, 2)[3] = 255;
    a::dilate_alpha(tie, 0, 0, 4, 3);
    JAGE_CHECK(texel(tie, 1, 0)[0] == 255 && texel(tie, 2, 0)[0] == 255 && texel(tie, 3, 0)[0] == 255 && texel(tie, 0, 0)[0] == 255 && texel(tie, 0, 0)[3] == 0);
    JAGE_CHECK(texel(tie, 3, 1)[2] == 255 && texel(tie, 3, 1)[0] == 0 && texel(tie, 3, 2)[2] == 255);
    // 16-bit texels dilate too
    a::Image tie16;
    a::convert(tie, a::PixelFormat::RGBA16, tie16);
    for (std::size_t i = 0; i < tie16.pixels.size(); i += 8) if (tie16.pixels[i + 6] == 0 && tie16.pixels[i + 7] == 0) { tie16.pixels[i] = tie16.pixels[i + 1] = tie16.pixels[i + 4] = tie16.pixels[i + 5] = 0; }
    a::dilate_alpha(tie16, 0, 0, 4, 3);
    JAGE_CHECK(tie16.pixels.size() == 4u * 3u * 8u && tie16.pixels[0] == 0xFF && tie16.pixels[1] == 0xFF && tie16.pixels[6] == 0 && tie16.pixels[7] == 0);
    // a fully transparent sprite keeps a 1 x 1 rect
    const a::Image empty = solid(5, 5, 9, 9, 9, 0);
    in.members = {member(3, empty, "empty")};
    JAGE_CHECK(a::pack_sprite_atlas(in, "desktop", blob, error) && blob.entries.size() == 1 && blob.entries[0].width == 1 && blob.entries[0].height == 1);
}

JAGE_TEST(sprite, sprite_textures_dilate_alpha_at_import) {
    jage::jobs::start();
    const jage::test::TempDir root_tmp("assets-sprite-dilate", false);
    const std::string& root = root_tmp.path();
    JAGE_CHECK(p::create_directories(p::join(root, "assets/sprites")));
    a::Image img = solid(8, 8, 0, 0, 0, 0);
    texel(img, 6, 1)[1] = 200; texel(img, 6, 1)[3] = 255;
    JAGE_CHECK(p::write_file(p::join(root, "assets/sprites/dot.png"), a::encode_png(img)) && p::write_file(p::join(root, "assets/sprites/kept.png"), a::encode_png(img)));
    a::Database db(root);
    JAGE_CHECK(db.open());
    db.scan();
    const auto set = [&](std::string_view path, std::string_view settings) {
        const auto rec = db.find_path(path);
        JAGE_CHECK(rec != nullptr);
        if (rec != nullptr) JAGE_CHECK(db.set_entry_settings(rec->id, parse(settings)));
    };
    set("sprites/dot.png", R"({"sprite_mode": "single"})");
    set("sprites/kept.png", R"({"sprite_mode": "single", "alpha_dilate": false})");
    db.scan();
    const auto read = [&](std::string_view path, a::Image& out) {
        const auto rec = db.find_path(path);
        a::TextureRole role;
        return rec != nullptr && a::read_texture_image(db, rec->id, out, role);
    };
    a::Image dot, kept;
    JAGE_CHECK(read("sprites/dot.png", dot) && read("sprites/kept.png", kept));
    if (dot.pixels.size() == 256 && kept.pixels.size() == 256) {
        JAGE_CHECK(texel(dot, 0, 7)[1] == 200 && texel(dot, 0, 7)[3] == 0 && texel(dot, 6, 1)[3] == 255);
        JAGE_CHECK(texel(kept, 0, 7)[1] == 0 && texel(kept, 0, 7)[3] == 0);
    }
    a::SpriteImport out;
    std::string error;
    JAGE_CHECK(!a::parse_sprite_import(parse(R"({"sprite_mode": "single", "alpha_dilate": 1})"), 8, 8, out, error, "dot") && error.find("alpha_dilate") != std::string::npos);
    jage::jobs::stop();
}

JAGE_TEST(sprite, atlas_compression_follows_the_filter) {
    const a::Image img = solid(8, 8, 10, 20, 30);
    a::SpriteAtlasInput in;
    in.label = "ui.spriteatlas.json";
    in.doc = document(R"({"include": ["ui"]})");
    in.members = {member(1, img, "ui/a.png#a", a::TextureFilter::Point), member(2, img, "ui/b.png#b", a::TextureFilter::Point)};
    // point: lossless RGBA8 on every profile
    for (const char* profile : {"desktop", "low", "mobile-astc", "mobile-etc2"}) {
        const a::SpriteAtlasFormat f = a::sprite_atlas_format(in, profile);
        JAGE_CHECK(f.filter == a::TextureFilter::Point && f.compression == a::TextureCompression::None && f.format == r::Format::RGBA8Srgb && f.block == 1 && f.warning.empty());
    }
    // another filter: the profile's block format
    in.members[0].filter = in.members[1].filter = a::TextureFilter::Trilinear;
    JAGE_CHECK(a::sprite_atlas_format(in, "desktop").format == r::Format::BC7Srgb && a::sprite_atlas_format(in, "low").format == r::Format::BC7Srgb && a::sprite_atlas_format(in, "desktop").block == 4);
    JAGE_CHECK(a::sprite_atlas_format(in, "mobile-astc").format == r::Format::ASTC6x6Srgb && a::sprite_atlas_format(in, "mobile-astc").block == 6);
    JAGE_CHECK(a::sprite_atlas_format(in, "mobile-etc2").format == r::Format::Etc2Rgba8Srgb && a::sprite_atlas_format(in, "mobile-etc2").block == 4);
    // filters that differ: bilinear, and the warning names the first two
    in.members[1].filter = a::TextureFilter::Point;
    const a::SpriteAtlasFormat mixed = a::sprite_atlas_format(in, "desktop");
    JAGE_CHECK(mixed.filter == a::TextureFilter::Bilinear && mixed.format == r::Format::BC7Srgb && mixed.warning.find("ui/a.png#a trilinear, ui/b.png#b point") != std::string::npos);
    // the document's compression wins on every profile, its filter over the members'
    in.doc = document(R"({"include": ["ui"], "compression": "high", "filter_mode": "point"})");
    JAGE_CHECK(a::sprite_atlas_format(in, "desktop").format == r::Format::BC7Srgb && a::sprite_atlas_format(in, "mobile-astc").format == r::Format::ASTC4x4Srgb && a::sprite_atlas_format(in, "mobile-astc").filter == a::TextureFilter::Point);
    // linear members take the linear twins: RGBA8, BC7, ASTC and ETC2 read without sRGB decoding
    a::Image linear = img;
    linear.srgb = false;
    a::SpriteAtlasInput lin = in;
    for (a::SpriteAtlasMember& m : lin.members) m.image = &linear;
    lin.doc = document(R"({"include": ["ui"]})");
    JAGE_CHECK(a::sprite_atlas_format(lin, "desktop").format == r::Format::BC7Unorm && a::sprite_atlas_format(lin, "mobile-astc").format == r::Format::ASTC6x6Unorm && !a::sprite_atlas_format(lin, "mobile-astc").srgb);
    JAGE_CHECK(a::sprite_atlas_format(lin, "mobile-etc2").format == r::Format::Etc2Rgba8Unorm);
    lin.doc = document(R"({"include": ["ui"], "compression": "none"})");
    JAGE_CHECK(a::sprite_atlas_format(lin, "desktop").format == r::Format::RGBA8Unorm);
    // the encoders' quality follows the compression as for textures
    lin.doc = document(R"({"include": ["ui"], "compression": "high"})");
    JAGE_CHECK(a::sprite_atlas_format(lin, "desktop").quality == 2 && a::sprite_atlas_format(in, "desktop").quality == 2);
    lin.doc = document(R"({"include": ["ui"], "compression": "low"})");
    JAGE_CHECK(a::sprite_atlas_format(lin, "desktop").quality == 0);
    // a loose sprite texture takes the rule from its own filter
    jage::jobs::start();
    const jage::test::TempDir root_tmp("assets-sprite-compression", false);
    const std::string& root = root_tmp.path();
    JAGE_CHECK(p::create_directories(p::join(root, "assets/ui")));
    for (const char* f : {"ui/point.png", "ui/smooth.png", "ui/forced.png", "ui/plain.png"}) JAGE_CHECK(p::write_file(p::join(root, std::string("assets/") + f), a::encode_png(img)));
    a::Database db(root);
    JAGE_CHECK(db.open());
    db.scan();
    const auto set = [&](std::string_view path, std::string_view settings) {
        const auto rec = db.find_path(path);
        if (rec != nullptr) JAGE_CHECK(db.set_entry_settings(rec->id, parse(settings)));
    };
    set("ui/point.png", R"({"sprite_mode": "single", "filter_mode": "point"})");
    set("ui/smooth.png", R"({"sprite_mode": "single"})");
    set("ui/forced.png", R"({"sprite_mode": "single", "filter_mode": "point", "compression": "normal"})");
    set("ui/plain.png", R"({"filter_mode": "point"})");
    db.scan();
    const auto compression = [&](std::string_view path) {
        a::TextureFormatSettings fs;
        std::string error;
        const auto rec = db.find_path(path);
        return rec != nullptr && a::parse_format_settings(rec->metadata, fs, error) ? fs.all.compression : a::TextureCompression::High;
    };
    JAGE_CHECK(compression("ui/point.png") == a::TextureCompression::None && compression("ui/smooth.png") == a::TextureCompression::Normal);
    JAGE_CHECK(compression("ui/forced.png") == a::TextureCompression::Normal && compression("ui/plain.png") == a::TextureCompression::Normal);
    jage::jobs::stop();
}

JAGE_TEST(sprite, every_profile_is_checked_and_scale_halves_mobile) {
    // 2100 texels wide: a desktop layer of 4096 holds it, the mobile profiles' cap of 2048 does not
    const a::Image wide = solid(2100, 4, 1, 2, 3);
    a::SpriteAtlasInput in;
    in.label = "wide.spriteatlas.json";
    in.doc = document(R"({"include": ["x"], "max_page_size": 4096, "compression": "none"})");
    in.members = {member(1, wide, "wide.png#wide")};
    std::string error;
    JAGE_CHECK(!a::check_sprite_atlas_profiles(in, error) && error.find("wide.png#wide") != std::string::npos && error.find("2102") != std::string::npos && error.find("low") != std::string::npos);
    in.doc = document(R"({"include": ["x"], "max_page_size": 4096, "compression": "none", "scale": {"mobile": 0.5, "low": 0.5}})");
    JAGE_CHECK(a::check_sprite_atlas_profiles(in, error));
    // scale halves a mobile sprite and its pixels per unit, so its world size stays; "mobile" covers both mobile profiles
    const a::Image small = solid(64, 32, 1, 2, 3);
    in.doc = document(R"({"include": ["x"], "compression": "none", "padding": 0, "scale": {"mobile": 0.5}})");
    in.members = {member(1, small, "small.png#small")};
    in.members[0].pixels_per_unit = 32;
    in.members[0].def.border[0] = 8;
    a::SpriteAtlasBlob desktop, mobile;
    JAGE_CHECK(a::pack_sprite_atlas(in, "desktop", desktop, error) && a::pack_sprite_atlas(in, "mobile-astc", mobile, error));
    if (desktop.entries.size() == 1 && mobile.entries.size() == 1) {
        JAGE_CHECK(desktop.entries[0].width == 64 && desktop.entries[0].pixels_per_unit == 32.0f && desktop.entries[0].border[0] == 8 && desktop.layer_size == 64);
        JAGE_CHECK(mobile.entries[0].width == 32 && mobile.entries[0].height == 16 && mobile.entries[0].pixels_per_unit == 16.0f && mobile.entries[0].border[0] == 4 && mobile.layer_size == 32);
    }
    // the document's keys and their bounds
    a::SpriteAtlasDocument d;
    for (const char* bad : {R"({"max_page_size": 300})", R"({"max_page_size": 128})", R"({"padding": 17})", R"({"padding": 2, "extrude": 2})", R"({"scale": {"mobile": 0.3}})", R"({"scale": {"console": 0.5}})",
                            R"({"mip_levels": 9})", R"({"compression": "best"})", R"({"filter_mode": "cubic"})", R"({"include": "ui"})", R"([])"})
        JAGE_CHECK(!a::parse_sprite_atlas(bad, d, error) && !error.empty());
    JAGE_CHECK(!a::parse_sprite_atlas(R"({"include": ["ui"], "paddng": 4})", d, error) && error.find("paddng") != std::string::npos);
    JAGE_CHECK(a::parse_sprite_atlas(R"({"include": ["ui"], "scale": {"mobile": 0.25}, "mipmaps": true})", d, error) && d.shift_for("mobile") == 2 && d.shift_for("mobile-astc") == 2 && d.shift_for("mobile-etc2") == 2 && d.shift_for("desktop") == 0 && d.extrude == 1 && d.padding == 2);
    JAGE_CHECK(a::parse_sprite_atlas(R"({"include": ["ui"], "scale": {"mobile": 0.5, "mobile-etc2": 0.25}})", d, error) && d.shift_for("mobile-astc") == 1 && d.shift_for("mobile-etc2") == 2);
    a::SpriteAtlasDocument back;
    JAGE_CHECK(a::parse_sprite_atlas(a::sprite_atlas_json(d), back, error) && a::sprite_atlas_json(back) == a::sprite_atlas_json(d));
}

JAGE_TEST(sprite, an_atlas_derives_from_its_project_and_a_sprite_claimed_twice_fails_both) {
    jage::jobs::start();
    const jage::test::TempDir root_tmp("assets-sprite-atlas-db", false);
    const std::string& root = root_tmp.path();
    JAGE_CHECK(p::create_directories(p::join(root, "assets/sprites/props")) && p::create_directories(p::join(root, "assets/atlases")));
    JAGE_CHECK(p::write_file(p::join(root, "assets/sprites/hero.png"), a::encode_png(solid(32, 16, 200, 10, 10))));
    JAGE_CHECK(p::write_file(p::join(root, "assets/sprites/props/crate.png"), a::encode_png(solid(16, 16, 10, 200, 10))));
    JAGE_CHECK(p::write_text(p::join(root, "assets/atlases/main.spriteatlas.json"), R"({"include": ["sprites"], "exclude": [], "padding": 2})"));
    a::Database db(root);
    JAGE_CHECK(db.open());
    db.scan();
    const auto set = [&](std::string_view path, std::string_view settings) {
        const auto rec = db.find_path(path);
        if (rec != nullptr) JAGE_CHECK(db.set_entry_settings(rec->id, parse(settings)));
    };
    set("sprites/hero.png", R"({"sprite_mode": "multiple", "sprites": [{"name": "idle", "rect": [0, 0, 16, 16]}, {"name": "run", "rect": [16, 0, 16, 16]}]})");
    set("sprites/props/crate.png", R"({"sprite_mode": "single", "filter_mode": "point"})");
    db.scan();
    // the document imports with its sub-asset `layers`
    const auto doc = db.find_path("atlases/main.spriteatlas.json");
    JAGE_CHECK(doc != nullptr && doc->imported && doc->subassets.size() == 1 && doc->subassets[0].name == "layers");
    a::SpriteAtlasBlob blob;
    std::string error, warning;
    JAGE_CHECK(a::derive_sprite_atlas(db, "atlases/main.spriteatlas.json", "desktop", blob, error, &warning));
    JAGE_CHECK(blob.entries.size() == 3 && blob.layer_count == 1 && warning.find("differ") != std::string::npos);
    const std::uint64_t misses = db.derivations().misses();
    JAGE_CHECK(a::derive_sprite_atlas(db, "atlases/main.spriteatlas.json", "desktop", blob, error) && db.derivations().misses() == misses);
    // a second atlas over the crate: both fail, each naming the other
    JAGE_CHECK(p::write_text(p::join(root, "assets/atlases/props.spriteatlas.json"), R"({"include": ["sprites/props/crate.png"]})"));
    db.scan();
    JAGE_CHECK(!a::derive_sprite_atlas(db, "atlases/main.spriteatlas.json", "desktop", blob, error) && error.find("atlases/props.spriteatlas.json") != std::string::npos);
    JAGE_CHECK(!a::derive_sprite_atlas(db, "atlases/props.spriteatlas.json", "desktop", blob, error) && error.find("atlases/main.spriteatlas.json") != std::string::npos);
    // a malformed document fails its import naming the key
    JAGE_CHECK(p::write_text(p::join(root, "assets/atlases/props.spriteatlas.json"), R"({"padding": 99})"));
    db.scan();
    const auto bad = db.find_path("atlases/props.spriteatlas.json");
    JAGE_CHECK(bad != nullptr && !bad->imported && bad->error.find("padding") != std::string::npos);
    // a member that re-imports under another key_version re-derives the atlas: the key holds each member's importer and key_version
    JAGE_CHECK(db.save());
    {
        a::Database again(root);
        JAGE_CHECK(again.open());
        again.scan();
        JAGE_CHECK(a::derive_sprite_atlas(again, "atlases/main.spriteatlas.json", "desktop", blob, error) && again.derivations().misses() == 0);
    }
    const a::Importer* texture = a::importer_for("x.png");
    JAGE_CHECK(texture != nullptr && texture->key_version != nullptr);
    if (texture != nullptr) {
        const a::Importer original = *texture;
        a::Importer stepped = original;
        stepped.key_version = [](const j::Value* settings, std::string_view) -> std::uint32_t { return settings != nullptr && settings->find("sprite_mode") != nullptr ? 7u : 0u; };
        a::register_importer(stepped);
        {
            a::Database stepped_db(root);
            JAGE_CHECK(stepped_db.open());
            stepped_db.scan();
            const auto hero = stepped_db.find_path("sprites/hero.png");
            JAGE_CHECK(hero != nullptr && hero->key_version == 7);
            JAGE_CHECK(a::derive_sprite_atlas(stepped_db, "atlases/main.spriteatlas.json", "desktop", blob, error) && stepped_db.derivations().misses() == 1);
            JAGE_CHECK(stepped_db.save());
        }
        a::register_importer(original);
    }
    jage::jobs::stop();
}

JAGE_TEST(sprite, uncompressed_atlas_shares_a_format_neutral_key_and_bytes_across_mobile_formats) {
    jage::jobs::start();
    const jage::test::TempDir root_tmp("assets-sprite-atlas-neutral", false);
    const std::string& root = root_tmp.path();
    for (const char* sub : {"assets/sprites/point", "assets/sprites/scaled", "assets/sprites/block", "assets/atlases"})
        JAGE_CHECK(p::create_directories(p::join(root, sub)));
    const std::vector<std::uint8_t> png = a::encode_png(solid(32, 16, 200, 10, 10));
    JAGE_CHECK(p::write_file(p::join(root, "assets/sprites/point/hero.png"), png));
    JAGE_CHECK(p::write_file(p::join(root, "assets/sprites/scaled/hero.png"), png));
    JAGE_CHECK(p::write_file(p::join(root, "assets/sprites/block/hero.png"), png));
    JAGE_CHECK(p::write_text(p::join(root, "assets/atlases/point.spriteatlas.json"), R"({"include": ["sprites/point"], "compression": "none", "filter_mode": "point"})"));
    JAGE_CHECK(p::write_text(p::join(root, "assets/atlases/scaled.spriteatlas.json"), R"({"include": ["sprites/scaled"], "compression": "none", "filter_mode": "point", "scale": {"mobile-etc2": 0.5}})"));
    JAGE_CHECK(p::write_text(p::join(root, "assets/atlases/block.spriteatlas.json"), R"({"include": ["sprites/block"], "compression": "normal", "filter_mode": "bilinear"})"));
    a::Database db(root);
    JAGE_CHECK(db.open());
    db.scan();
    for (const char* rel : {"sprites/point/hero.png", "sprites/scaled/hero.png", "sprites/block/hero.png"})
        if (const auto rec = db.find_path(rel)) JAGE_CHECK(db.set_entry_settings(rec->id, parse(R"({"sprite_mode": "multiple", "filter_mode": "point", "sprites": [{"name": "idle", "rect": [0, 0, 16, 16]}, {"name": "run", "rect": [16, 0, 16, 16]}]})")));
    db.scan();
    a::SpriteAtlasInput point_in, scaled_in, block_in;
    std::vector<a::Image> point_imgs, scaled_imgs, block_imgs;
    std::string error;
    JAGE_CHECK(a::collect_sprite_atlas(db, "atlases/point.spriteatlas.json", point_in, point_imgs, error));
    JAGE_CHECK(a::collect_sprite_atlas(db, "atlases/scaled.spriteatlas.json", scaled_in, scaled_imgs, error));
    JAGE_CHECK(a::collect_sprite_atlas(db, "atlases/block.spriteatlas.json", block_in, block_imgs, error));
    const jage::core::Sha256 astc_key = a::sprite_atlas_key(db, "atlases/point.spriteatlas.json", point_in, "mobile-astc");
    const jage::core::Sha256 etc2_key = a::sprite_atlas_key(db, "atlases/point.spriteatlas.json", point_in, "mobile-etc2");
    const jage::core::Sha256 desktop_key = a::sprite_atlas_key(db, "atlases/point.spriteatlas.json", point_in, "desktop");
    JAGE_CHECK(astc_key == etc2_key);
    JAGE_CHECK(!(astc_key == desktop_key));
    a::SpriteAtlasBlob astc_blob, etc2_blob;
    JAGE_CHECK(a::pack_sprite_atlas(point_in, "mobile-astc", astc_blob, error) && a::pack_sprite_atlas(point_in, "mobile-etc2", etc2_blob, error));
    const std::vector<std::uint8_t> astc_bytes = a::serialize_sprite_atlas(astc_blob);
    const std::vector<std::uint8_t> etc2_bytes = a::serialize_sprite_atlas(etc2_blob);
    JAGE_CHECK(astc_blob.profile.empty() && etc2_blob.profile.empty() && astc_bytes == etc2_bytes);
    a::SpriteAtlasBlob back;
    JAGE_CHECK(a::deserialize_sprite_atlas(astc_bytes, back) && back.profile.empty() && a::serialize_sprite_atlas(back) == astc_bytes);
    // a per-profile scale override produces distinct keys even for an uncompressed atlas
    const jage::core::Sha256 scaled_astc = a::sprite_atlas_key(db, "atlases/scaled.spriteatlas.json", scaled_in, "mobile-astc");
    const jage::core::Sha256 scaled_etc2 = a::sprite_atlas_key(db, "atlases/scaled.spriteatlas.json", scaled_in, "mobile-etc2");
    JAGE_CHECK(!(scaled_astc == scaled_etc2));
    // a block-compressed atlas keeps distinct keys and its own profile header, and an empty profile on it is refused
    const jage::core::Sha256 block_astc_key = a::sprite_atlas_key(db, "atlases/block.spriteatlas.json", block_in, "mobile-astc");
    const jage::core::Sha256 block_etc2_key = a::sprite_atlas_key(db, "atlases/block.spriteatlas.json", block_in, "mobile-etc2");
    JAGE_CHECK(!(block_astc_key == block_etc2_key));
    a::SpriteAtlasBlob block_blob;
    JAGE_CHECK(a::pack_sprite_atlas(block_in, "mobile-etc2", block_blob, error) && block_blob.profile == "mobile-etc2");
    std::vector<std::uint8_t> bad_block = a::serialize_sprite_atlas(block_blob);
    bad_block.erase(bad_block.begin() + 16, bad_block.begin() + 16 + static_cast<std::ptrdiff_t>(block_blob.profile.size()));
    bad_block[12] = bad_block[13] = bad_block[14] = bad_block[15] = 0;
    JAGE_CHECK(!a::deserialize_sprite_atlas(bad_block, back));
    JAGE_CHECK(a::sprite_atlas_matches_profile(astc_blob, "mobile-astc") && a::sprite_atlas_matches_profile(astc_blob, "mobile-etc2"));
    JAGE_CHECK(a::sprite_atlas_matches_profile(block_blob, "mobile-etc2") && !a::sprite_atlas_matches_profile(block_blob, "mobile-astc"));
    jage::jobs::stop();
}
