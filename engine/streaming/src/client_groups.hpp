#pragma once

#include <algorithm>
#include <cmath>
#include <cstdlib>

#include "jage/scene/transform.hpp"
#include "jage/streaming/client_package.hpp"

namespace jage::streaming::detail {

inline std::vector<ClientMember> client_members(const scene::Document& doc) {
    std::vector<ClientMember> members;
    for (const auto id : doc.all()) {
        const auto* row = doc.find(id);
        if (!row) continue;
        const auto& c = row->components;
        if (!c.contains("LodMember") || !c.contains("MeshRenderer")) continue;
        const auto& member = c.at("LodMember");
        const auto* ref = member.find("group");
        if (!ref) continue;
        const auto group = scene::LocalId::parse(ref->as_string());
        const auto* owner = group.valid() ? doc.find(group) : nullptr;
        if (!owner || !owner->components.contains("LodGroup")) continue;
        const auto& shape = owner->components.at("LodGroup");
        const auto* levels = shape.find("levels");
        if (!levels || levels->as_array().size() < 2) continue;
        const auto* level = member.find("level");
        const auto asset = [&](const char* field) {
            const auto* key = c.at("MeshRenderer").find(field);
            return key ? std::strtoull(key->as_string().c_str(), nullptr, 16) : 0ULL;
        };
        ClientMember part{};
        part.mesh = asset("mesh");
        part.material = asset("material");
        part.group = group.value;
        part.level = level ? static_cast<std::uint32_t>(level->as_int()) : 0;
        part.levels = static_cast<std::uint32_t>(levels->as_array().size());
        if (!part.mesh || part.level >= part.levels) continue;
        const auto matrix = scene::document_world_matrix(doc, group);
        const auto* point = shape.find("reference_point");
        const auto coord = [&](std::size_t axis) {
            return point && point->as_array().size() == 3 ? static_cast<float>(point->as_array()[axis].as_double()) : 0.f;
        };
        const auto center = matrix.transform_point({coord(0), coord(1), coord(2)});
        part.x = center.x; part.y = center.y; part.z = center.z;
        const auto* size = shape.find("size");
        const auto length = [&](int i) { return std::sqrt(matrix.m[i] * matrix.m[i] + matrix.m[i+1] * matrix.m[i+1] + matrix.m[i+2] * matrix.m[i+2]); };
        part.size = (size ? static_cast<float>(size->as_double()) : 1.f) * std::max({length(0), length(4), length(8)});
        members.push_back(part);
    }
    return members;
}

}  // namespace jage::streaming::detail
