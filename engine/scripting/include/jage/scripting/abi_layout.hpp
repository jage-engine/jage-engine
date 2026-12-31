#pragma once
#include <cstddef>
#include <cstdint>

#include "jage/core/hash.hpp"
#include "jage/scripting/abi.h"

// Spaces are dropped from the hashed text: preprocessors stringize them differently.
namespace jage::scripting {

constexpr std::uint64_t abi_text_hash(const char* s) noexcept {
    std::uint64_t h = 0xcbf29ce484222325ULL;
    for (; *s != 0; ++s) {
        if (*s == ' ') continue;
        h ^= static_cast<unsigned char>(*s);
        h *= 0x100000001b3ULL;
    }
    return h;
}

constexpr std::uint64_t abi_layout_hash() noexcept {
    std::uint64_t h = core::fnv1a64("jage-abi");
#define JAGE_ABI_HASH_FN(ret, name, params, doc) \
    h = core::hash_combine(h, abi_text_hash(#ret)); h = core::hash_combine(h, abi_text_hash(#name)); h = core::hash_combine(h, abi_text_hash(#params));
    JAGE_ABI_FUNCTIONS(JAGE_ABI_HASH_FN)
#undef JAGE_ABI_HASH_FN
#define JAGE_ABI_HASH_FIELD(type, name) #type " " #name ";"
#define JAGE_ABI_HASH_STRUCT(Name, LIST) \
    h = core::hash_combine(h, abi_text_hash(#Name)); h = core::hash_combine(h, abi_text_hash(LIST(JAGE_ABI_HASH_FIELD)));
    JAGE_ABI_STRUCTS(JAGE_ABI_HASH_STRUCT)
#undef JAGE_ABI_HASH_STRUCT
#undef JAGE_ABI_HASH_FIELD
    return h;
}

inline constexpr std::uint64_t kAbiLayout = abi_layout_hash();

// The bytes a gameplay module carries in its data, found by scanning the file without loading it (manual 45, "Gameplay modules in a package").
inline constexpr char kAbiLayoutMarkerHead[] = "JAGE-ABI-LAYOUT:";
struct AbiLayoutMarker {
    char text[33];  // the head, the layout as 16 lower-case hex digits, NUL
};
constexpr AbiLayoutMarker abi_layout_marker(std::uint64_t layout = kAbiLayout) noexcept {
    AbiLayoutMarker m{};
    for (std::size_t i = 0; i < 16; ++i) m.text[i] = kAbiLayoutMarkerHead[i];
    for (std::size_t i = 0; i < 16; ++i) {
        const auto digit = static_cast<unsigned>((layout >> (60 - 4 * i)) & 0xFu);
        m.text[16 + i] = static_cast<char>(digit < 10 ? '0' + digit : 'a' + (digit - 10));
    }
    m.text[32] = '\0';
    return m;
}

// The first `rows` rows of the table: a shipped table's prefix hash never changes, an insertion anywhere in it does.
constexpr std::uint64_t abi_prefix_hash(std::size_t rows) noexcept {
    std::uint64_t h = core::fnv1a64("jage-abi-prefix");
    std::size_t at = 0;
#define JAGE_ABI_PREFIX_FN(ret, name, params, doc) \
    if (at++ < rows) { h = core::hash_combine(h, abi_text_hash(#ret)); h = core::hash_combine(h, abi_text_hash(#name)); h = core::hash_combine(h, abi_text_hash(#params)); }
    JAGE_ABI_FUNCTIONS(JAGE_ABI_PREFIX_FN)
#undef JAGE_ABI_PREFIX_FN
    return at < rows ? 0 : h;
}

}  // namespace jage::scripting
