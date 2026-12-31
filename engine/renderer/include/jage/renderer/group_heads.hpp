#pragma once

#include <bit>
#include <set>

#include "jage/core/hash.hpp"

#include "jage/assets/model_material.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/gpu.hpp"
#include "jage/renderer/load_set.hpp"

namespace jage::renderer {

struct GroupHeads {
    using Id = std::uint64_t;
    using Alpha = assets::MaterialData::Alpha;
    std::map<Id, assets::MeshHead> chosen;
    std::map<std::string, std::uint64_t> omitted;
    std::map<Id, unsigned> measured;
    std::map<Id, Alpha> materials;
    std::set<std::vector<Id>> checked;

    static assets::HeadPolicy policy(assets::Database& db, Id id) {
        const auto owner = db.find_subasset_owner(assets::AssetId{id});
        const auto manifest = db.manifest_snapshot();
        const auto* entry = manifest->find(owner ? owner->id : assets::AssetId{id});
        return entry ? assets::head_policy(entry->settings) : assets::HeadPolicy::Auto;
    }

    Alpha material(assets::Database& db, Id id) {
        if (!id) return Alpha::Opaque;
        if (auto it = materials.find(id); it != materials.end()) return it->second;
        std::string text, error;
        if (const auto file = db.find(assets::AssetId{id})) {
            core::json::Value value;
            core::json::ParseError why;
            MaterialAsset asset;
            if (platform::read_text(db.checked_file(file->path), text) && core::json::parse(text, value, why) && asset.from_json(value, error))
                return materials[id] = asset.transparent() ? Alpha::Blend : asset.surface.alpha_clip || asset.particle.alpha_clip ? Alpha::Mask : Alpha::Opaque;
        } else {
            assets::ModelMaterial model;
            if (assets::load_model_material(db, assets::AssetId{id}, model, error)) return materials[id] = model.material.alpha;
        }
        return materials[id] = Alpha::Mask;
    }

    static bool rigid(const assets::MeshPrimitive& p) { return p.joints.empty() && p.shapes.empty(); }

    static void append(assets::MeshPrimitive& all, const assets::MeshPrimitive& part, const scene::Mat4& matrix) {
        const auto first = static_cast<std::uint32_t>(all.positions.size());
        for (const auto& position : part.positions) {
            const auto v = matrix.transform_point({position.x, position.y, position.z});
            all.positions.push_back({v.x, v.y, v.z});
        }
        for (auto index : part.indices) all.indices.push_back(first + index);
    }

    std::string_view consider(assets::Database& db, const LoadGroup& group) {
        if (!group.complete()) return "unpaired";
        std::vector<Id> signature, fine;
        for (const auto& [level, parts] : group.levels) {
            signature.push_back(0);
            for (const auto& part : parts) {
                signature.push_back(part.mesh);
                signature.push_back(part.material);
                signature.push_back(core::fnv1a64(part.label));
                for (const auto v : part.local.m) signature.push_back(std::bit_cast<std::uint32_t>(v));
                if (level + 1 != group.count) fine.push_back(part.mesh);
            }
        }
        if (!checked.insert(signature).second) return {};
        std::map<Id, assets::MeshHead> selected;
        assets::MeshPrimitive full, last;
        bool forced = false;
        for (const auto& [level, parts] : group.levels) for (const auto& part : parts) {
            const bool coarse = level + 1 == group.count;
            const auto mode = policy(db, part.mesh);
            if (mode == assets::HeadPolicy::Never) return "disabled";
            forced |= mode == assets::HeadPolicy::Always;
            if (!coarse && level != 0) continue;
            std::vector<assets::MeshPrimitive> primitives;
            core::Sha256 hash;
            std::string error;
            if (!assets::load_model_primitives(db, assets::AssetId{part.mesh}, primitives, hash, error) || primitives.empty()) return "unpaired";
            auto& target = coarse ? last : full;
            for (auto& primitive : primitives) {
                if (!rigid(primitive)) return "deformed";
                const auto reason = assets::head_exclusion(primitive, material(db, part.material), mode, part.label);
                if (!reason.empty()) return reason;
                append(target, primitive, part.local);
            }
            if (!coarse || selected.contains(part.mesh)) continue;
            auto& item = selected[part.mesh];
            item.source = hash;
            item.covers = fine;
            for (auto& primitive : primitives) item.parts.push_back(assets::full_level(std::move(primitive)));
        }
        const unsigned area = assets::silhouette_percent(full, last);
        if (!forced && area < assets::kMinSilhouettePercent) return "shape";
        for (auto& [mesh, item] : selected) {
            if (forced) measured[mesh] = area;
            if (auto it = chosen.find(mesh); it != chosen.end()) {
                auto& ids = it->second.covers;
                for (const auto id : fine) if (std::ranges::find(ids, id) == ids.end()) ids.push_back(id);
            } else chosen.emplace(mesh, std::move(item));
        }
        return {};
    }

    void select(assets::Database& db, const LoadGroups& groups) {
        for (const auto& pair : groups.groups) {
            const auto why = consider(db, pair.second);
            if (!why.empty()) ++omitted[std::string(why)];
        }
    }

    void automatic(Id id, const core::Sha256& hash, std::vector<assets::MeshBlob> parts) {
        unsigned area = 100;
        for (const auto& blob : parts) {
            if (blob.lods.size() < 2 || !rigid(blob.lods.front().mesh)) { ++omitted["no_level"]; return; }
            area = std::min(area, assets::silhouette_percent(blob.lods.front().mesh, blob.lods.back().mesh));
        }
        if (!parts.empty()) {
            measured[id] = area;
            chosen[id] = {hash, {}, std::move(parts), true};
        }
    }
};

}  // namespace jage::renderer
