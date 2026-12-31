#pragma once
#include <map>
#include <string>
#include <vector>

#include "jage/assets/model.hpp"
#include "jage/core/diagnostics.hpp"

namespace jage::assets {

class ShapeNames {
public:
    std::string add(std::string name) {
        if (name.empty()) name = "Target" + std::to_string(next_.size());
        auto [it, fresh] = next_.try_emplace(name, 2);
        if (fresh) return name;
        std::string unique;
        do {
            unique = name + "_" + std::to_string(it->second++);
        } while (!next_.try_emplace(unique, 2).second);
        core::emit(core::Severity::Warning, "assets", "duplicate shape " + name + " imported as " + unique);
        return unique;
    }

private:
    std::map<std::string, std::size_t> next_;
};

// A shape that moves vertices and leaves their normals is lit as the rest pose.
inline void warn_unlit_shapes(const std::string& mesh, const std::vector<ShapeFrame>& shapes) {
    std::string names;
    for (const ShapeFrame& s : shapes) {
        bool moves = false, turns = false;
        for (const ShapeDelta& d : s.deltas) {
            moves |= d.position.x != 0 || d.position.y != 0 || d.position.z != 0;
            turns |= d.normal.x != 0 || d.normal.y != 0 || d.normal.z != 0;
        }
        if (moves && !turns) names += (names.empty() ? "" : ", ") + s.name;
    }
    if (!names.empty()) core::emit(core::Severity::Warning, "assets", "mesh " + mesh + ": shapes without normals, lit as at rest: " + names);
}

}  // namespace jage::assets
