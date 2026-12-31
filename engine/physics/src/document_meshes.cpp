// Collider meshes of a scene document from a project's asset database (manual 35, "Shapes").
#include "jage/physics/document_meshes.hpp"
#include "mesh_reads.hpp"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <optional>
#include <utility>

#include "jage/assets/assets.hpp"
#include "jage/assets/mesh.hpp"
#include "jage/assets/model_reads.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/core/json.hpp"
#include "jage/core/version.hpp"
#include "jage/physics/physics.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/project.hpp"

namespace jage::physics {
namespace {

// The mesh assets of a document's Convex and Mesh colliders that are not in `bound`, each once: id and the document's text of it.
std::vector<std::pair<std::uint64_t, std::string>> unbound_meshes(const scene::Document& document, const std::set<std::uint64_t>& bound) {
    std::vector<std::pair<std::uint64_t, std::string>> out;
    for (const scene::LocalId id : document.all()) {
        const scene::Entity* e = document.find(id);
        if (e == nullptr) continue;
        const auto it = e->components.find("Collider");
        if (it == e->components.end()) continue;
        const core::json::Value* shape = it->second.find("shape");
        const core::json::Value* mesh = it->second.find("mesh");
        if (shape == nullptr || shape->type() != core::json::Type::String || (shape->as_string() != "Mesh" && shape->as_string() != "Convex")) continue;
        if (mesh == nullptr || mesh->type() != core::json::Type::String || mesh->as_string().empty()) continue;
        const std::uint64_t asset = std::strtoull(mesh->as_string().c_str(), nullptr, 16);
        if (asset == 0 || bound.contains(asset) || std::ranges::any_of(out, [&](const auto& m) { return m.first == asset; })) continue;
        out.emplace_back(asset, mesh->as_string());
    }
    return out;
}

std::atomic<bool> g_hold_reads{false};
}  // namespace

std::vector<ColliderMesh> collider_meshes_to_read(assets::Database& db, const scene::Document& document, const std::set<std::uint64_t>& bound) {
    db.ensure_indexed();
    const auto manifest = db.manifest_snapshot();
    // references saved against a sub-asset name a re-import changed bind through its alias, said once per document (manual 10)
    if (manifest->has_aliases()) {
        std::vector<assets::AssetId> aliased;
        for (const scene::LocalId id : document.all()) if (const scene::Entity* e = document.find(id)) {
            for (const auto& [type, value] : e->components) manifest->collect_aliased(value, aliased);
            if (e->prefab) for (const scene::Override& o : e->prefab->overrides) manifest->collect_aliased(o.value, aliased);
        }
        (void)assets::warn_aliased_references(*manifest, document.directory().empty() ? document.name() : document.directory(), aliased);
    }
    std::vector<ColliderMesh> out;
    for (auto& [asset, text] : unbound_meshes(document, bound)) {
        ColliderMesh m;
        m.asset = asset;
        m.text = std::move(text);
        out.push_back(std::move(m));
    }
    return out;
}

void hold_collider_reads(bool on) noexcept { g_hold_reads.store(on, std::memory_order_release); }

namespace {
void read_meshes(assets::Database& db, std::string_view document_name, std::vector<ColliderMesh>& meshes, MeshOwner owner,
                 const std::shared_ptr<assets::Database>& lifetime = {}) {
    while (!core::on_frame_thread() && g_hold_reads.load(std::memory_order_acquire)) platform::sleep_ns(1'000'000);
    std::optional<core::LoadWait> held;
    const bool frame = core::on_frame_thread();
    const assets::KeepModels keep;
    for (ColliderMesh& m : meshes) {
        if (m.read) continue;
        std::vector<assets::MeshPrimitive> prims;
        core::Sha256 hash;
        m.error.clear();
        if (frame && !db.derivations().read_only()) {
            if (detail::reading_mesh(m.asset)) { m.error = assets::kMeshNotImported; continue; }
            auto request = std::make_shared<detail::MeshRead>(m.asset);
            assets::detail::ImportWait wait;
            wait.lifetime = lifetime;
            wait.resume = [&db, request, name = std::string(document_name), owner](bool ok) {
                if (!ok) { request->failed = true; return; }
                const auto id = request->asset;
                std::vector<ColliderMesh> ready(1);
                ready.front().asset = id;
                read_meshes(db, name, ready, owner);
                const auto& mesh = ready.front();
                if (mesh.read) bind_mesh(id, mesh.positions, mesh.indices, owner);
                else {
                    request->failed = true;
                    core::emit(core::Severity::Warning, "physics", name + ": " + mesh.error);
                }
            };
            const assets::detail::ImportWait::Watch watch(wait);
            assets::AssetRecord record;
            std::string part;
            if (!db.ensure_imported(db.resolve_id(assets::AssetId{m.asset}), record, &part,
                                    assets::AssetRequester::component_field(document_name, {}, "Collider", "mesh"))) {
                if (wait.requested()) {
                    request->pending();
                    m.error = assets::kMeshNotImported;
                } else m.error = record.error.empty() ? "mesh asset missing" : record.error;
                continue;
            }
            if (!held) held.emplace("the collider meshes of " + std::string(document_name));
            if (!assets::load_model_primitives(record, part, prims, hash, m.error)) continue;
        } else {
            if (frame && !held) held.emplace("the collider meshes of " + std::string(document_name));
            if (!assets::load_model_primitives(db, assets::AssetId{m.asset}, prims, hash, m.error, assets::AssetRequester::component_field(document_name, {}, "Collider", "mesh"))) continue;
        }
        m.positions.clear();
        m.indices.clear();
        for (const assets::MeshPrimitive& p : prims) {
            const auto base = static_cast<std::uint32_t>(m.positions.size());
            for (const auto& v : p.positions) m.positions.push_back({v.x, v.y, v.z});
            for (const std::uint32_t i : p.indices) m.indices.push_back(base + i);
        }
        m.read = true;
    }
}

}  // namespace

void read_collider_meshes(assets::Database& db, std::string_view document_name, std::vector<ColliderMesh>& meshes) {
    read_meshes(db, document_name, meshes, MeshOwner::Caller);
}

bool bind_collider_meshes(std::vector<ColliderMesh>& meshes, std::set<std::uint64_t>& bound, std::vector<std::string>& issues, MeshOwner owner) {
    bool ok = true;
    for (const ColliderMesh& m : meshes) {
        if (!m.read && m.error == assets::kMeshNotImported) { ok = false; continue; }
        if (!m.read) { issues.push_back("collider mesh " + m.text + ": " + m.error); ok = false; continue; }
        bind_mesh(m.asset, m.positions, m.indices, owner);
        bound.insert(m.asset);
    }
    return ok;
}

bool bind_document_meshes(assets::Database& db, const scene::Document& document, std::set<std::uint64_t>& bound, std::vector<std::string>& issues, MeshOwner owner) {
    std::vector<ColliderMesh> meshes = collider_meshes_to_read(db, document, bound);
    read_meshes(db, document.name(), meshes, owner);
    return bind_collider_meshes(meshes, bound, issues, owner);
}

namespace {
bool read_project_meshes(const scene::Project& project, const scene::Document& document, const std::set<std::uint64_t>& bound,
                         std::vector<ColliderMesh>& meshes, MeshOwner owner) {
    if (unbound_meshes(document, bound).empty()) return true;
    if (core::on_frame_thread() && platform::read_only_root(project.folder()).empty()) {
        auto db = std::make_shared<assets::Database>(project.resolved_root());
        if (!db->open()) return false;
        meshes = collider_meshes_to_read(*db, document, bound);
        read_meshes(*db, document.name(), meshes, owner, db);
    } else {
        assets::Database db(project.resolved_root());
        if (!db.open()) return false;
        meshes = collider_meshes_to_read(db, document, bound);
        read_meshes(db, document.name(), meshes, owner);
    }
    return true;
}
}  // namespace

bool read_document_meshes(const scene::Project& project, const scene::Document& document, const std::set<std::uint64_t>& bound, std::vector<ColliderMesh>& out) {
    if (!read_project_meshes(project, document, bound, out, MeshOwner::Caller)) return false;
    return std::ranges::none_of(out, [](const ColliderMesh& m) { return !m.read && m.error == assets::kMeshNotImported; });
}

bool bind_document_meshes(const scene::Project& project, const scene::Document& document, std::set<std::uint64_t>& bound, std::vector<std::string>& issues, MeshOwner owner) {
    std::vector<ColliderMesh> meshes;
    if (!read_project_meshes(project, document, bound, meshes, owner)) { issues.push_back("collider meshes: the asset database did not open"); return false; }
    return bind_collider_meshes(meshes, bound, issues, owner);
}

namespace {

constexpr char kDigestMagic[8] = {'J', 'A', 'G', 'E', 'M', 'D', 'I', 'G'};

// What the digests of cache/collider-meshes.digests follow: the engine, the manifest and the index an import writes, by size and time. Zero
// without an index.
core::Sha256 digest_stamp(const scene::Project& project) {
    std::string index, manifest, error;
    platform::FileInfo files[2];
    if (!project.cache_file("index.json", index, error) || !platform::stat(index, files[0])) return {};
    if (!project.below(project.folder(), "assets.manifest.json", manifest, error) || !platform::stat(manifest, files[1])) return {};
    std::string text(core::version_string());
    for (const platform::FileInfo& f : files) text += " " + std::to_string(f.size) + " " + std::to_string(f.modified_ns);
    return core::sha256(text);
}

std::map<std::uint64_t, core::Sha256> read_digests(const std::string& path, const core::Sha256& stamp) {
    std::map<std::uint64_t, core::Sha256> out;
    std::vector<std::uint8_t> b;
    if (!platform::read_file(path, b) || b.size() < 40 || (b.size() - 40) % 40 != 0 || std::memcmp(b.data(), kDigestMagic, 8) != 0 || std::memcmp(b.data() + 8, stamp.bytes.data(), 32) != 0) return out;
    for (std::size_t at = 40; at < b.size(); at += 40) {
        std::uint64_t id = 0;
        core::Sha256 digest;
        std::memcpy(&id, b.data() + at, 8);
        std::memcpy(digest.bytes.data(), b.data() + at + 8, 32);
        out.emplace(id, digest);
    }
    return out;
}

void write_digests(const std::string& path, const core::Sha256& stamp, const std::map<std::uint64_t, core::Sha256>& digests) {
    std::vector<std::uint8_t> b(40 + digests.size() * 40);
    std::memcpy(b.data(), kDigestMagic, 8);
    std::memcpy(b.data() + 8, stamp.bytes.data(), 32);
    std::size_t at = 40;
    for (const auto& [id, digest] : digests) { std::memcpy(b.data() + at, &id, 8); std::memcpy(b.data() + at + 8, digest.bytes.data(), 32); at += 40; }
    (void)platform::write_file(path, b);  // a cache: the next call computes what it does not find
}

}  // namespace

void mesh_asset_digests(const scene::Project& project, std::span<const std::uint64_t> meshes, std::vector<core::Sha256>& out) {
    out.assign(meshes.size(), core::Sha256{});
    if (meshes.empty()) return;
    std::string path, error;
    const core::Sha256 stamp = digest_stamp(project);
    const bool stamped = !(stamp == core::Sha256{}) && project.cache_file("collider-meshes.digests", path, error);
    std::map<std::uint64_t, core::Sha256> known;
    if (stamped) known = read_digests(path, stamp);
    std::vector<std::size_t> missing;
    for (std::size_t i = 0; i < meshes.size(); ++i) {
        if (const auto it = known.find(meshes[i]); it != known.end()) out[i] = it->second;
        else missing.push_back(i);
    }
    if (missing.empty()) return;
    assets::Database db(project.resolved_root());
    if (!db.open()) return;
    db.ensure_indexed();
    for (const std::size_t i : missing) {
        assets::AssetRecord rec;
        std::string name;
        if (!db.ensure_imported(db.resolve_id(assets::AssetId{meshes[i]}), rec, &name)) continue;
        core::Sha256Stream h;
        h.update(std::span<const std::uint8_t>(rec.content_hash.bytes));
        h.update(name + "\n" + rec.import_settings + "\n" + std::to_string(rec.importer_version) + "." + std::to_string(rec.key_version));
        out[i] = h.finish();
        known[meshes[i]] = out[i];
    }
    // an import here that moved the index leaves the stamp behind: the next call computes again
    if (stamped) write_digests(path, stamp, known);
}

}  // namespace jage::physics
