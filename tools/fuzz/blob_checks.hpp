#pragma once
// What a reader that returns success promises its callers, for the blobs several harnesses share: a harness that asserts nothing finds only crashes.
#include "fuzz.hpp"
#include "jage/assets/image.hpp"
#include "jage/assets/mesh.hpp"
#include "jage/assets/texture.hpp"
#include "jage/rhi/rhi.hpp"

namespace jage::fuzz::blob_checks {

// Every mip holds the bytes its format and size need, and the faces divide the chain.
inline void require_texture(const assets::TextureBlob& t) {
    JAGE_FUZZ_REQUIRE(t.faces == 1 || t.faces == 6);
    JAGE_FUZZ_REQUIRE(t.mips.size() % t.faces == 0);
    for (const assets::TextureMip& m : t.mips) {
        JAGE_FUZZ_REQUIRE(m.width >= 1 && m.height >= 1 && m.width <= assets::kMaxImageSide && m.height <= assets::kMaxImageSide);
        const std::uint32_t bw = rhi::format_block_width(t.format), bh = rhi::format_block_height(t.format);
        const std::uint64_t blocks = std::uint64_t{(m.width + bw - 1) / bw} * ((m.height + bh - 1) / bh);
        JAGE_FUZZ_REQUIRE(m.bytes.size() >= blocks * rhi::format_bytes_per_block(t.format));
    }
}

// Each attribute is empty or has a value per vertex, and the indices are whole triangles of existing vertices.
inline void require_primitive(const assets::MeshPrimitive& p) {
    const std::size_t n = p.positions.size();
    for (const std::size_t size : {p.normals.size(), p.tangents.size(), p.uv0.size(), p.uv1.size(), p.uv2.size(), p.uv3.size(), p.colors.size()}) JAGE_FUZZ_REQUIRE(size == 0 || size == n);
    for (const std::size_t size : {p.joints.size(), p.weights.size(), p.joints1.size(), p.weights1.size()}) JAGE_FUZZ_REQUIRE(size == 0 || size == n * 4);
    JAGE_FUZZ_REQUIRE(p.indices.size() % 3 == 0);
    for (const std::uint32_t i : p.indices) JAGE_FUZZ_REQUIRE(i < n);
}

}  // namespace jage::fuzz::blob_checks
