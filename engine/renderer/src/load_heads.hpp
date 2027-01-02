#pragma once
// source: own, manual 15 "Streamed chunk assets"

#include <mutex>
#include <utility>
#include "jage/renderer/group_heads.hpp"
#include "jage/renderer/streamed_assets.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/transform.hpp"

namespace jage::renderer {

inline LoadGroups load_groups(const scene::Document& doc) {
    LoadGroups groups;
    for (const auto id : doc.all()) if (const auto* row = doc.find(id)) {
        const auto get = [&](const char* key) {
            const auto it = row->components.find(key);
            return it == row->components.end() ? nullptr : &it->second;
        };
        groups.add(id.str(), row->name, get("Transform"), get("Camera"), get("LodGroup"), get("LodMember"), get("MeshRenderer"));
        if (get("MeshRenderer") && !get("LodMember") && !groups.independent.empty())
            groups.independent.back().local = scene::document_world_matrix(doc, id);
        if (get("Camera") && groups.eye == id.str()) {
            const auto eye = scene::document_world_matrix(doc, id);
            groups.view.x = static_cast<double>(eye.m[12]); groups.view.y = static_cast<double>(eye.m[13]); groups.view.z = static_cast<double>(eye.m[14]);
        }
        if (const auto* group = get("LodGroup")) {
            const auto matrix = scene::document_world_matrix(doc, id);
            auto& shape = groups.groups[id.str()];
            const auto* point = group->find("reference_point");
            const auto coord = [&](std::size_t axis) {
                return point && point->as_array().size() == 3 ? static_cast<float>(point->as_array()[axis].as_double()) : 0.f;
            };
            const auto center = matrix.transform_point({coord(0), coord(1), coord(2)});
            shape.x = static_cast<double>(center.x); shape.y = static_cast<double>(center.y); shape.z = static_cast<double>(center.z);
            const auto length = [&](int i) { return static_cast<double>(std::hypot(matrix.m[i], matrix.m[i + 1], matrix.m[i + 2])); };
            shape.diameter *= std::max({length(0), length(4), length(8)});
        }
    }
    return groups;
}

struct HeadRequest {
    std::vector<std::uint64_t> ids;
    std::shared_ptr<const LoadGroups> groups;
    std::weak_ptr<StreamedAssets::SceneBind> scene{};
};

// One thread reads them, any takes them.
class HeadReads {
    mutable std::mutex mutex_;
    assets::ModelHead meshes_;
    std::uint64_t generation_ = 0;

    void put(assets::ModelHead& found) { const std::lock_guard lock(mutex_); meshes_.merge(found); }

public:
    void read(assets::Database& db, std::uint64_t generation, const std::vector<HeadRequest>& sets) {
        {
            const std::lock_guard lock(mutex_);
            if (generation_ != generation) { meshes_.clear(); generation_ = generation; }
        }
        if (sets.empty()) return;
        assets::ModelHead found;
        std::map<std::shared_ptr<const platform::MountedTree>, std::map<std::string, std::set<std::uint64_t>>> batches;
        GroupHeads chosen;
        std::set<std::uint64_t> loose;
        for (const auto& set : sets) {
            bool local = false;
            for (const auto id : set.ids) {
                if (contains(id)) continue;
                auto record = db.find(assets::AssetId{id});
                if (!record) record = db.find_subasset_owner(assets::AssetId{id});
                if (!record || record->kind != assets::Kind::Model || record->intermediate_files.empty()) continue;
                const auto hit = platform::detail::mounted(platform::join(record->intermediate_dir, record->intermediate_files.front()));
                if (hit) batches[hit.tree][hit.relative].insert(id);
                else { local = true; loose.insert(id); }
            }
            if (local && set.groups) chosen.select(db, *set.groups);
        }
        for (const auto& [tree, paths] : batches) {
            std::vector<platform::MountedTree::Head> requests;
            for (const auto& pair : paths) requests.push_back({pair.first, {}});
            tree->read_heads(requests);
            for (const auto& request : requests) {
                assets::ModelHead model;
                if (!assets::read_head(request.bytes, model)) continue;
                for (const auto id : paths.at(request.path)) if (auto part = model.extract(id); !part.empty()) found.insert(std::move(part));
            }
        }
        for (const auto id : loose) {
            if (!chosen.chosen.contains(id) && GroupHeads::policy(db, id) == assets::HeadPolicy::Always) {
                std::vector<assets::MeshPrimitive> primitives;
                core::Sha256 hash;
                std::string error;
                if (!assets::load_model_primitives(db, assets::AssetId{id}, primitives, hash, error) ||
                    !assets::meshes_derived(db.derivations(), hash, primitives, {})) continue;
                std::vector<assets::MeshBlob> parts;
                for (const auto& prim : primitives) {
                    assets::MeshBlob blob;
                    if (!assets::derive_mesh(db.derivations(), prim, hash, {}, blob, error)) { parts.clear(); break; }
                    parts.push_back(std::move(blob));
                }
                chosen.automatic(id, hash, std::move(parts));
            }
            if (auto part = chosen.chosen.extract(id); !part.empty()) found.insert(std::move(part));
        }
        put(found);
    }

    static LoadedMesh load_mesh(const MeshStore& store, std::string_view key, LoadUploads::Batch& batch,
                                std::span<const MeshStore::PreparedLod> levels, LoadUploads::Wait wait) {
        return store.load_named(key, batch, levels, wait);
    }

    [[nodiscard]] LoadSet plan(const LoadGroups& groups) const { const std::lock_guard lock(mutex_); return groups.plan(&meshes_); }

    [[nodiscard]] bool contains(std::uint64_t id) const { const std::lock_guard lock(mutex_); return meshes_.contains(id); }

    // For an asset read from the index of `generation`: a head from before or after it is none of its.
    bool take(std::uint64_t id, std::uint64_t generation, assets::MeshHead& head) {
        const std::lock_guard lock(mutex_);
        if (generation != generation_) return false;
        auto part = meshes_.extract(id);
        if (part.empty()) return false;
        head = std::move(part.mapped());
        return true;
    }

    static bool texture(const std::string& path, assets::TextureHead& head, assets::TextureBlob& tail) {
        const auto hit = platform::detail::mounted(path);
        if (!hit) return false;
        platform::MountedTree::Head request{hit.relative, {}};
        hit.tree->read_heads({&request, 1});
        if (!assets::read_texture_head(request.bytes, head, tail)) return false;
        mounted_source(head, path, hit);
        return true;
    }

    static void mounted_source(assets::TextureHead& head, const std::string& path, const platform::detail::MountHit& hit) {
        head.file = path;
        head.read = [path, tree = std::weak_ptr(hit.tree)](std::uint64_t at, std::size_t count, auto& bytes, auto& error) {
            const auto now = platform::detail::mounted(path);
            if (!now || now.tree != tree.lock()) { error = "texture mount changed"; return false; }
            return now.tree->read_range(now.relative, at, count, bytes, error);
        };
    }

    static bool file_source(assets::TextureHead& head, const std::shared_ptr<assets::Database>& db, const core::Sha256& key) {
        if (!db) return false;
        const auto path = db->derivations().path_of(key);
        if (const auto hit = platform::detail::mounted(path)) {
            mounted_source(head, path, hit);
            return true;
        }
        if (!db->derivations().has(key)) return false;
        head.file = path;
        head.read = [source = std::weak_ptr(db), key](std::uint64_t at, std::size_t count, auto& bytes, auto& error) {
            const auto held = source.lock();
            if (held && held->derivations().read_range(key, at, count, bytes)) return true;
            error = "texture cache entry missing";
            return false;
        };
        return true;
    }

    static std::shared_ptr<const assets::TextureHead> whole_source(const assets::TextureBlob& chain,
                                                                   const std::shared_ptr<assets::Database>& db, const core::Sha256& key) {
        if (chain.mips.size() < 2 || chain.faces != 1) return {};
        auto source = std::make_shared<assets::TextureHead>();
        if (!file_source(*source, db, key)) return {};
        source->header_bytes = chain.header_bytes;
        source->width = chain.width;
        source->height = chain.height;
        source->format = chain.format;
        source->srgb = chain.srgb;
        for (const auto& mip : chain.mips) source->sizes.push_back(mip.bytes.size());
        return source;
    }

    static void local_texture(assets::TextureHead& head, assets::TextureBlob& chain,
                              const std::shared_ptr<assets::Database>& db = {}, const core::Sha256& key = {}) {
        if (!head.sizes.empty()) return;
        assets::TextureBlob tail;
        if (!assets::read_texture_head(assets::texture_head(chain), head, tail)) return;
        if (!file_source(head, db, key)) head.local = std::move(chain.mips);
        chain = std::move(tail);
    }
};

inline std::string mesh_source(assets::Database& db, std::uint64_t mesh) {
    const auto id = db.resolve_id(assets::AssetId{mesh});
    auto file = db.find(id);
    if (!file) file = db.find_subasset_owner(id);
    if (!file) return {};
    for (const auto& sub : file->subassets)
        if (sub.name.starts_with("mesh:") && (sub.id.value == id.value || file->id.value == id.value)) return file->path + " (" + sub.name + ")";
    return file->path;
}

inline std::vector<MeshStore::PreparedLod> missing_levels(const assets::MeshBlob& blob, bool reverse, std::string_view source = {}) {
    auto lods = MeshStore::prepare(blob, reverse ? 0 : 1, source);
    if (reverse && !lods.empty()) lods.pop_back();
    return lods;
}

}  // namespace jage::renderer
