#pragma once
// Internal to engine/ecs: the fields of a value that hold a text by its hash, whose texts a file carries beside the rows.
#include <cstdint>
#include <cstring>
#include <set>

#include "jage/schema/schema.hpp"

namespace jage::ecs::detail {

inline constexpr unsigned kMaxTextDepth = 32;  // nesting of struct fields and buffer elements looked into

// A value whose 64 bits are an interned text: a StringId or a localisation term key.
[[nodiscard]] inline bool holds_text(schema::Kind k) noexcept { return k == schema::Kind::StringId || k == schema::Kind::LocalizedString || k == schema::Kind::LocalizedAsset; }

// Calls `visit` with the hash of every text one field of a value holds, `fp` at the field; none for an empty one.
template <typename Visit> void visit_texts(const schema::Field& f, const std::uint8_t* fp, const Visit& visit, unsigned depth = 0) {
    if (depth > kMaxTextDepth) return;
    const bool buffer = f.kind == schema::Kind::Buffer;
    const schema::Kind kind = buffer ? f.element : f.kind;
    const schema::Type* nested = kind == schema::Kind::Struct ? schema::find_type(f.type) : nullptr;
    if (!holds_text(kind) && nested == nullptr) return;
    const std::size_t n = buffer ? f.buffer_size(fp) : f.count, step = buffer ? f.element_size : f.size;
    const auto* data = buffer ? static_cast<const std::uint8_t*>(f.buffer_data(const_cast<std::uint8_t*>(fp))) : fp;
    for (std::size_t i = 0; i < n; ++i) {
        if (nested != nullptr) {
            for (const schema::Field& inner : nested->fields) visit_texts(inner, data + i * step + inner.offset, visit, depth + 1);
            continue;
        }
        schema::StringId id;
        std::memcpy(&id, data + i * step, sizeof id);
        if (!id.empty()) visit(id.hash);
    }
}

// The StringId and term key values of a value; their texts go into the snapshot and the bake.
inline void collect_strings(const schema::Type& t, const std::uint8_t* p, std::set<std::uint64_t>& out, unsigned depth = 0) {
    for (const schema::Field& f : t.fields) visit_texts(f, p + f.offset, [&out](std::uint64_t hash) { out.insert(hash); }, depth);
}

[[nodiscard]] inline bool has_strings(const schema::Type& t, unsigned depth = 0) {
    if (depth > kMaxTextDepth) return false;
    for (const schema::Field& f : t.fields) {
        if (holds_text(f.kind) || (f.kind == schema::Kind::Buffer && holds_text(f.element))) return true;
        if (f.kind == schema::Kind::Struct || (f.kind == schema::Kind::Buffer && f.element == schema::Kind::Struct))
            if (const schema::Type* nested = schema::find_type(f.type); nested != nullptr && has_strings(*nested, depth + 1)) return true;
    }
    return false;
}

}  // namespace jage::ecs::detail
