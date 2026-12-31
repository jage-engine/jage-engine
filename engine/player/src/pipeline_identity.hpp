#pragma once
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/core/sha256.hpp"
#include "jage/platform/file.hpp"

namespace jage::player::detail {

inline void list_key_part(core::Sha256Stream& key, std::string_view text) {
    key.update(std::to_string(text.size()));
    key.update(":");
    key.update(text);
}

// The signed table covers the content hashes of all entries, including the built pipeline list.
inline std::string shader_pack_key(const core::json::Value& manifest, std::string_view pack) {
    const auto* packs = manifest.find("packs");
    if (packs == nullptr || packs->type() != core::json::Type::Array) return {};
    core::Sha256Stream key;
    list_key_part(key, pack);
    bool found = false;
    for (const auto& entry : packs->as_array()) {
        const auto* name = entry.find("name");
        if (name == nullptr || name->as_string() != pack) continue;
        const auto* table = entry.find("table");
        if (table == nullptr || table->as_string().empty()) return {};
        list_key_part(key, table->as_string());
        found = true;
    }
    return found ? key.finish().hex() : std::string();
}

inline bool add_shader_directory(core::Sha256Stream& key, std::string_view dir, std::size_t depth = 0) {
    std::vector<platform::FileInfo> files;
    if (depth > 64 || !platform::list_directory(dir, files)) return false;
    key.update("{");
    for (const auto& file : files) {
        if (file.link) return false;
        list_key_part(key, file.name);
        const auto path = platform::join(dir, file.name);
        if (file.directory) {
            if (!add_shader_directory(key, path, depth + 1)) return false;
        } else {
            std::string bytes;
            if (!platform::read_text(path, bytes)) return false;
            list_key_part(key, bytes);
        }
    }
    key.update("}");
    return true;
}

inline std::string shader_library_key(std::string_view library, std::string_view extra, std::string_view engine, std::string_view compiler, std::string_view dependencies = {}) {
    core::Sha256Stream key;
    list_key_part(key, engine);
    list_key_part(key, compiler);
    if (library.empty() || !add_shader_directory(key, library)) return {};
    if (!extra.empty() && !add_shader_directory(key, extra)) return {};
    if (!dependencies.empty() && !add_shader_directory(key, dependencies)) return {};
    return key.finish().hex();
}

}  // namespace jage::player::detail
