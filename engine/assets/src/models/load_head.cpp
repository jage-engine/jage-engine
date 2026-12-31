#include "jage/assets/load_head.hpp"

#include <algorithm>
#include <array>
#include <bitset>
#include <cmath>
#include <cstring>

namespace jage::assets {
namespace {

constexpr int side = 64;
using Mask = std::bitset<side * side>;
struct Point { double x, y; };

double edge(Point a, Point b, Point p) {
    return (b.x - a.x) * (p.y - a.y) - (b.y - a.y) * (p.x - a.x);
}

Mask draw(const MeshPrimitive& mesh, std::span<const Point> points, Point lo, Point hi) {
    Mask result;
    const auto pixel = [&](std::uint32_t i) {
        const auto p = points[i];
        return Point{side * (p.x - lo.x) / (hi.x - lo.x), side * (p.y - lo.y) / (hi.y - lo.y)};
    };
    for (std::size_t i = 0; i + 2 < mesh.indices.size(); i += 3) {
        const Point a = pixel(mesh.indices[i]), b = pixel(mesh.indices[i + 1]), c = pixel(mesh.indices[i + 2]);
        const double area = edge(a, b, c);
        if (area == 0) continue;
        const int right = std::min(side - 1, static_cast<int>(std::max({a.x, b.x, c.x})));
        const int top = std::min(side - 1, static_cast<int>(std::max({a.y, b.y, c.y})));
        for (int y = static_cast<int>(std::min({a.y, b.y, c.y})); y <= top; ++y) {
            for (int x = static_cast<int>(std::min({a.x, b.x, c.x})); x <= right; ++x) {
                const Point p{x + 0.5, y + 0.5};
                if (edge(a, b, p) * area >= 0 && edge(b, c, p) * area >= 0 && edge(c, a, p) * area >= 0)
                    result[static_cast<std::size_t>(y * side + x)] = true;
            }
        }
    }
    return result;
}

unsigned shape(const MeshPrimitive& full, const MeshPrimitive& coarse) {
    unsigned percent = 100;
    bool seen = false;
    std::vector<Point> points;
    points.reserve(full.positions.size() + coarse.positions.size());
    for (const Point axis : {Point{1, 0}, {1, 1}, {0, 1}, {-1, 1}, {-1, 0}, {-1, -1}, {0, -1}, {1, -1}}) {
        points.clear();
        Point lo{}, hi{};
        for (const auto* mesh : {&full, &coarse}) {
            for (const auto& v : mesh->positions) {
                const Point p{axis.x * static_cast<double>(v.x) + axis.y * static_cast<double>(v.z), static_cast<double>(v.y)};
                if (points.empty()) lo = hi = p;
                lo = {std::min(lo.x, p.x), std::min(lo.y, p.y)};
                hi = {std::max(hi.x, p.x), std::max(hi.y, p.y)};
                points.push_back(p);
            }
        }
        if (hi.x == lo.x || hi.y == lo.y) continue;
        const Mask a = draw(full, points, lo, hi);
        const Mask b = draw(coarse, std::span<const Point>(points).subspan(full.positions.size()), lo, hi);
        const auto count = (a | b).count();
        if (count) percent = std::min(percent, static_cast<unsigned>(100 * (a & b).count() / count));
        seen |= count != 0;
    }
    return seen ? percent : 0;
}

bool usable(const MeshPrimitive& mesh) {
    return !mesh.indices.empty() && mesh.indices.size() % 3 == 0 &&
           std::ranges::all_of(mesh.indices, [&](auto i) { return i < mesh.positions.size(); }) &&
           std::ranges::all_of(mesh.positions, [](auto v) { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); });
}

std::string_view fragile(std::string_view name) {
    std::string token;
    for (std::size_t i = 0; i <= name.size(); ++i) {
        const char c = i == name.size() ? ' ' : name[i];
        const bool upper = c >= 'A' && c <= 'Z';
        if (c >= 'a' && c <= 'z') { token += c; continue; }
        if (upper && i && name[i - 1] >= 'A' && name[i - 1] <= 'Z') { token += static_cast<char>(c + 32); continue; }
        if (token == "lattice" || token == "grating") return "lattice";
        if (token == "rail" || token == "railing" || token == "railings") return "railing";
        if (token == "leaf" || token == "leaves" || token == "foliage") return "leaves";
        if (token == "text" || token == "glyph" || token == "letters") return "text";
        token.clear();
        if (upper) token += static_cast<char>(c + 32);
    }
    return {};
}

}  // namespace

unsigned silhouette_percent(const MeshPrimitive& full, const MeshPrimitive& coarse) {
    return usable(full) && usable(coarse) ? shape(full, coarse) : 0;
}

HeadPolicy head_policy(const core::json::Value& settings) noexcept {
    if (const auto* value = settings.find("coarse")) {
        if (value->as_string() == "never") return HeadPolicy::Never;
        if (value->as_string() == "always") return HeadPolicy::Always;
    }
    return HeadPolicy::Auto;
}

std::string_view head_exclusion(const MeshPrimitive& part, MaterialData::Alpha alpha, HeadPolicy policy, std::string_view name) {
    if (policy == HeadPolicy::Never) return "disabled";
    if (policy == HeadPolicy::Always) return {};
    if (alpha == MaterialData::Alpha::Mask) return "cutout";
    if (alpha == MaterialData::Alpha::Blend) return "blend";
    if (auto reason = fragile(name); !reason.empty()) return reason;
    return fragile(part.name);
}

std::string_view omit_head(const MeshPrimitive& full, const MeshPrimitive* coarse, MaterialData::Alpha alpha,
                           HeadPolicy policy, std::string_view name) {
    if (policy == HeadPolicy::Never) return "disabled";
    if (!coarse || !usable(full) || !usable(*coarse)) return "no_level";
    if (policy == HeadPolicy::Always) return {};
    if (auto why = head_exclusion(full, alpha, policy, name); !why.empty()) return why;
    if (auto why = head_exclusion(*coarse, alpha, policy, name); !why.empty()) return why;
    return shape(full, *coarse) >= kMinSilhouettePercent ? "" : "shape";
}

std::vector<std::uint8_t> texture_head(const TextureBlob& chain) {
    if (chain.faces != 1 || chain.mips.size() < 2) return {};
    const auto n = static_cast<std::uint32_t>(chain.mips.size());
    const auto first = chain.mips.begin() + static_cast<std::ptrdiff_t>(assets::mip_skip_at(n, chain.width, chain.height, n));
    if (first == chain.mips.end() || first == chain.mips.begin()) return {};
    TextureBlob tail;
    tail.format = chain.format;
    tail.srgb = chain.srgb;
    tail.width = first->width;
    tail.height = first->height;
    tail.has_mean = chain.has_mean;
    std::copy_n(chain.mean, 4, tail.mean);
    tail.mips.assign(first, chain.mips.end());
    std::vector<std::uint8_t> bytes;
    const auto put = [&](const auto& value) {
        const auto* p = reinterpret_cast<const std::uint8_t*>(&value);
        bytes.insert(bytes.end(), p, p + sizeof(value));
    };
    put(chain.width);
    put(chain.height);
    put(n);
    put(chain.header_bytes);
    for (const auto& mip : chain.mips) put(static_cast<std::uint64_t>(mip.bytes.size()));
    const auto data = serialize_texture(tail);
    bytes.insert(bytes.end(), data.begin(), data.end());
    return bytes;
}

bool read_texture_head(std::span<const std::uint8_t> bytes, TextureHead& head, TextureBlob& tail) {
    if (bytes.size() < 16) return false;
    TextureHead out;
    std::uint32_t n = 0;
    std::memcpy(&out.width, bytes.data(), 4);
    std::memcpy(&out.height, bytes.data() + 4, 4);
    std::memcpy(&n, bytes.data() + 8, 4);
    std::memcpy(&out.header_bytes, bytes.data() + 12, 4);
    if (out.header_bytes != 52 && out.header_bytes != 32 && out.header_bytes != 28) return false;
    if (!n || n > 16 || bytes.size() < 16 + 8 * n || !deserialize_texture(bytes.subspan(16 + 8 * n), tail)) return false;
    const auto skip = mip_skip_at(n, out.width, out.height, n);
    if (!skip || tail.faces != 1 || tail.mips.size() != n - skip || tail.width != out.width >> skip || tail.height != out.height >> skip) return false;
    out.sizes.resize(n);
    std::memcpy(out.sizes.data(), bytes.data() + 16, 8 * n);
    out.format = tail.format;
    out.srgb = tail.srgb;
    for (std::uint32_t i = 0; i < n; ++i)
        if (out.sizes[i] > UINT32_MAX || !texture_mip_valid(out.format, std::max(1u, out.width >> i), std::max(1u, out.height >> i), out.sizes[i])) return false;
    head = std::move(out);
    return true;
}

std::vector<std::uint8_t> write_head(const ModelHead& model) {
    std::vector<std::uint8_t> bytes;
    const auto put = [&](const auto& value) {
        const auto* p = reinterpret_cast<const std::uint8_t*>(&value);
        bytes.insert(bytes.end(), p, p + sizeof(value));
    };
    for (const auto& [id, head] : model) {
        put(id);
        put(head.source.bytes);
        put(static_cast<std::uint32_t>(head.covers.size()));
        for (auto cover : head.covers) put(cover);
        put(static_cast<std::uint32_t>(head.parts.size()));
        for (const auto& part : head.parts) {
            if (part.lods.empty() || part.lods.size() > kMaxLodLevels) return {};
            put(static_cast<std::uint32_t>(part.lods.size()));
            for (const auto& level : part.lods) {
                put(level.screen_fraction);
                put(level.mesh.bounds_min);
                put(level.mesh.bounds_max);
            }
            const auto body = serialize_mesh_blob(MeshBlob{{part.lods.back()}, {}});
            put(static_cast<std::uint64_t>(body.size()));
            bytes.insert(bytes.end(), body.begin(), body.end());
        }
    }
    return bytes;
}

bool read_head(std::span<const std::uint8_t> bytes, ModelHead& model) {
    ModelHead result;
    const auto take = [&](auto& value) {
        if (bytes.size() < sizeof(value)) return false;
        std::memcpy(&value, bytes.data(), sizeof(value));
        bytes = bytes.subspan(sizeof(value));
        return true;
    };
    while (!bytes.empty()) {
        std::uint64_t id = 0;
        std::uint32_t count = 0;
        MeshHead head;
        if (!take(id) || !id || !take(head.source.bytes) || !take(count) || count > bytes.size() / sizeof(id)) return false;
        head.covers.resize(count);
        for (auto& cover : head.covers) if (!take(cover)) return false;
        if (!take(count) || !count) return false;
        for (std::uint32_t i = 0; i < count; ++i) {
            std::uint32_t n = 0;
            if (!take(n) || !n || n > kMaxLodLevels) return false;
            MeshBlob part, last;
            part.lods.resize(n);
            for (auto& level : part.lods) {
                if (!take(level.screen_fraction) || !take(level.mesh.bounds_min) || !take(level.mesh.bounds_max)) return false;
            }
            std::uint64_t size = 0;
            if (!take(size) || size > bytes.size() || !deserialize_mesh_blob(bytes.first(static_cast<std::size_t>(size)), last) || last.lods.size() != 1) return false;
            bytes = bytes.subspan(static_cast<std::size_t>(size));
            part.lods.back() = std::move(last.lods.front());
            if (!usable(part.lods.back().mesh)) return false;
            if (i && (n > 1) != head.reverse) return false;
            head.reverse = n > 1;
            head.parts.push_back(std::move(part));
        }
        if (!result.emplace(id, std::move(head)).second) return false;
    }
    model = std::move(result);
    return !model.empty();
}

}  // namespace jage::assets
