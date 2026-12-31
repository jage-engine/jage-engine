#pragma once
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace jage::core {

// FNV-1a 64: the name hash of components, systems, events and assets across modules.
// Stable forever: it is written into baked chunks and the manifest.
[[nodiscard]] constexpr std::uint64_t fnv1a64(std::string_view s) noexcept {
    std::uint64_t h = 14695981039346656037ULL;
    for (const char c : s) {
        h ^= static_cast<std::uint8_t>(c);
        h *= 1099511628211ULL;
    }
    return h;
}

[[nodiscard]] constexpr std::uint64_t hash_combine(std::uint64_t a, std::uint64_t b) noexcept {
    return a ^ (b + 0x9e3779b97f4a7c15ULL + (a << 6) + (a >> 2));
}

// XXH64 (published xxHash): little-endian byte order, so equal bytes hash equal on every platform.
[[nodiscard]] std::uint64_t xxh64(const void* data, std::size_t size, std::uint64_t seed = 0) noexcept;
// What a program knows of a file it read or wrote; never 0, which stands for "no file".
[[nodiscard]] inline std::uint64_t file_hash(std::string_view bytes) noexcept {
    const std::uint64_t h = xxh64(bytes.data(), bytes.size());
    return h != 0 ? h : 1;
}

}  // namespace jage::core
