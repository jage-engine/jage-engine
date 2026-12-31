// source: own, manual 15 "Runtime meshes"
#include "jage/renderer/dynamic_mesh.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <string>

#include "jage/core/diagnostics.hpp"
#include "jage/renderer/math.hpp"
#include "jage/core/detmath.hpp"

namespace jage::renderer {

namespace {
bool refuse(const std::string& why) { core::emit(core::Severity::Error, "renderer", "dynamic mesh: " + why); return false; }
schema::Vec3 sub(const schema::Vec3& a, const schema::Vec3& b) noexcept { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
float half_to_float(std::uint16_t h) noexcept {
    const std::uint32_t sign = (h >> 15) & 1u, exp = (h >> 10) & 31u, mant = h & 1023u;
    const float v = exp == 0 ? std::ldexp(static_cast<float>(mant), -24) : exp == 31 ? (mant != 0 ? 0.0f : 3.4e38f) : std::ldexp(static_cast<float>(mant | 1024u), static_cast<int>(exp) - 25);
    return sign != 0 ? -v : v;
}
// One component of a packed element as the vertex fetch decodes it.
float component(VertexFormat format, const std::uint8_t* p) noexcept {
    switch (format) {
        case VertexFormat::Float32: { float v; std::memcpy(&v, p, 4); return v; }
        case VertexFormat::Float16: { std::uint16_t v; std::memcpy(&v, p, 2); return half_to_float(v); }
        case VertexFormat::UNorm8: return static_cast<float>(*p) / 255.0f;
        case VertexFormat::SNorm8: return std::max(static_cast<float>(static_cast<std::int8_t>(*p)) / 127.0f, -1.0f);
        case VertexFormat::UNorm16: { std::uint16_t v; std::memcpy(&v, p, 2); return static_cast<float>(v) / 65535.0f; }
        case VertexFormat::SNorm16: { std::int16_t v; std::memcpy(&v, p, 2); return std::max(static_cast<float>(v) / 32767.0f, -1.0f); }
    }
    return 0;
}
std::uint32_t component_size(VertexFormat format) noexcept { return format == VertexFormat::Float32 ? 4u : format == VertexFormat::UNorm8 || format == VertexFormat::SNorm8 ? 1u : 2u; }
}  // namespace

std::uint32_t vertex_element_size(const VertexElement& e) noexcept {
    const std::uint32_t d = e.dimension;
    switch (e.format) {
        case VertexFormat::Float32: return d >= 1 && d <= 4 ? d * 4 : 0;
        case VertexFormat::Float16: case VertexFormat::UNorm16: case VertexFormat::SNorm16: return d == 2 || d == 4 ? d * 2 : 0;
        case VertexFormat::UNorm8: case VertexFormat::SNorm8: return d == 4 ? 4 : 0;
    }
    return 0;
}

void DynamicMesh::clear() {
    layout_.clear(); std::vector<std::uint8_t>().swap(packed_); stride_ = 0; vertex_count_ = 0;
    released_indices_.clear(); release_ = released_ = false;
    positions_.clear(); normals_.clear(); tangents_.clear(); colors_.clear();
    for (auto& u : uvs_) u.clear();
    for (auto& u : uvs4_) u.clear();
    submeshes_.assign(1, {});
    lods_.assign(1, {});
    lod_count_ = 1;
    curve_ = {};
    index_format_ = IndexFormat::UInt16;
    bounds_min_ = bounds_max_ = {};
    ++vertex_version_; ++index_version_;
}

bool DynamicMesh::fits(std::size_t count, const char* what) const {
    if (packed()) return refuse(std::string(what) + " of a packed mesh come from its vertex stream (set_vertex_stream)");
    if (released_) return refuse(std::string(what) + " of a released mesh: its vertices come first");
    if (count == 0 || count == positions_.size()) return true;
    return refuse(std::string(what) + " has " + std::to_string(count) + " entries for " + std::to_string(positions_.size()) + " vertices");
}

void DynamicMesh::begin_write() {
    if (!released_) return;
    released_ = false;
    released_indices_.clear();
    layout_.clear(); stride_ = 0; vertex_count_ = 0;
    for (auto& l : lods_) l.clear();  // their index lists went with the release
    ++vertex_version_; ++index_version_;
}

void DynamicMesh::drop_stale_lods() {
    for (std::size_t s = 0; s < lods_.size() && s < submeshes_.size(); ++s)
        if (std::any_of(lods_[s].begin(), lods_[s].end(), [&](const LodRange& r) { return static_cast<std::uint64_t>(r.start) + r.count > submeshes_[s].size(); })) lods_[s].clear();
}

void DynamicMesh::release_cpu_copy() {
    release_ = false;
    if (released_) return;
    released_indices_.resize(submeshes_.size());
    for (std::size_t s = 0; s < submeshes_.size(); ++s) { released_indices_[s] = static_cast<std::uint32_t>(submeshes_[s].size()); std::vector<std::uint32_t>().swap(submeshes_[s]); }
    std::vector<std::uint8_t>().swap(packed_);
    std::vector<schema::Vec3>().swap(positions_); std::vector<schema::Vec3>().swap(normals_);
    std::vector<schema::Vec4>().swap(tangents_); std::vector<schema::Color>().swap(colors_);
    for (auto& u : uvs_) std::vector<schema::Vec2>().swap(u);
    for (auto& u : uvs4_) std::vector<schema::Vec4>().swap(u);
    released_ = true;
}

std::size_t DynamicMesh::cpu_bytes() const noexcept {
    std::size_t n = packed_.capacity() + positions_.capacity() * sizeof(schema::Vec3) + normals_.capacity() * sizeof(schema::Vec3) + tangents_.capacity() * sizeof(schema::Vec4) + colors_.capacity() * sizeof(schema::Color);
    for (const auto& u : uvs_) n += u.capacity() * sizeof(schema::Vec2);
    for (const auto& u : uvs4_) n += u.capacity() * sizeof(schema::Vec4);
    for (const auto& s : submeshes_) n += s.capacity() * sizeof(std::uint32_t);
    return n;
}

bool DynamicMesh::set_vertex_stream(std::span<const VertexElement> layout, std::uint32_t vertex_count, std::span<const std::uint8_t> bytes) {
    std::uint32_t stride = 0, seen = 0;
    bool position = false;
    for (const VertexElement& e : layout) {
        const std::uint32_t size = vertex_element_size(e), bit = 1u << static_cast<std::uint32_t>(e.attribute);
        if (size == 0) return refuse("vertex stream: attribute " + std::to_string(static_cast<int>(e.attribute)) + " has format " + std::to_string(static_cast<int>(e.format)) + " with " + std::to_string(e.dimension) + " components (Float32 1 to 4, 16-bit formats 2 or 4, 8-bit formats 4)");
        if (static_cast<std::uint32_t>(e.attribute) > static_cast<std::uint32_t>(VertexAttribute::TexCoord7) || (seen & bit) != 0) return refuse("vertex stream: attribute " + std::to_string(static_cast<int>(e.attribute)) + " twice or unknown");
        seen |= bit;
        if (e.attribute == VertexAttribute::Position) position = e.dimension >= 3;
        stride += size;
    }
    if (!position) return refuse("vertex stream: a Position of three components or more is required");
    if (bytes.size() != static_cast<std::size_t>(stride) * vertex_count) return refuse("vertex stream: " + std::to_string(bytes.size()) + " bytes for " + std::to_string(vertex_count) + " vertices of " + std::to_string(stride) + " bytes");
    if (index_format_ == IndexFormat::UInt16 && vertex_count > 65535) return refuse("more than 65535 vertices need IndexFormat::UInt32");
    begin_write();
    positions_.clear(); normals_.clear(); tangents_.clear(); colors_.clear();
    for (auto& u : uvs_) u.clear();
    for (auto& u : uvs4_) u.clear();
    if (vertex_count != vertex_count_) for (auto& s : submeshes_) if (std::any_of(s.begin(), s.end(), [&](std::uint32_t i) { return i >= vertex_count; })) { s.clear(); ++index_version_; }
    drop_stale_lods();
    layout_.assign(layout.begin(), layout.end());
    packed_.assign(bytes.begin(), bytes.end());
    stride_ = stride;
    vertex_count_ = vertex_count;
    ++vertex_version_;
    return true;
}

bool DynamicMesh::set_positions(std::span<const schema::Vec3> positions) {
    if (index_format_ == IndexFormat::UInt16 && positions.size() > 65535) return refuse("more than 65535 vertices need IndexFormat::UInt32");
    begin_write();
    if (packed()) { layout_.clear(); std::vector<std::uint8_t>().swap(packed_); stride_ = 0; }
    // a smaller vertex count drops the attributes and indices that no longer fit
    if (positions.size() != positions_.size()) {
        auto trim = [&](auto& v) { if (!v.empty() && v.size() != positions.size()) v.clear(); };
        trim(normals_); trim(tangents_); trim(colors_);
        for (auto& u : uvs_) trim(u);
        for (auto& s : submeshes_) if (std::any_of(s.begin(), s.end(), [&](std::uint32_t i) { return i >= positions.size(); })) { s.clear(); ++index_version_; }
        drop_stale_lods();
    }
    positions_.assign(positions.begin(), positions.end());
    vertex_count_ = static_cast<std::uint32_t>(positions_.size());
    ++vertex_version_;
    return true;
}

bool DynamicMesh::set_normals(std::span<const schema::Vec3> normals) { if (!fits(normals.size(), "normals")) return false; normals_.assign(normals.begin(), normals.end()); ++vertex_version_; return true; }
bool DynamicMesh::set_tangents(std::span<const schema::Vec4> tangents) { if (!fits(tangents.size(), "tangents")) return false; tangents_.assign(tangents.begin(), tangents.end()); ++vertex_version_; return true; }
bool DynamicMesh::set_colors(std::span<const schema::Color> colors) { if (!fits(colors.size(), "colors")) return false; colors_.assign(colors.begin(), colors.end()); ++vertex_version_; return true; }

bool DynamicMesh::set_uvs(std::uint32_t channel, std::span<const schema::Vec2> uvs) {
    if (channel >= kUvChannels) return refuse("uv channel " + std::to_string(channel) + " (0 to 7)");
    if (!fits(uvs.size(), "uvs")) return false;
    uvs_[channel].assign(uvs.begin(), uvs.end());
    uvs4_[channel].clear();
    ++vertex_version_;
    return true;
}

bool DynamicMesh::set_uvs4(std::uint32_t channel, std::span<const schema::Vec4> uvs) {
    if (channel >= kUvChannels) return refuse("uv channel " + std::to_string(channel) + " (0 to 7)");
    if (!fits(uvs.size(), "uvs")) return false;
    uvs4_[channel].assign(uvs.begin(), uvs.end());
    uvs_[channel].resize(uvs.size());
    for (std::size_t i = 0; i < uvs.size(); ++i) uvs_[channel][i] = {uvs[i].x, uvs[i].y};
    ++vertex_version_;
    return true;
}

bool DynamicMesh::set_index_format(IndexFormat format) {
    begin_write();
    if (format == IndexFormat::UInt16 && vertex_count_ > 65535) return refuse("IndexFormat::UInt16 with more than 65535 vertices");
    index_format_ = format;
    ++index_version_;
    return true;
}

void DynamicMesh::set_submesh_count(std::uint32_t count) {
    begin_write();
    submeshes_.resize(std::max(1u, count));
    lods_.resize(submeshes_.size());
    ++index_version_;
}

void DynamicMesh::set_lod_count(std::uint32_t count) {
    begin_write();
    lod_count_ = std::max(1u, count);
    for (auto& l : lods_) l.clear();
    ++index_version_;
}

bool DynamicMesh::set_lods(std::uint32_t submesh, std::span<const LodRange> ranges) {
    begin_write();
    if (submesh >= submeshes_.size()) return refuse("LODs of submesh " + std::to_string(submesh) + " of " + std::to_string(submeshes_.size()));
    if (ranges.size() != lod_count_) return refuse(std::to_string(ranges.size()) + " LOD ranges for a LOD count of " + std::to_string(lod_count_));
    for (const LodRange& r : ranges)
        if (r.count % 3 != 0 || r.start % 3 != 0 || r.start + r.count > submeshes_[submesh].size())
            return refuse("a LOD range " + std::to_string(r.start) + "+" + std::to_string(r.count) + " outside the submesh's " + std::to_string(submeshes_[submesh].size()) + " indices or not whole triangles");
    lods_[submesh].assign(ranges.begin(), ranges.end());
    ++index_version_;
    return true;
}

void DynamicMesh::set_lod_curve(const LodCurve& curve) {
    curve_ = curve;
    ++index_version_;
}

// source: own, manual 15 "Runtime mesh LODs and adoption"
float DynamicMesh::lod_fraction(std::uint32_t level) const noexcept {
    const float levels_per_doubling = std::isfinite(curve_.slope) && curve_.slope > 0 ? curve_.slope : 1.0f;
    const float bias = std::isfinite(curve_.bias) ? curve_.bias : 0.0f;
    const float doublings = (static_cast<float>(level) - bias) / levels_per_doubling;
    constexpr float precision = std::numeric_limits<float>::digits;
    const float error_per_diameter = core::detmath::exp2f(std::clamp(doublings, -precision, precision));
    // mesh_lod_scale converts the shared mesh table to this view's lines and pixel budget.
    constexpr float reference_lines = 1080.0f;
    return 1.0f / (reference_lines * error_per_diameter);
}

bool DynamicMesh::set_indices(std::span<const std::uint32_t> indices, std::uint32_t submesh, bool recalculate) {
    if (submesh >= submeshes_.size()) return refuse("submesh " + std::to_string(submesh) + " of " + std::to_string(submeshes_.size()));
    if (indices.size() % 3 != 0) return refuse("a triangle list needs a multiple of three indices");
    begin_write();
    for (const std::uint32_t i : indices) if (i >= vertex_count_) return refuse("index " + std::to_string(i) + " beyond " + std::to_string(vertex_count_) + " vertices");
    submeshes_[submesh].assign(indices.begin(), indices.end());
    drop_stale_lods();
    if (recalculate) recalculate_bounds();
    ++index_version_;
    return true;
}

void DynamicMesh::recalculate_bounds() {
    if (released_) return;  // the bounds of the uploaded vertices stay
    bounds_min_ = bounds_max_ = {};
    if (packed() && vertex_count_ != 0) {
        std::uint32_t offset = 0;
        VertexFormat format = VertexFormat::Float32;
        for (const VertexElement& e : layout_) { if (e.attribute == VertexAttribute::Position) { format = e.format; break; } offset += vertex_element_size(e); }
        const std::uint32_t step = component_size(format);
        for (std::uint32_t i = 0; i < vertex_count_; ++i) {
            const std::uint8_t* at = packed_.data() + static_cast<std::size_t>(i) * stride_ + offset;
            const schema::Vec3 p{component(format, at), component(format, at + step), component(format, at + 2 * step)};
            if (i == 0) bounds_min_ = bounds_max_ = p;
            bounds_min_ = {std::min(bounds_min_.x, p.x), std::min(bounds_min_.y, p.y), std::min(bounds_min_.z, p.z)};
            bounds_max_ = {std::max(bounds_max_.x, p.x), std::max(bounds_max_.y, p.y), std::max(bounds_max_.z, p.z)};
        }
    } else if (!positions_.empty()) {
        bounds_min_ = bounds_max_ = positions_[0];
        for (const schema::Vec3& p : positions_) {
            bounds_min_ = {std::min(bounds_min_.x, p.x), std::min(bounds_min_.y, p.y), std::min(bounds_min_.z, p.z)};
            bounds_max_ = {std::max(bounds_max_.x, p.x), std::max(bounds_max_.y, p.y), std::max(bounds_max_.z, p.z)};
        }
    }
    ++vertex_version_;
}

void DynamicMesh::set_bounds(const schema::Vec3& min, const schema::Vec3& max) { bounds_min_ = min; bounds_max_ = max; ++vertex_version_; }

bool DynamicMesh::recalculate_normals() {
    if (packed() || released_) return refuse("recalculate_normals needs float positions the mesh still holds");
    if (positions_.empty()) return refuse("recalculate_normals without vertices");
    std::vector<schema::Vec3> n(positions_.size(), schema::Vec3{});
    for (const auto& s : submeshes_) {
        for (std::size_t t = 0; t + 2 < s.size(); t += 3) {
            const schema::Vec3& a = positions_[s[t]];
            const schema::Vec3 face = cross(sub(positions_[s[t + 1]], a), sub(positions_[s[t + 2]], a));  // length: twice the area
            for (int k = 0; k < 3; ++k) { schema::Vec3& v = n[s[t + static_cast<std::size_t>(k)]]; v = {v.x + face.x, v.y + face.y, v.z + face.z}; }
        }
    }
    for (schema::Vec3& v : n) v = normalize(v);
    normals_ = std::move(n);
    ++vertex_version_;
    return true;
}

bool DynamicMesh::recalculate_tangents() {
    if (packed() || released_) return refuse("recalculate_tangents needs float attributes the mesh still holds");
    if (positions_.empty() || normals_.empty() || uvs_[0].empty()) return refuse("recalculate_tangents needs positions, normals and uv channel 0");
    std::vector<schema::Vec3> tan(positions_.size(), schema::Vec3{}), bit(positions_.size(), schema::Vec3{});
    for (const auto& s : submeshes_) {
        for (std::size_t t = 0; t + 2 < s.size(); t += 3) {
            const std::uint32_t i0 = s[t], i1 = s[t + 1], i2 = s[t + 2];
            const schema::Vec3 e1 = sub(positions_[i1], positions_[i0]), e2 = sub(positions_[i2], positions_[i0]);
            const float du1 = uvs_[0][i1].x - uvs_[0][i0].x, dv1 = uvs_[0][i1].y - uvs_[0][i0].y, du2 = uvs_[0][i2].x - uvs_[0][i0].x, dv2 = uvs_[0][i2].y - uvs_[0][i0].y;
            const float det = du1 * dv2 - du2 * dv1;
            if (std::fabs(det) < 1e-20f) continue;
            const float r = 1.0f / det;
            const schema::Vec3 sd{(e1.x * dv2 - e2.x * dv1) * r, (e1.y * dv2 - e2.y * dv1) * r, (e1.z * dv2 - e2.z * dv1) * r};
            const schema::Vec3 td{(e2.x * du1 - e1.x * du2) * r, (e2.y * du1 - e1.y * du2) * r, (e2.z * du1 - e1.z * du2) * r};
            for (const std::uint32_t i : {i0, i1, i2}) { tan[i] = {tan[i].x + sd.x, tan[i].y + sd.y, tan[i].z + sd.z}; bit[i] = {bit[i].x + td.x, bit[i].y + td.y, bit[i].z + td.z}; }
        }
    }
    tangents_.resize(positions_.size());
    for (std::size_t i = 0; i < positions_.size(); ++i) {
        const schema::Vec3& nn = normals_[i];
        // Gram-Schmidt against the normal; w from the bitangent's side
        const float d = dot(nn, tan[i]);
        schema::Vec3 t = normalize({tan[i].x - nn.x * d, tan[i].y - nn.y * d, tan[i].z - nn.z * d});
        if (dot(t, t) < 0.5f) t = std::fabs(nn.x) < 0.9f ? normalize(cross({1, 0, 0}, nn)) : normalize(cross({0, 1, 0}, nn));
        const float w = dot(cross(nn, t), bit[i]) < 0 ? -1.0f : 1.0f;
        tangents_[i] = {t.x, t.y, t.z, w};
    }
    ++vertex_version_;
    return true;
}

}  // namespace jage::renderer
