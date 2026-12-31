#pragma once
#include <cstddef>
#include <cstdint>
#include <string_view>

#include "jage/core/hash.hpp"

namespace jage::core {

// Per-process tagged handle for script-created render objects (mesh, material, texture, render texture, property block).
inline constexpr std::uint64_t kScriptLocalTagMask = 0xFFFFFF0000000000ULL;
inline constexpr std::uint64_t kScriptLocalTag = 0x53464C0000000000ULL;
inline constexpr std::uint64_t kScriptLocalPrimaryMask = 0xFFFFFF8000000000ULL;
inline constexpr std::uint64_t kScriptLocalSubMask = 0xFFFFFFC000000000ULL;
inline constexpr std::uint64_t kScriptLocalSubExactTag = 0x53464C8000000000ULL;
inline constexpr std::uint64_t kScriptLocalSubHashTag = 0x53464CC000000000ULL;
inline constexpr std::uint64_t kScriptLocalSubMaxOrdinal = (std::uint64_t{1} << 28) - 1;
inline constexpr std::uint32_t kScriptLocalSubMaxPart = (std::uint32_t{1} << 10) - 1;

[[nodiscard]] constexpr bool is_script_local_id(std::uint64_t id) noexcept {
    return (id & kScriptLocalTagMask) == kScriptLocalTag;
}

[[nodiscard]] constexpr std::uint64_t script_local_id(std::uint64_t ordinal) noexcept {
    const std::uint64_t low = ordinal & 0x7FFFFFFFFFULL;
    return kScriptLocalTag | (low == 0 ? 1ULL : low);
}

// Returns the parent object ordinal for a primary handle or exact-packed submesh handle; 0 otherwise.
[[nodiscard]] constexpr std::uint64_t script_local_ordinal(std::uint64_t id) noexcept {
    if ((id & kScriptLocalPrimaryMask) == kScriptLocalTag) return id & 0x7FFFFFFFFFULL;
    if ((id & kScriptLocalSubMask) == kScriptLocalSubExactTag) return (id >> 10) & kScriptLocalSubMaxOrdinal;
    return 0;
}

// Collision-free exact packing for mesh ordinals up to 2^28 - 1 and submesh parts 1..1023; hashes only past that.
[[nodiscard]] constexpr std::uint64_t script_local_submesh_id(std::uint64_t mesh_id, std::uint32_t part) noexcept {
    if (part == 0) return mesh_id;
    const std::uint64_t ord = script_local_ordinal(mesh_id);
    if (ord != 0 && ord <= kScriptLocalSubMaxOrdinal && part <= kScriptLocalSubMaxPart) {
        return kScriptLocalSubExactTag | (ord << 10) | static_cast<std::uint64_t>(part);
    }
    std::uint64_t h = 1469598103934665603ULL;
    for (int i = 0; i < 8; ++i) { h ^= (mesh_id >> (i * 8)) & 0xFFu; h *= 1099511628211ULL; }
    for (int i = 0; i < 4; ++i) { h ^= (part >> (i * 8)) & 0xFFu; h *= 1099511628211ULL; }
    const std::uint64_t low = h & 0x3FFFFFFFFFULL;
    return kScriptLocalSubHashTag | (low == 0 ? 1ULL : low);
}

// The asset id of an asset made in code: FNV-1a 64 of "jage-runtime/<kind>/<name>#<ordinal>", 0 mapped to 1 and kept out of the script-local range.
[[nodiscard]] constexpr std::uint64_t runtime_asset_id(std::string_view kind, std::string_view name, std::uint64_t ordinal) noexcept {
    std::uint64_t h = 14695981039346656037ULL;
    const auto feed = [&h](std::string_view s) {
        for (const char c : s) {
            h ^= static_cast<std::uint8_t>(c);
            h *= 1099511628211ULL;
        }
    };
    feed("jage-runtime/");
    feed(kind);
    feed("/");
    feed(name);
    feed("#");
    char digits[20] = {};
    std::size_t n = 0;
    do {
        digits[n++] = static_cast<char>('0' + ordinal % 10);
        ordinal /= 10;
    } while (ordinal != 0);
    while (n > 0) feed(std::string_view(&digits[--n], 1));
    if (h == 0) h = 1;
    while (is_script_local_id(h)) h = hash_combine(h, 0x9e3779b97f4a7c15ULL);
    return h == 0 ? 1 : h;
}
static_assert(runtime_asset_id("mesh", "cube", 1) == fnv1a64("jage-runtime/mesh/cube#1"));
static_assert(runtime_asset_id("audio-clip", "", 1234567890) == fnv1a64("jage-runtime/audio-clip/#1234567890"));
static_assert(runtime_asset_id("mesh", "cube", 1) == 0xa5d5eee9c6020069ULL);
static_assert(runtime_asset_id("mesh", "cube", 2) == 0xa5d5ebe9c601fb50ULL);
static_assert(is_script_local_id(script_local_id(1)));
static_assert(script_local_ordinal(script_local_id(42)) == 42);
static_assert(is_script_local_id(script_local_submesh_id(script_local_id(42), 2)));
static_assert(script_local_ordinal(script_local_submesh_id(script_local_id(42), 2)) == 42);
static_assert(script_local_submesh_id(script_local_id(42), 1) != script_local_submesh_id(script_local_id(42), 2));
static_assert(script_local_submesh_id(script_local_id(42), 1) != script_local_id(42));
static_assert(!is_script_local_id(0));
static_assert(!is_script_local_id(runtime_asset_id("mesh", "cube", 1)));

}  // namespace jage::core
