// Cube textures from images: strips, crosses, panoramas and mirror balls (manual chapter 10, "Cube textures").
// source: vulkan-spec, blythe1999, own, manual 10 "Cube textures"
#include <algorithm>
#include <cmath>
#include <cstring>

#include "jage/assets/texture.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/saturate.hpp"

namespace jage::assets {

bool parse_cube_mapping(std::string_view name, CubeMapping& out) noexcept {
    if (name == "auto") out = CubeMapping::Auto;
    else if (name == "spheremap") out = CubeMapping::Spheremap;
    else if (name == "cylindrical") out = CubeMapping::Cylindrical;
    else if (name == "full") out = CubeMapping::FullCubemap;
    else if (name == "none") out = CubeMapping::None;
    else return false;
    return true;
}
std::string_view cube_mapping_name(CubeMapping m) noexcept {
    switch (m) {
        case CubeMapping::Auto: return "auto";
        case CubeMapping::Spheremap: return "spheremap";
        case CubeMapping::Cylindrical: return "cylindrical";
        case CubeMapping::FullCubemap: return "full";
        case CubeMapping::None: break;
    }
    return "none";
}

namespace {
constexpr double kPi = 3.14159265358979323846;
enum class Layout { StripH, StripV, CrossH, CrossV, LatLong, Spheremap };

// the direction through texel centre (x, y) of face f (Vulkan specification, Cube Map Face and Coordinate Selection)
void face_direction(int f, std::uint32_t x, std::uint32_t y, std::uint32_t n, double d[3]) {
    const double s = (static_cast<double>(x) + 0.5) / n * 2 - 1, t = (static_cast<double>(y) + 0.5) / n * 2 - 1;
    switch (f) {
        case 0: d[0] = 1; d[1] = -t; d[2] = -s; break;
        case 1: d[0] = -1; d[1] = -t; d[2] = s; break;
        case 2: d[0] = s; d[1] = 1; d[2] = t; break;
        case 3: d[0] = s; d[1] = -1; d[2] = -t; break;
        case 4: d[0] = s; d[1] = -t; d[2] = 1; break;
        default: d[0] = -s; d[1] = -t; d[2] = -1; break;
    }
    const double l = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
    d[0] /= l; d[1] /= l; d[2] /= l;
}

// sRGB decode through detmath, so the faces are the same bytes on every libm
float decode_srgb(float v) noexcept {
    const double d = static_cast<double>(v);
    return static_cast<float>(d <= 0.04045 ? d / 12.92 : core::detmath::pow((d + 0.055) / 1.055, 2.4));
}

// linear RGBA floats of a source pixel (sRGB decoded)
void fetch(const Image& img, std::int64_t x, std::int64_t y, float* out) {
    x = std::clamp<std::int64_t>(x, 0, static_cast<std::int64_t>(img.width) - 1);
    y = std::clamp<std::int64_t>(y, 0, static_cast<std::int64_t>(img.height) - 1);
    const std::size_t i = (static_cast<std::size_t>(y) * img.width + static_cast<std::size_t>(x)) * 4;
    switch (img.format) {
        case PixelFormat::RGBA8: for (std::size_t c = 0; c < 4; ++c) out[c] = static_cast<float>(img.pixels[i + c]) / 255.0f; break;
        case PixelFormat::RGBA16: { std::uint16_t v[4]; std::memcpy(v, img.pixels.data() + i * 2, 8); for (std::size_t c = 0; c < 4; ++c) out[c] = static_cast<float>(v[c]) / 65535.0f; break; }
        case PixelFormat::RGBA32F: std::memcpy(out, img.pixels.data() + i * 4, 16); break;
    }
    if (img.srgb) for (int c = 0; c < 3; ++c) out[c] = decode_srgb(out[c]);
}
// bilinear at image uv (v from the top), u wrapping or clamped
void bilinear(const Image& img, double u, double v, bool wrap_u, float* out) {
    const double fx = u * img.width - 0.5, fy = v * img.height - 0.5;
    const auto x0 = jage::core::saturate_cast<std::int64_t>(std::floor(fx)), y0 = jage::core::saturate_cast<std::int64_t>(std::floor(fy));
    const auto ax = static_cast<float>(fx - static_cast<double>(x0)), ay = static_cast<float>(fy - static_cast<double>(y0));
    const auto w = static_cast<std::int64_t>(img.width);
    auto wx = [&](std::int64_t x) { return wrap_u ? ((x % w) + w) % w : x; };
    float a[4], b[4], c[4], d[4];
    fetch(img, wx(x0), y0, a); fetch(img, wx(x0 + 1), y0, b); fetch(img, wx(x0), y0 + 1, c); fetch(img, wx(x0 + 1), y0 + 1, d);
    for (int k = 0; k < 4; ++k) out[k] = (a[k] * (1 - ax) + b[k] * ax) * (1 - ay) + (c[k] * (1 - ax) + d[k] * ax) * ay;
}

// copies an n by n block at (bx, by) blocks, optionally rotated by 180 degrees
Image block(const Image& src, std::uint32_t n, std::uint32_t bx, std::uint32_t by, bool rotate180) {
    Image f;
    f.width = f.height = n; f.format = src.format; f.srgb = src.srgb;
    const std::size_t bpp = src.bytes_per_pixel();
    f.pixels.resize(static_cast<std::size_t>(n) * n * bpp);
    for (std::uint32_t y = 0; y < n; ++y)
        for (std::uint32_t x = 0; x < n; ++x) {
            const std::uint32_t sx = rotate180 ? n - 1 - x : x;
            const std::uint32_t sy = rotate180 ? n - 1 - y : y;
            std::memcpy(f.pixels.data() + (static_cast<std::size_t>(y) * n + x) * bpp, src.pixels.data() + ((static_cast<std::size_t>(by) * n + sy) * src.width + static_cast<std::size_t>(bx) * n + sx) * bpp, bpp);
        }
    return f;
}
}  // namespace

bool cube_mapping_fits(CubeMapping mapping, std::uint32_t width, std::uint32_t height, std::string& error) {
    const std::uint64_t w = width, h = height;
    if (mapping != CubeMapping::FullCubemap || w == h * 6 || h == w * 6 || w * 3 == h * 4 || w * 4 == h * 3) return true;
    error = "cube_mapping full takes six faces in a strip (6:1 or 1:6) or a cross (4:3 or 3:4), not an image of " + std::to_string(width) + " x " + std::to_string(height);
    return false;
}

bool cube_faces(const Image& src, CubeMapping mapping, std::array<Image, 6>& faces, std::string& error) {
    if (src.width == 0 || src.height == 0 || mapping == CubeMapping::None) { error = "cube: empty image or no mapping"; return false; }
    if (!cube_mapping_fits(mapping, src.width, src.height, error)) return false;
    const std::uint32_t w = src.width, h = src.height;
    Layout layout = Layout::LatLong;
    const bool strip_h = w == h * 6, strip_v = h == w * 6, cross_h = w * 3 == h * 4, cross_v = w * 4 == h * 3;
    switch (mapping) {
        case CubeMapping::Auto: case CubeMapping::FullCubemap:
            if (strip_h) layout = Layout::StripH;
            else if (strip_v) layout = Layout::StripV;
            else if (cross_h) layout = Layout::CrossH;
            else if (cross_v) layout = Layout::CrossV;
            break;
        case CubeMapping::Spheremap: layout = Layout::Spheremap; break;
        case CubeMapping::Cylindrical: layout = Layout::LatLong; break;
        case CubeMapping::None: break;
    }
    switch (layout) {
        case Layout::StripH: for (std::uint32_t f = 0; f < 6; ++f) faces[f] = block(src, h, f, 0, false); return true;
        case Layout::StripV: for (std::uint32_t f = 0; f < 6; ++f) faces[f] = block(src, w, 0, f, false); return true;
        case Layout::CrossH: {
            // row 1: -X +Z +X -Z; +Y above +Z, -Y below
            const std::uint32_t n = w / 4;
            faces[0] = block(src, n, 2, 1, false); faces[1] = block(src, n, 0, 1, false);
            faces[2] = block(src, n, 1, 0, false); faces[3] = block(src, n, 1, 2, false);
            faces[4] = block(src, n, 1, 1, false); faces[5] = block(src, n, 3, 1, false);
            return true;
        }
        case Layout::CrossV: {
            // row 1: -X +Z +X; +Y above, -Y below, -Z at the bottom turned by 180 degrees
            const std::uint32_t n = w / 3;
            faces[0] = block(src, n, 2, 1, false); faces[1] = block(src, n, 0, 1, false);
            faces[2] = block(src, n, 1, 0, false); faces[3] = block(src, n, 1, 2, false);
            faces[4] = block(src, n, 1, 1, false); faces[5] = block(src, n, 1, 3, true);
            return true;
        }
        case Layout::LatLong: case Layout::Spheremap: break;
    }
    const std::uint32_t n = std::max(1u, w / 2);
    for (int f = 0; f < 6; ++f) {
        Image& face = faces[static_cast<std::size_t>(f)];
        face.width = face.height = n; face.format = PixelFormat::RGBA32F; face.srgb = false;
        face.pixels.resize(static_cast<std::size_t>(n) * n * 16);
        auto* out = reinterpret_cast<float*>(face.pixels.data());
        for (std::uint32_t y = 0; y < n; ++y)
            for (std::uint32_t x = 0; x < n; ++x) {
                double d[3];
                face_direction(f, x, y, n, d);
                double u = 0.5, v = 0.5;
                if (layout == Layout::LatLong) {
                    u = 0.5 + core::detmath::atan2(d[0], d[2]) / (2 * kPi);
                    v = core::detmath::acos(std::clamp(d[1], -1.0, 1.0)) / kPi;
                } else {
                    const double m = 2 * std::sqrt(d[0] * d[0] + d[1] * d[1] + (d[2] + 1) * (d[2] + 1));
                    if (m > 1e-9) { u = d[0] / m + 0.5; v = 1 - (d[1] / m + 0.5); }
                }
                bilinear(src, u, v, layout == Layout::LatLong, out + (static_cast<std::size_t>(y) * n + x) * 4);  // a panorama's longitude closes
            }
    }
    return true;
}

}  // namespace jage::assets
