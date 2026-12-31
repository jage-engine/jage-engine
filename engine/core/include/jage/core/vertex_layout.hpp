#pragma once
#include <cstdint>
#include <span>

namespace jage::core {

// 0 denotes JAGE's standard 64-byte GpuVertex layout.
inline constexpr std::uint64_t kStandardVertexLayoutHash = 0;

// Canonical vertex layout descriptor slot (format values match rhi::VertexFormat).
struct VertexLayoutSlot {
    std::uint8_t format = 0;
    std::uint32_t offset = 0;
    bool present = false;
};

// Stable FNV-1a 64-bit hash of a vertex layout description (stride + position, normal, tangent, uv0, uv1, color, optional uv2/uv3); 0 denotes standard 64-byte GpuVertex.
[[nodiscard]] constexpr std::uint64_t hash_vertex_layout(std::uint32_t stride, std::span<const VertexLayoutSlot> slots) noexcept {
    if (stride == 0) return kStandardVertexLayoutHash;
    std::uint64_t h = 14695981039346656037ULL;
    const auto mix_byte = [&](std::uint8_t b) noexcept {
        h ^= b;
        h *= 1099511628211ULL;
    };
    const auto mix_u32 = [&](std::uint32_t v) noexcept {
        mix_byte(static_cast<std::uint8_t>(v & 0xFFu));
        mix_byte(static_cast<std::uint8_t>((v >> 8) & 0xFFu));
        mix_byte(static_cast<std::uint8_t>((v >> 16) & 0xFFu));
        mix_byte(static_cast<std::uint8_t>((v >> 24) & 0xFFu));
    };
    mix_u32(stride);
    for (const VertexLayoutSlot& s : slots) {
        mix_byte(s.present ? 1u : 0u);
        mix_byte(s.present ? s.format : 0u);
        mix_u32(s.present ? s.offset : 0u);
    }
    return h == 0 ? 1u : h;
}

}  // namespace jage::core
