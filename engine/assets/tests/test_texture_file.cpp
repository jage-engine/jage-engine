#include <algorithm>
#include <bit>
#include <cstdint>
#include <cstring>
#include <cstdio>
#include <functional>
#include <limits>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/assets/texture_file.hpp"
#include "jage/platform/file.hpp"
#include "jage/test/test.hpp"

namespace a = jage::assets;
namespace p = jage::platform;

namespace {
using Bytes = std::vector<std::uint8_t>;

a::TextureFile volume_2x2x3() {
    a::TextureFile t;
    t.kind = a::TextureFile::Kind::Texture3D;
    t.name = "ripples";
    t.width = 2; t.height = 2; t.depth = 3;
    t.sampler.filter = a::TextureFilter::Point;
    t.sampler.wrap_u = a::TextureWrap::Clamp; t.sampler.wrap_v = a::TextureWrap::Mirror; t.sampler.wrap_w = a::TextureWrap::MirrorOnce;
    t.sampler.aniso = 4; t.sampler.mip_bias = -0.5f;
    for (std::uint8_t i = 0; i < 2 * 2 * 3 * 4; ++i) t.rgba8.push_back(i);
    return t;
}

Bytes written(const a::TextureFile& t) {
    Bytes b;
    std::string error;
    JAGE_CHECK(a::serialize_texture_file(t, b, error));
    return b;
}

void put32(Bytes& b, std::size_t at, std::uint32_t v) { for (int i = 0; i < 4; ++i) b[at + static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(v >> (8 * i)); }

bool refused(const Bytes& b, std::string_view why) {
    a::TextureFile t;
    std::string error;
    return !a::deserialize_texture_file(b, t, error) && error.find(why) != std::string::npos && t.rgba8.empty() && t.floats.empty();
}
}  // namespace

JAGE_TEST(texture_file, the_layout_is_pinned) {
    a::TextureFile t;
    t.name = "x";
    t.width = 1; t.height = 1; t.srgb = true;
    t.rgba8 = {1, 2, 3, 4};
    const Bytes expect = {'J', 'A', 'G', 'E', 'T', 'X', 'A', '1', 0, 0, 1, 1, 0, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 'x', 1, 2, 3, 4};
    JAGE_CHECK(written(t) == expect);
    // every field at its own place: sides, depth, wraps, aniso, bias as IEEE bits
    const Bytes v = written(volume_2x2x3());
    const Bytes head = {'J', 'A', 'G', 'E', 'T', 'X', 'A', '1', 1, 0, 0, 0, 1, 2, 3, 0, 2, 0, 0, 0, 2, 0, 0, 0, 3, 0, 0, 0, 4, 0, 0, 0, 0x00, 0x00, 0x00, 0xBF, 7, 0, 0, 0};
    JAGE_CHECK(v.size() == 40 + 7 + 48 && std::equal(head.begin(), head.end(), v.begin()) && v[47] == 0 && v[94] == 47);
    a::TextureFile wide;
    wide.width = 2; wide.height = 3; wide.float_texels = true;
    wide.floats.assign(2 * 3 * 4, 0.0f);
    wide.floats[0] = 1.0f;
    const Bytes w = written(wide);
    JAGE_CHECK(w[9] == 1 && w[16] == 2 && w[20] == 3 && w[40] == 0x00 && w[41] == 0x00 && w[42] == 0x80 && w[43] == 0x3F && w.size() == 40 + 2 * 3 * 16);
}

JAGE_TEST(texture_file, every_kind_reads_back_as_written) {
    a::TextureFile flat, floats, cube;
    flat.name = "ramp"; flat.width = 3; flat.height = 2; flat.srgb = true;
    for (std::uint8_t i = 0; i < 24; ++i) flat.rgba8.push_back(static_cast<std::uint8_t>(i * 10));
    floats.name = "planes"; floats.width = 2; floats.height = 1; floats.float_texels = true; floats.floats = {0.594f, -1.5f, 1e30f, 0, 1, 2, 3, -0.0f};
    cube.kind = a::TextureFile::Kind::Cube; cube.width = cube.height = 2;
    for (std::size_t i = 0; i < 2 * 2 * 6 * 4; ++i) cube.rgba8.push_back(static_cast<std::uint8_t>(i));
    for (const a::TextureFile& t : {flat, floats, cube, volume_2x2x3()}) {
        const Bytes b = written(t);
        a::TextureFile back;
        std::string error;
        JAGE_CHECK(a::deserialize_texture_file(b, back, error));
        JAGE_CHECK(back.kind == t.kind && back.name == t.name && back.width == t.width && back.height == t.height && back.depth == t.depth && back.srgb == t.srgb && back.float_texels == t.float_texels && back.sampler == t.sampler);
        JAGE_CHECK(back.rgba8 == t.rgba8 && std::ranges::equal(back.floats, t.floats, [](float x, float y) { return std::bit_cast<std::uint32_t>(x) == std::bit_cast<std::uint32_t>(y); }));
        JAGE_CHECK(written(back) == b);
    }
    // a 2D file is an image with its rows as stored, a cube's face f the f-th slab
    const a::Image img = a::texture_file_image(flat);
    JAGE_CHECK(img.width == 3 && img.height == 2 && img.srgb && img.format == a::PixelFormat::RGBA8 && img.pixels == flat.rgba8);
    const a::Image fimg = a::texture_file_image(floats);
    float f0 = 0;
    std::memcpy(&f0, fimg.pixels.data(), 4);
    JAGE_CHECK(fimg.format == a::PixelFormat::RGBA32F && !fimg.srgb && f0 == 0.594f && fimg.pixels.size() == 32);
    const a::Image face = a::texture_file_face(cube, 5);
    JAGE_CHECK(face.width == 2 && face.pixels.size() == 16 && face.pixels[0] == 80 && face.pixels[15] == 95);
}

JAGE_TEST(texture_file, the_writer_refuses_what_the_reader_would) {
    auto refuses = [](const a::TextureFile& t, std::string_view why) {
        Bytes b;
        std::string error;
        return !a::serialize_texture_file(t, b, error) && b.empty() && error.find(why) != std::string::npos;
    };
    a::TextureFile t = volume_2x2x3();
    t.sampler.aniso = 0;
    JAGE_CHECK(refuses(t, "anisotropy"));
    t = volume_2x2x3(); t.sampler.mip_bias = std::numeric_limits<float>::quiet_NaN();
    JAGE_CHECK(refuses(t, "mip bias"));
    t = volume_2x2x3(); t.name.assign(1025, 'n');
    JAGE_CHECK(refuses(t, "name longer"));
    t = volume_2x2x3(); t.width = 2049;
    JAGE_CHECK(refuses(t, "above 2048"));
    t = volume_2x2x3(); t.rgba8.pop_back();
    JAGE_CHECK(refuses(t, "texels that differ"));
    t = volume_2x2x3(); t.float_texels = true; t.floats.assign(48, 0); t.rgba8.clear();
    JAGE_CHECK(refuses(t, "RGBA32F texels in a 3D"));
    t = volume_2x2x3(); t.kind = a::TextureFile::Kind::Texture2D;
    JAGE_CHECK(refuses(t, "depth"));
}

JAGE_TEST(texture_file, malformed_files_are_refused_with_their_defect_before_texels_are_allocated) {
    const Bytes good = written(volume_2x2x3());
    auto with = [&](std::size_t at, std::uint8_t v) { Bytes b = good; b[at] = v; return b; };
    auto with32 = [&](std::size_t at, std::uint32_t v) { Bytes b = good; put32(b, at, v); return b; };
    JAGE_CHECK(refused(Bytes(good.begin(), good.begin() + 39), "not a JAGETXA1 file"));
    JAGE_CHECK(refused(with(7, '2'), "not a JAGETXA1 file"));
    JAGE_CHECK(refused(with(8, 3), "kind"));
    JAGE_CHECK(refused(with(9, 2), "texel format"));
    JAGE_CHECK(refused(with(10, 2), "flags"));
    JAGE_CHECK(refused(with(11, 3), "filter"));
    JAGE_CHECK(refused(with(12, 4), "wrap mode"));
    JAGE_CHECK(refused(with(13, 4), "wrap mode"));
    JAGE_CHECK(refused(with(14, 4), "wrap mode"));
    JAGE_CHECK(refused(with(15, 1), "reserved"));
    JAGE_CHECK(refused(with32(16, 0), "side of 0"));
    JAGE_CHECK(refused(with32(20, 2049), "above 2048"));
    JAGE_CHECK(refused(with32(24, 0), "depth"));
    JAGE_CHECK(refused(with32(24, 2049), "depth"));
    JAGE_CHECK(refused(with(8, 0), "depth"));  // a 2D file of depth 3
    JAGE_CHECK(refused(with(8, 2), "depth"));  // a cube of depth 3
    {
        Bytes flat = with(8, 0);
        put32(flat, 24, 1);
        put32(flat, 16, 16385);
        JAGE_CHECK(refused(flat, "above 16384"));
    }
    {
        Bytes cube = with(8, 2);
        put32(cube, 24, 1);
        put32(cube, 20, 1);
        JAGE_CHECK(refused(cube, "square"));
        cube[9] = 1;
        put32(cube, 20, 2);
        JAGE_CHECK(refused(cube, "RGBA32F texels in a 3D or cube"));
    }
    {
        Bytes fl = with(9, 1);
        JAGE_CHECK(refused(fl, "RGBA32F texels in a 3D"));
        fl[8] = 0; put32(fl, 24, 1);
        JAGE_CHECK(!refused(fl, "sRGB RGBA32F"));
        fl[10] = 1;
        JAGE_CHECK(refused(fl, "sRGB RGBA32F"));
    }
    JAGE_CHECK(refused(with32(28, 0), "anisotropy"));
    JAGE_CHECK(refused(with32(28, 17), "anisotropy"));
    JAGE_CHECK(refused(with32(32, 0x7FC00000u), "mip bias"));  // NaN
    JAGE_CHECK(refused(with32(32, 0x7F800000u), "mip bias"));  // infinity
    JAGE_CHECK(refused(with32(32, 0x41900000u), "mip bias"));  // 18
    JAGE_CHECK(refused(with32(36, 1025), "name longer"));
    JAGE_CHECK(refused(with32(36, 200), "name longer"));
    JAGE_CHECK(refused(Bytes(good.begin(), good.end() - 1), "texel bytes"));
    {
        Bytes longer = good;
        longer.push_back(0);
        JAGE_CHECK(refused(longer, "texel bytes"));
    }
    // 47 bytes that name 2048 x 2048 x 2048 RGBA8 texels (32 GiB)
    Bytes huge = good;
    put32(huge, 16, 2048); put32(huge, 20, 2048); put32(huge, 24, 2048);
    huge.resize(47);
    JAGE_CHECK(refused(huge, "texel bytes"));
}

namespace jage_assets_tests {
std::size_t largest_allocation(const std::function<void()>& fn);
}  // namespace jage_assets_tests

JAGE_TEST(texture_file, a_file_on_disk_is_refused_before_anything_of_its_length_is_allocated) {
    const jage::test::TempDir dir_tmp_1("texture-file-disk", false);
    const std::string& dir = dir_tmp_1.path();
    JAGE_CHECK(p::create_directories(dir));
    constexpr std::size_t kLarge = std::size_t{8} << 20;
    a::TextureFile flat;
    flat.width = flat.height = 1;
    flat.rgba8 = {1, 2, 3, 4};
    const a::TextureFile vol = volume_2x2x3();
    const std::string junk = p::join(dir, "junk.texture"), trailing = p::join(dir, "trailing.texture"), good = p::join(dir, "good.texture");
    {
        Bytes big(kLarge, 0x5A);
        JAGE_CHECK(p::write_file(junk, big));
        Bytes head = written(flat);
        head.resize(kLarge, 0);
        JAGE_CHECK(p::write_file(trailing, head) && p::write_file(good, written(vol)));
    }
    // a file of 8 MiB that is no texture file, and a 1x1 header with megabytes behind it
    const std::pair<std::string, std::string_view> refusals[] = {{junk, "not a JAGETXA1 file"}, {trailing, "texel bytes that differ"}};
    for (const auto& refusal : refusals) {
        const std::string& path = refusal.first;
        const std::string_view why = refusal.second;
        a::TextureFile t, h;
        std::string error, herror;
        bool read = true, header = true;
        const std::size_t largest = jage_assets_tests::largest_allocation([&] { read = a::read_texture_file(path, t, error); header = a::read_texture_file_header(path, h, herror); });
        std::printf("    %s: largest allocation %zu bytes for a file of %zu\n", path.substr(path.rfind('/') + 1).c_str(), largest, kLarge);
        JAGE_CHECK(!read && !header && error.find(why) != std::string::npos && herror.find(why) != std::string::npos && t.rgba8.empty());
        JAGE_CHECK(largest < 64 * 1024);
    }
    // a good file reads back whole; its header alone has everything but the texels
    a::TextureFile back, head;
    std::string error;
    JAGE_CHECK(a::read_texture_file(good, back, error) && back.rgba8 == vol.rgba8 && back.sampler == vol.sampler && back.name == vol.name && back.depth == 3);
    JAGE_CHECK(a::read_texture_file_header(good, head, error) && head.sampler == vol.sampler && head.name == vol.name && head.width == 2 && head.depth == 3 && head.rgba8.empty());
    JAGE_CHECK(!a::read_texture_file(p::join(dir, "missing.texture"), back, error) && error.find("cannot read") != std::string::npos);
    (void)p::remove_directory(dir);
}

JAGE_TEST(texture_file, packed_2d_texels_keep_their_width_and_values) {
    using F = a::TextureFormat;
    for (const auto format : {F::R8, F::RG8, F::R16, F::R16Float, F::RG16Float}) {
        a::TextureFile t, decoded;
        t.width = 2;
        t.height = 1;
        t.format = format;
        t.rgba8.resize(2 * a::texture_layout(format).bytes);
        t.rgba8[0] = 128;
        t.rgba8[1] = 0x3c;
        Bytes bytes = written(t);
        std::string error;
        JAGE_CHECK(bytes.size() == 40 + t.rgba8.size() && a::deserialize_texture_file(bytes, decoded, error));
        JAGE_CHECK(decoded.format == format && decoded.rgba8 == t.rgba8 && decoded.packed());
        const auto image = a::texture_file_image(decoded);
        float values[4]{};
        if (image.pixels.size() >= sizeof values) std::memcpy(values, image.pixels.data(), sizeof values);
        JAGE_CHECK(values[0] == (format == F::R8 || format == F::RG8 ? 128.0f / 255.0f : format == F::R16 ? 15488.0f / 65535.0f : 1.125f));
        JAGE_CHECK(values[2] == 0 && values[3] == 1);
        bytes.pop_back();
        JAGE_CHECK(refused(bytes, "texel bytes"));
        t.srgb = true;
        JAGE_CHECK(!a::texture_file_valid(t, error));
    }
}
