#include "jage/assets/texture_file.hpp"

#include <cmath>
#include <cstring>

#include "jage/platform/file.hpp"

namespace jage::assets {

float texture_half_value(std::uint16_t h) noexcept {
    const std::uint32_t sign = (h >> 15) & 1u, exp = (h >> 10) & 31u, mant = h & 1023u;
    float v;
    if (exp == 0) v = std::ldexp(static_cast<float>(mant), -24);
    else if (exp == 31) v = mant ? 0.0f : 1e30f;
    else v = std::ldexp(static_cast<float>(mant | 1024u), static_cast<int>(exp) - 25);
    return sign ? -v : v;
}

namespace {
constexpr char kMagic[8] = {'J', 'A', 'G', 'E', 'T', 'X', 'A', '1'};
constexpr std::size_t kHeader = 40;

std::uint64_t texel_count(const TextureFile& t) { return std::uint64_t{t.width} * t.height * t.layers(); }

void put32(std::vector<std::uint8_t>& out, std::uint32_t v) { for (int i = 0; i < 4; ++i) out.push_back(static_cast<std::uint8_t>(v >> (8 * i))); }
std::uint32_t get32(const std::uint8_t* p) { return std::uint32_t{p[0]} | std::uint32_t{p[1]} << 8 | std::uint32_t{p[2]} << 16 | std::uint32_t{p[3]} << 24; }

// the rules both directions share; the texel vectors are checked by the writer, the reader sizes them itself
const char* invalid(const TextureFile& t) {
    if (static_cast<std::uint8_t>(t.kind) > 2) return "kind outside 2D, 3D and cube";
    if (static_cast<std::uint8_t>(t.sampler.filter) > static_cast<std::uint8_t>(TextureFilter::Trilinear)) return "filter outside point, bilinear and trilinear";
    for (const TextureWrap w : {t.sampler.wrap_u, t.sampler.wrap_v, t.sampler.wrap_w}) if (static_cast<std::uint8_t>(w) > static_cast<std::uint8_t>(TextureWrap::MirrorOnce)) return "wrap mode outside repeat, clamp, mirror and mirror once";
    const bool volume = t.kind == TextureFile::Kind::Texture3D;
    const std::uint32_t max_side = volume ? kTextureFileMaxSide3D : kTextureFileMaxSide;
    if (t.width == 0 || t.height == 0 || t.width > max_side || t.height > max_side) return volume ? "side of 0 or above 2048 in a 3D texture" : "side of 0 or above 16384";
    if (volume ? (t.depth == 0 || t.depth > kTextureFileMaxSide3D) : t.depth != 1) return "depth outside 1 to 2048 for 3D, not 1 for 2D and cube";
    if (t.kind == TextureFile::Kind::Cube && t.width != t.height) return "cube faces that are not square";
    if (static_cast<std::size_t>(t.format) >= std::size(texture_layouts) ||
        (t.format == TextureFormat::RGBAFloat && !t.float_texels) ||
        (texture_layout(t.format).channels < 4 && (t.float_texels || t.srgb || t.kind != TextureFile::Kind::Texture2D)))
        return "invalid texel format for this texture";
    if (t.float_texels && t.kind != TextureFile::Kind::Texture2D) return "RGBA32F texels in a 3D or cube texture";
    if (t.float_texels && t.srgb) return "sRGB RGBA32F texels";
    if (t.sampler.aniso == 0 || t.sampler.aniso > 16) return "anisotropy outside 1 to 16";
    if (!std::isfinite(t.sampler.mip_bias) || std::fabs(t.sampler.mip_bias) > 16.0f) return "mip bias not finite or beyond 16";
    if (t.name.size() > kTextureFileMaxName) return "name longer than 1024 bytes";
    return nullptr;
}
}  // namespace

bool texture_file_valid(const TextureFile& t, std::string& error) {
    if (const char* why = invalid(t)) { error = std::string("texture file: ") + why; return false; }
    const std::uint64_t values = texel_count(t) * (t.float_texels ? 4u : texture_layout(t.format).bytes);
    if (t.float_texels ? t.floats.size() != values || !t.rgba8.empty() : t.rgba8.size() != values || !t.floats.empty()) { error = "texture file: texels that differ from what the sides, depth and format need"; return false; }
    error.clear();
    return true;
}

bool serialize_texture_file(const TextureFile& t, std::vector<std::uint8_t>& out, std::string& error) {
    out.clear();
    if (!texture_file_valid(t, error)) return false;
    out.assign(kMagic, kMagic + 8);
    out.push_back(static_cast<std::uint8_t>(t.kind));
    out.push_back(static_cast<std::uint8_t>(t.texel_format()));
    out.push_back(t.srgb ? 1 : 0);
    out.push_back(static_cast<std::uint8_t>(t.sampler.filter));
    out.push_back(static_cast<std::uint8_t>(t.sampler.wrap_u));
    out.push_back(static_cast<std::uint8_t>(t.sampler.wrap_v));
    out.push_back(static_cast<std::uint8_t>(t.sampler.wrap_w));
    out.push_back(0);
    put32(out, t.width);
    put32(out, t.height);
    put32(out, t.depth);
    put32(out, t.sampler.aniso);
    std::uint32_t bias = 0;
    std::memcpy(&bias, &t.sampler.mip_bias, 4);
    put32(out, bias);
    put32(out, static_cast<std::uint32_t>(t.name.size()));
    out.insert(out.end(), t.name.begin(), t.name.end());
    if (t.float_texels) {
        for (const float f : t.floats) { std::uint32_t bits = 0; std::memcpy(&bits, &f, 4); put32(out, bits); }
    } else {
        out.insert(out.end(), t.rgba8.begin(), t.rgba8.end());
    }
    return true;
}

namespace {
bool parse(std::span<const std::uint8_t> b, TextureFile& out, std::string& error, bool texels) {
    out = TextureFile{};
    auto fail = [&](const char* why) { out = TextureFile{}; error = std::string("texture file: ") + why; return false; };
    if (b.size() < kHeader || std::memcmp(b.data(), kMagic, 8) != 0) return fail("not a JAGETXA1 file");
    if (b[9] >= std::size(texture_layouts)) return fail("unknown texel format");
    if (b[10] > 1) return fail("unknown flags");
    if (b[15] != 0) return fail("reserved byte set");
    out.kind = static_cast<TextureFile::Kind>(b[8]);
    out.format = static_cast<TextureFormat>(b[9]);
    out.float_texels = out.format == TextureFormat::RGBAFloat;
    out.srgb = b[10] == 1;
    out.sampler.filter = static_cast<TextureFilter>(b[11]);
    out.sampler.wrap_u = static_cast<TextureWrap>(b[12]);
    out.sampler.wrap_v = static_cast<TextureWrap>(b[13]);
    out.sampler.wrap_w = static_cast<TextureWrap>(b[14]);
    out.width = get32(b.data() + 16);
    out.height = get32(b.data() + 20);
    out.depth = get32(b.data() + 24);
    out.sampler.aniso = get32(b.data() + 28);
    const std::uint32_t bias = get32(b.data() + 32);
    std::memcpy(&out.sampler.mip_bias, &bias, 4);
    if (const char* why = invalid(out)) return fail(why);
    const std::uint32_t name_bytes = get32(b.data() + 36);
    if (name_bytes > kTextureFileMaxName || name_bytes > b.size() - kHeader) return fail("name longer than 1024 bytes or than the file");
    const std::size_t texels_at = kHeader + name_bytes;
    const std::uint64_t texel_bytes = texel_count(out) * texture_layout(out.format).bytes;
    if (texel_bytes != b.size() - texels_at) return fail("texel bytes that differ from what the sides, depth and format need");
    out.name.assign(reinterpret_cast<const char*>(b.data() + kHeader), name_bytes);
    const std::span<const std::uint8_t> stored = b.subspan(texels_at);
    if (texels && out.float_texels) {
        out.floats.resize(static_cast<std::size_t>(texel_bytes / 4));
        for (std::size_t i = 0; i < out.floats.size(); ++i) { const std::uint32_t bits = get32(stored.data() + i * 4); std::memcpy(&out.floats[i], &bits, 4); }
    } else if (texels) {
        out.rgba8.assign(stored.begin(), stored.end());
    }
    error.clear();
    return true;
}

bool read_path(std::string_view path, TextureFile& out, std::string& error, bool texels) {
    out = TextureFile{};
    platform::MappedFile file;
    if (!file.open(path)) { error = "texture file: cannot read"; return false; }
    return parse(file.bytes(), out, error, texels);
}
}  // namespace

bool deserialize_texture_file(std::span<const std::uint8_t> b, TextureFile& out, std::string& error) { return parse(b, out, error, true); }
bool read_texture_file(std::string_view path, TextureFile& out, std::string& error) { return read_path(path, out, error, true); }
bool read_texture_file_header(std::string_view path, TextureFile& out, std::string& error) { return read_path(path, out, error, false); }

Image texture_file_image(const TextureFile& t) {
    Image img;
    img.width = t.width;
    img.height = t.height;
    img.srgb = !t.float_texels && t.srgb;
    const std::size_t texels = static_cast<std::size_t>(t.width) * t.height;
    if (t.float_texels) {
        img.format = PixelFormat::RGBA32F;
        img.pixels.resize(texels * 16);
        if (t.floats.size() >= texels * 4) std::memcpy(img.pixels.data(), t.floats.data(), texels * 16);
        return img;
    }
    if (t.packed()) {
        const auto layout = texture_layout(t.format);
        if (t.rgba8.size() != texels * layout.bytes) return {};
        img.format = PixelFormat::RGBA32F;
        img.pixels.resize(texels * 16);
        for (std::size_t i = 0; i < texels; ++i) {
            float values[4] = {0, 0, 0, 1};
            const auto* p = t.rgba8.data() + i * layout.bytes;
            for (std::uint32_t j = 0; j < layout.channels; ++j) {
                if (layout.bytes == layout.channels) values[j] = p[j] / 255.0f;
                else {
                    std::uint16_t bits;
                    std::memcpy(&bits, p + 2 * j, 2);
                    values[j] = t.format == TextureFormat::R16 ? bits / 65535.0f : texture_half_value(bits);
                }
            }
            std::memcpy(img.pixels.data() + i * 16, values, 16);
        }
        return img;
    }
    img.format = PixelFormat::RGBA8;
    if (t.rgba8.size() >= texels * 4) img.pixels.assign(t.rgba8.begin(), t.rgba8.begin() + static_cast<std::ptrdiff_t>(texels * 4));
    else img.pixels.assign(texels * 4, 0);
    return img;
}

Image texture_file_face(const TextureFile& t, std::uint32_t face) {
    Image img;
    img.width = t.width;
    img.height = t.height;
    img.srgb = t.srgb;
    const std::size_t bytes = static_cast<std::size_t>(t.width) * t.height * 4;
    const std::size_t at = bytes * face;
    if (!t.float_texels && t.rgba8.size() >= at + bytes) img.pixels.assign(t.rgba8.begin() + static_cast<std::ptrdiff_t>(at), t.rgba8.begin() + static_cast<std::ptrdiff_t>(at + bytes));
    else img.pixels.assign(bytes, 0);
    return img;
}

}  // namespace jage::assets
