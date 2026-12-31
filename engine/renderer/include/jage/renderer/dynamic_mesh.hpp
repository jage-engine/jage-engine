#pragma once
#include <cstdint>
#include <span>
#include <vector>

#include "jage/core/lifetime.hpp"
#include "jage/schema/types.hpp"

// A mesh built in code (manual chapter 15, "Runtime meshes"): Renderer::create_mesh owns it, edits upload at the next frame.
namespace jage::renderer {

enum class IndexFormat : std::uint8_t { UInt16 = 0, UInt32 = 1 };
struct LodRange { std::uint32_t start = 0, count = 0; };  // a level's indices within its submesh's index list
struct LodCurve { float slope = 1, bias = 0; };           // levels per doubling of the error, and the level whose error is the mesh's diameter
// A packed vertex stream's attributes and component formats, numbered as a mesh's stream descriptions store them.
enum class VertexAttribute : std::uint8_t { Position = 0, Normal = 1, Tangent = 2, Color = 3, TexCoord0 = 4, TexCoord1 = 5, TexCoord2 = 6, TexCoord3 = 7, TexCoord4 = 8, TexCoord5 = 9, TexCoord6 = 10, TexCoord7 = 11 };
enum class VertexFormat : std::uint8_t { Float32 = 0, Float16 = 1, UNorm8 = 2, SNorm8 = 3, UNorm16 = 4, SNorm16 = 5 };
// One attribute of the interleaved stream, in the order it lies in a vertex.
struct VertexElement {
    VertexAttribute attribute = VertexAttribute::Position;
    VertexFormat format = VertexFormat::Float32;
    std::uint8_t dimension = 3;  // Float32 1 to 4; the 16-bit formats 2 or 4; the 8-bit formats 4
    bool operator==(const VertexElement&) const = default;
};
[[nodiscard]] std::uint32_t vertex_element_size(const VertexElement& e) noexcept;  // bytes; 0 for a format and dimension that do not go together

class DynamicMesh {
public:
    static constexpr std::uint32_t kUvChannels = 8;    // channels 0 to 3 reach the shaders (TEXCOORD0 to TEXCOORD3), channel 3's four components Lit/GroundSplat
    void clear();                                       // no vertices, one empty submesh, UInt16
    // Setters refuse (false, Error diagnostic) data that does not fit the vertex count; positions set the count.
    bool set_positions(std::span<const schema::Vec3> positions);
    bool set_normals(std::span<const schema::Vec3> normals);
    bool set_tangents(std::span<const schema::Vec4> tangents);
    bool set_colors(std::span<const schema::Color> colors);
    bool set_uvs(std::uint32_t channel, std::span<const schema::Vec2> uvs);
    bool set_uvs4(std::uint32_t channel, std::span<const schema::Vec4> uvs);  // four components; uvs() keeps x and y
    // A packed mesh: one interleaved stream in the declared formats, uploaded as it is, in place of the float attributes.
    bool set_vertex_stream(std::span<const VertexElement> layout, std::uint32_t vertex_count, std::span<const std::uint8_t> bytes);
    [[nodiscard]] bool packed() const noexcept { return !layout_.empty(); }
    [[nodiscard]] std::span<const VertexElement> vertex_layout() const noexcept JAGE_LIFETIMEBOUND { return layout_; }
    [[nodiscard]] std::uint32_t vertex_stride() const noexcept { return stride_; }
    [[nodiscard]] std::span<const std::uint8_t> vertex_bytes() const noexcept JAGE_LIFETIMEBOUND { return packed_; }
    // The next upload drops the CPU copy (Unity's UploadMeshData(true)); a released mesh is refilled whole.
    void release_after_upload() { if (!released_) release_ = true; }
    [[nodiscard]] bool releases_after_upload() const noexcept { return release_; }
    [[nodiscard]] bool readable() const noexcept { return !released_; }
    void release_cpu_copy();                            // the renderer's, after the upload
    [[nodiscard]] std::size_t cpu_bytes() const noexcept;  // the vertex and index bytes the mesh holds
    bool set_index_format(IndexFormat format);         // UInt16 refuses meshes over 65535 vertices
    void set_submesh_count(std::uint32_t count);       // new submeshes are empty, dropped ones lose their indices
    // Triangle list of a submesh; `recalculate_bounds` fits the box to the vertices the list names.
    bool set_indices(std::span<const std::uint32_t> indices, std::uint32_t submesh = 0, bool recalculate_bounds = true);
    void recalculate_bounds();
    bool recalculate_normals();                        // area-weighted face normals per vertex
    bool recalculate_tangents();                       // from uv channel 0, w the handedness
    void set_bounds(const schema::Vec3& min, const schema::Vec3& max);
    // Mesh LODs (Unity's lodCount and SetLods): each submesh's levels as ranges of its index list; level 0 draws near, the
    // renderer switches by the curve. set_lod_count first (1 drops the levels), then every submesh's ranges.
    void set_lod_count(std::uint32_t count);
    bool set_lods(std::uint32_t submesh, std::span<const LodRange> ranges);
    void set_lod_curve(const LodCurve& curve);
    [[nodiscard]] std::uint32_t lod_count() const noexcept { return lod_count_; }
    [[nodiscard]] std::span<const LodRange> lods(std::uint32_t submesh) const noexcept JAGE_LIFETIMEBOUND { return submesh < lods_.size() ? std::span<const LodRange>(lods_[submesh]) : std::span<const LodRange>(); }
    [[nodiscard]] LodCurve lod_curve() const noexcept { return curve_; }
    // The screen fraction (bounding sphere radius over distance and the tangent of half the field of view) below which
    // level `level` draws: the selection curve for a 1080-pixel view with a one-pixel threshold.
    [[nodiscard]] float lod_fraction(std::uint32_t level) const noexcept;

    [[nodiscard]] std::uint32_t vertex_count() const noexcept { return vertex_count_; }
    [[nodiscard]] std::span<const schema::Vec3> positions() const noexcept JAGE_LIFETIMEBOUND { return positions_; }
    [[nodiscard]] std::span<const schema::Vec3> normals() const noexcept JAGE_LIFETIMEBOUND { return normals_; }
    [[nodiscard]] std::span<const schema::Vec4> tangents() const noexcept JAGE_LIFETIMEBOUND { return tangents_; }
    [[nodiscard]] std::span<const schema::Color> colors() const noexcept JAGE_LIFETIMEBOUND { return colors_; }
    [[nodiscard]] std::span<const schema::Vec2> uvs(std::uint32_t channel) const noexcept JAGE_LIFETIMEBOUND { return channel < kUvChannels ? std::span<const schema::Vec2>(uvs_[channel]) : std::span<const schema::Vec2>(); }
    [[nodiscard]] std::span<const schema::Vec4> uvs4(std::uint32_t channel) const noexcept JAGE_LIFETIMEBOUND { return channel < kUvChannels ? std::span<const schema::Vec4>(uvs4_[channel]) : std::span<const schema::Vec4>(); }
    [[nodiscard]] IndexFormat index_format() const noexcept { return index_format_; }
    [[nodiscard]] std::uint32_t submesh_count() const noexcept { return static_cast<std::uint32_t>(submeshes_.size()); }
    [[nodiscard]] std::span<const std::uint32_t> indices(std::uint32_t submesh = 0) const noexcept JAGE_LIFETIMEBOUND { return submesh < submeshes_.size() ? std::span<const std::uint32_t>(submeshes_[submesh]) : std::span<const std::uint32_t>(); }
    [[nodiscard]] std::uint32_t index_count(std::uint32_t submesh = 0) const noexcept { return released_ ? (submesh < released_indices_.size() ? released_indices_[submesh] : 0u) : static_cast<std::uint32_t>(indices(submesh).size()); }
    [[nodiscard]] schema::Vec3 bounds_min() const noexcept { return bounds_min_; }
    [[nodiscard]] schema::Vec3 bounds_max() const noexcept { return bounds_max_; }
    [[nodiscard]] std::uint64_t vertex_version() const noexcept { return vertex_version_; }  // vertex attributes and bounds
    [[nodiscard]] std::uint64_t index_version() const noexcept { return index_version_; }    // indices, submeshes and the index format

private:
    bool fits(std::size_t count, const char* what) const;
    void begin_write();  // a released mesh starts over
    void drop_stale_lods();  // a submesh's LOD ranges go when its index list no longer holds them
    std::vector<VertexElement> layout_;
    std::vector<std::uint8_t> packed_;
    std::uint32_t stride_ = 0, vertex_count_ = 0;
    std::vector<std::uint32_t> released_indices_;  // each submesh's index count while released
    bool release_ = false, released_ = false;
    std::vector<schema::Vec3> positions_, normals_;
    std::vector<schema::Vec4> tangents_;
    std::vector<schema::Color> colors_;
    std::vector<schema::Vec2> uvs_[kUvChannels];
    std::vector<schema::Vec4> uvs4_[kUvChannels];  // set by set_uvs4 only
    std::vector<std::vector<std::uint32_t>> submeshes_{1};
    std::vector<std::vector<LodRange>> lods_{1};
    std::uint32_t lod_count_ = 1;
    LodCurve curve_;
    IndexFormat index_format_ = IndexFormat::UInt16;
    schema::Vec3 bounds_min_{}, bounds_max_{};
    std::uint64_t vertex_version_ = 1, index_version_ = 1;
};

}  // namespace jage::renderer
