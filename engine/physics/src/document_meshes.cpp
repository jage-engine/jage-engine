// The meshes of a scene document's colliders and CsgBodies from a project's asset database (manual 35, "Shapes").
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
#include "jage/csg/body.hpp"
#include "jage/physics/physics.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/project.hpp"

namespace jage::physics {
namespace {

std::string text_of(const core::json::Value& of, std::string_view field) {
    const core::json::Value* v = of.find(field);
    return v != nullptr && v->type() == core::json::Type::String ? v->as_string() : std::string();
}

// The mesh assets a document's Convex and Mesh colliders and its CsgBodies name and `bound` does not hold, each once for the colliders and
// once for the bodies. A body's bound mesh is read again only off the frame, and not where `content` never changes.
std::vector<ColliderMesh> unbound_meshes(const scene::Document& document, const std::set<std::uint64_t>& bound, bool content) {
    const bool as_bound = content || core::on_frame_thread();
    std::vector<ColliderMesh> out;
    const auto name = [&](const core::json::Value& of, const scene::Entity* body) {
        std::string text = text_of(of, "mesh");
        const std::uint64_t asset = std::strtoull(text.c_str(), nullptr, 16);
        if (asset == 0 || std::ranges::any_of(out, [&](const ColliderMesh& m) { return m.asset == asset && m.body.empty() == (body == nullptr); })) return;
        if (body == nullptr ? bound.contains(asset) && mesh_bound(asset) : ((as_bound || bound.contains(asset)) && csg::mesh_bound(asset)) || (bound.contains(asset) && csg::mesh_refused(asset))) return;
        ColliderMesh& m = out.emplace_back();
        m.asset = asset;
        m.text = std::move(text);
        if (body != nullptr) m.body = std::string(document.name()) + ": CsgBody \"" + body->name + "\"";
    };
    for (const scene::LocalId id : document.all()) {
        const scene::Entity* e = document.find(id);
        if (e == nullptr) continue;
        if (const auto it = e->components.find("Collider"); it != e->components.end()) {
            const std::string shape = text_of(it->second, "shape");
            if (shape == "Mesh" || shape == "Convex") name(it->second, nullptr);
        }
        if (const auto it = e->components.find("CsgBody"); it != e->components.end()) {
            const core::json::Value* source = it->second.find("source");
            if (source != nullptr && text_of(*source, "kind") == "Mesh") name(*source, e);
        }
    }
    return out;
}

// The project's path of a mesh asset with the name of its part, or the id where the project does not list it.
std::string mesh_name(const assets::Database& db, std::uint64_t id) {
    const auto manifest = db.manifest_snapshot();
    const assets::AssetId asset = manifest->resolve(assets::AssetId{id});
    if (const assets::ManifestEntry* e = manifest->find(asset)) return e->path;
    if (const auto [e, part] = manifest->find_part(asset); e != nullptr) return e->path + " (" + part->name + ")";
    return asset.str();
}

constexpr std::string_view kAnyBody = "a CsgBody";  // of bind_body_mesh: the body that asked says its name

void refuse(const ColliderMesh& m, const csg::MeshRead* read = nullptr) {
    const bool any = m.body == kAnyBody;
    std::string why = any ? m.error : std::string();
    const bool first = read != nullptr ? read->refuse(std::move(why)) : csg::refuse_mesh(m.asset, std::move(why));
    if (first && !any) core::emit(core::Severity::Warning, "csg", m.body + " is empty and collides with nothing: " + m.error);
}

// What an import a frame asked for holds until its reader ends.
struct Request {
    explicit Request(const ColliderMesh& m) : collider(m.asset) { if (!m.body.empty()) body.emplace(m.asset); }
    detail::MeshRead collider;
    std::optional<csg::MeshRead> body;
};

// The solid a body starts as from the first primitive of its mesh, which is what a renderer draws and binds.
void make_solid(ColliderMesh& m, const std::vector<assets::MeshPrimitive>& prims, const std::string& name) {
    m.read = csg::Solid::from_primitive(prims.front(), 0, m.solid, m.error);
    if (!m.read) m.error = name + " is no closed solid: " + m.error;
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
    std::vector<ColliderMesh> out = unbound_meshes(document, bound, db.read_only_content());
    // one a caller bound by hand for an id the project does not have stays
    std::erase_if(out, [&](const ColliderMesh& m) {
        const assets::AssetId asset = manifest->resolve(assets::AssetId{m.asset});
        return !m.body.empty() && csg::mesh_bound(m.asset) && manifest->find(asset) == nullptr && manifest->find_part(asset).first == nullptr;
    });
    return out;
}

void hold_collider_reads(bool on) noexcept { g_hold_reads.store(on, std::memory_order_release); }

namespace {
void read_meshes(assets::Database& db, std::string_view document_name, std::vector<ColliderMesh>& meshes, MeshOwner owner,
                 const std::shared_ptr<assets::Database>& lifetime = {}, bool now = false) {
    while (!core::on_frame_thread() && g_hold_reads.load(std::memory_order_acquire)) platform::sleep_ns(1'000'000);
    std::optional<core::LoadWait> held;
    const bool frame = core::on_frame_thread();
    const assets::KeepModels keep;
    for (ColliderMesh& m : meshes) {
        if (m.read) continue;
        std::vector<assets::MeshPrimitive> prims;
        core::Sha256 hash;
        m.error.clear();
        const bool body = !m.body.empty();
        const auto requester = assets::AssetRequester::component_field(document_name, {}, body ? "CsgBody" : "Collider", body ? "source" : "mesh");
        if (frame && !db.derivations().read_only()) {
            if (!now && (body ? csg::reads_mesh(m.asset) : detail::reading_mesh(m.asset))) { m.error = assets::kMeshNotImported; continue; }
            auto request = std::make_shared<Request>(m);
            assets::detail::ImportWait wait;
            wait.lifetime = lifetime;
            wait.resume = [&db, request, name = std::string(document_name), owner, asked = m](bool ok) {
                std::vector<ColliderMesh> ready{asked};
                ColliderMesh& mesh = ready.front();
                if (!ok) {
                    request->collider.failed = true;
                    if (!request->body) return;
                    mesh.error = mesh_name(db, mesh.asset) + ": its import failed";
                    refuse(mesh, &*request->body);
                    return;
                }
                read_meshes(db, name, ready, owner);
                if (!mesh.body.empty()) {
                    if (mesh.read) csg::bind_mesh(mesh.asset, mesh.solid);
                    else refuse(mesh, &*request->body);
                } else if (mesh.read) bind_mesh(mesh.asset, mesh.positions, mesh.indices, owner);
                else {
                    request->collider.failed = true;
                    core::emit(core::Severity::Warning, "physics", name + ": " + mesh.error);
                }
            };
            const assets::detail::ImportWait::Watch watch(wait);
            assets::AssetRecord record;
            std::string part;
            if (!db.ensure_imported(db.resolve_id(assets::AssetId{m.asset}), record, &part, requester)) {
                if (wait.requested()) {
                    if (!body) request->collider.pending();
                    m.error = assets::kMeshNotImported;
                } else {
                    m.error = record.error.empty() ? "mesh asset missing" : record.error;
                    if (body) m.error = mesh_name(db, m.asset) + ": " + m.error;
                }
                continue;
            }
            if (!held) held.emplace("the collider meshes of " + std::string(document_name));
            if (!assets::load_model_primitives(record, part, prims, hash, m.error)) continue;
        } else {
            if (frame && !held) held.emplace("the collider meshes of " + std::string(document_name));
            if (!assets::load_model_primitives(db, assets::AssetId{m.asset}, prims, hash, m.error, requester)) continue;
        }
        if (body) {
            make_solid(m, prims, mesh_name(db, m.asset));
            continue;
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
        const bool body = !m.body.empty();
        if (!body && bound.contains(m.asset) && mesh_bound(m.asset)) continue;
        if (!m.read && m.error == assets::kMeshNotImported) { ok = false; continue; }
        if (body) {
            if (m.read) csg::bind_mesh(m.asset, m.solid);
            else refuse(m);
            bound.insert(m.asset);
            continue;
        }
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

std::string bind_body_mesh(assets::Database* live, const std::shared_ptr<const platform::ResolvedRoot>& root, std::uint64_t asset, bool now) {
    const auto bind = [live, root, asset]() -> std::string {
        std::shared_ptr<assets::Database> own;
        if (live == nullptr) {
            own = std::make_shared<assets::Database>(root);
            if (!own->open()) return "the asset database did not open";
        }
        assets::Database& db = live != nullptr ? *live : *own;
        db.ensure_indexed();
        std::vector<ColliderMesh> one(1);
        ColliderMesh& m = one.front();
        m.asset = asset;
        m.body = kAnyBody;
        read_meshes(db, "", one, MeshOwner::Caller, own, true);
        if (!m.read) return m.error == assets::kMeshNotImported ? std::string() : m.error;
        csg::bind_mesh(asset, std::move(m.solid));
        return {};
    };
    if (now || !core::on_frame_thread()) return bind();
    if (csg::reads_mesh(asset)) return {};
    const bool reads = assets::Database::read_in_background(live, [bind, read = std::make_shared<csg::MeshRead>(asset)]() mutable {
        if (std::string why = bind(); !why.empty()) (void)read->refuse(std::move(why));
        read.reset();
    });
    return reads ? std::string() : "the asset reader did not start";
}

namespace {
bool read_project_meshes(const scene::Project& project, const scene::Document& document, const std::set<std::uint64_t>& bound,
                         std::vector<ColliderMesh>& meshes, MeshOwner owner) {
    const bool content = !platform::read_only_root(project.folder()).empty();
    if (unbound_meshes(document, bound, content).empty()) return true;
    if (core::on_frame_thread() && !content) {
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
