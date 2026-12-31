#pragma once
// Internal to engine/ecs: what a field of a file's type table can be, for the readers of a bake and of a snapshot.
#include <cstdint>
#include <string_view>

#include "jage/schema/schema.hpp"

namespace jage::ecs::detail {

// Whether one value of the kind takes `size` bytes. A struct's size is its type's, a buffer's depends on its inline elements.
[[nodiscard]] inline bool size_fits(schema::Kind kind, std::uint32_t size) noexcept {
    using K = schema::Kind;
    switch (kind) {
        case K::Bool: case K::I8: case K::U8: return size == 1;
        case K::I16: case K::U16: return size == 2;
        case K::I32: case K::U32: case K::F32: return size == 4;
        case K::I64: case K::U64: case K::F64: case K::StringId: case K::EntityRef: case K::AssetRef: case K::Vec2: return size == 8;
        case K::Vec3: return size == 12;
        case K::Vec4: case K::Quat: case K::Color: return size == 16;
        case K::Vec3d: return size == 24;
        case K::Quatd: return size == 32;
        case K::LocalizedString: case K::LocalizedAsset: return size == 8;
        case K::Enum: return size == 1 || size == 2 || size == 4 || size == 8;
        case K::Struct: case K::Buffer: return true;
    }
    return false;
}

// What no declared field has, for a message; empty for a field that can be.
[[nodiscard]] inline std::string_view field_fault(schema::Kind kind, std::uint32_t size, schema::Kind element, std::uint32_t element_size) noexcept {
    const bool buffer = kind == schema::Kind::Buffer;
    if (buffer && element == schema::Kind::Buffer) return "a buffer of buffers";
    if (!size_fits(kind, size) || (buffer && !size_fits(element, element_size))) return "a size that does not fit its kind";
    return {};
}

}  // namespace jage::ecs::detail
