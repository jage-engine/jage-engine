#pragma once
#include "jage/assets/texture.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/roads/street.hpp"

namespace jage::roads {

// The same small repeat for every batch of this material, with a complete mip chain.
[[nodiscard]] inline std::vector<assets::Image> street_tile(StreetMaterial kind) {
    assets::Image image;
    image.width = image.height = 128;
    image.srgb = false;
    std::uint32_t seed = 1346789;
    for (unsigned y = 0; y < 128; ++y) {
        for (unsigned x = 0; x < 128; ++x) {
            seed = 1664525u*seed+1013904223u;
            auto shade = static_cast<std::uint8_t>(255-(seed >> 27));
            if (kind == StreetMaterial::walk || kind == StreetMaterial::parking) {
                const unsigned column = (x+(y/32%2)*32)%64;
                if (y%32 == 0 || column == 0) shade = 118;
                else if (y%32 == 1 || column == 1) shade = 208;
            }
            if (kind == StreetMaterial::iron && x > 9 && x < 118 && y > 9 && y < 118 && x%14 < 7 && y%64 > 5)
                shade = 28;
            image.pixels.insert(image.pixels.end(),{shade,shade,shade,255});
        }
    }
    return assets::build_mips(image,assets::TextureRole::Color,128);
}

[[nodiscard]] inline bool street_mesh(const StreetBatch& batch, renderer::DynamicMesh& mesh) {
    std::vector<schema::Vec3> positions;
    std::vector<schema::Vec2> uv;
    std::vector<schema::Color> tint;
    positions.reserve(batch.vertices.size());
    uv.reserve(batch.vertices.size());
    tint.reserve(batch.vertices.size());
    for (const auto& v : batch.vertices) {
        positions.push_back({v.x,v.y,v.z});
        uv.push_back({v.u,v.v});
        const auto channel = [&](unsigned shift) { return static_cast<float>((v.tint >> shift)&255u)/255; };
        tint.push_back({channel(0),channel(8),channel(16),1});
    }
    mesh.clear();
    return mesh.set_index_format(renderer::IndexFormat::UInt32) && mesh.set_positions(positions) &&
        mesh.set_colors(tint) && mesh.set_uvs(0,uv) && mesh.set_indices(batch.indices) && mesh.recalculate_normals();
}

[[nodiscard]] inline renderer::GpuMaterial street_material(StreetMaterial kind, std::uint32_t tile, bool wet) {
    renderer::GpuMaterial m;
    m.flags = renderer::kVertexTint;
    m.features |= renderer::GpuMaterial::kFeatureMotionReactive;
    renderer::set_temporal_response(m,renderer::TemporalResponse::SurfaceReactive,0.1f);
    m.base_map = tile;
    m.metallic = kind == StreetMaterial::iron ? 0.75f : 0;
    m.smoothness = wet ? 0.81f : kind == StreetMaterial::iron ? 0.46f : 0.24f;
    if (wet) m.base_color[0] = m.base_color[1] = m.base_color[2] = 0.63f;
    return m;
}
}  // namespace jage::roads
