// The renderer glue of jage::csg: every mesh of the render table (CsgBody results, greybox combines) becomes a runtime mesh
// drawn by render children, one per submesh with its slot's material; the renderer's mesh assets become CsgShape meshes.
#include <algorithm>
#include <map>
#include <memory>
#include <mutex>
#include <unordered_map>

#include "jage/core/hash.hpp"
#include "jage/core/ids.hpp"
#include "jage/core/profiler.hpp"
#include "jage/csg/body.hpp"
#include "jage/csg/brush.hpp"
#include "jage/csg/render.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/transform.hpp"

namespace jage::csg {
namespace {

struct Drawn { std::uint64_t mesh = 0, version = 0; std::size_t bare = 0; };  // bare: parts that draw without a material on purpose

class CsgSource final : public renderer::ProceduralSource {
public:
    explicit CsgSource(renderer::Renderer& r) : r_(r) {}
    ~CsgSource() override { for (auto& [key, d] : drawn_) forget(d); }
    void begin_frame(renderer::Renderer&, ecs::World& world, const renderer::RenderSettings&) override {
        if (!scene::transforms_scheduled(world)) {
            if (has_unstarted_combines(world)) (void)update_combines(world, true);
            if (has_unstarted_bodies(world)) update(world, true);
        }
        sync(world);
    }
    void collect(renderer::Renderer&, const renderer::ProceduralView& view, std::vector<renderer::ProceduralDraw>&) override {
        if (view.primary) sync(view.world);
    }
    void record(renderer::Renderer&, const renderer::ProceduralView&, std::vector<rendergraph::ResourceUse>&) override {}
    [[nodiscard]] bool draws_nothing(ecs::World& world) const override {
        if (!drawn_.empty()) return false;
        for (const ecs::TypeId t : {ecs::type_id<CsgBody>(), ecs::type_id<CsgCombine>()})
            if (ecs::Query(world, ecs::QueryDesc{{t}, {}, {}, {}, false}).entity_count() != 0) return false;
        return true;
    }

    void sync(ecs::World& w) {
        JAGE_PROFILE_ZONE("csg.render", "csg");
        const std::uint64_t token = render_token(w);
        prune_render_children(w);
        const std::vector<std::pair<ecs::Entity, RenderMesh>> meshes = render_meshes(w);
        std::map<std::pair<std::uint64_t, std::uint64_t>, bool> live;
        for (const auto& [entity, rm] : meshes) {
            if (!w.alive(entity)) continue;
            const auto key = std::make_pair(token, entity.id());
            live[key] = true;
            Drawn& d = drawn_[key];
            std::vector<ecs::Entity>& children = render_children(w, entity);
            // a render child gameplay or the editor removed comes back
            const bool alive = std::all_of(children.begin(), children.end(), [&w](ecs::Entity c) { return w.alive(c) && w.has<renderer::MeshRenderer>(c); });
            if (d.version == rm.version && d.mesh != 0 && alive && children.size() == rm.mesh->submeshes.size()) continue;
            const CsgBody* body = w.get_read<CsgBody>(entity);
            if ((body && body->sequence != 0) || (d.mesh != 0 && d.version != rm.version)) r_.invalidate_sun_seal(w);
            if (!alive) { for (const ecs::Entity c : children) if (w.alive(c)) w.destroy(c); children.clear(); }
            // the children are the world's and every renderer draws them, so each names its mesh alike
            if (d.mesh == 0) d.mesh = r_.create_mesh("csg", core::runtime_asset_id("mesh", "csg", core::hash_combine(token, entity.id())));
            upload(*rm.mesh, d.mesh);
            const std::size_t n = rm.mesh->submeshes.size();
            while (children.size() > n) { w.destroy(children.back()); children.pop_back(); }
            while (children.size() < n) {
                const ecs::Entity c = w.create<scene::Transform, renderer::MeshRenderer>();
                if (ecs::set_parent(w, c, entity))
                    if (scene::LocalToWorld* l = w.get<scene::LocalToWorld>(c)) l->value = scene::world_matrix(w, entity);
                children.push_back(c);
            }
            for (std::size_t i = 0; i < n; ++i) {
                renderer::MeshRenderer* mr = w.get<renderer::MeshRenderer>(children[i]);
                if (mr == nullptr) continue;
                mr->mesh.id = renderer::Renderer::submesh_id(d.mesh, static_cast<std::uint32_t>(i));
                const std::uint32_t slot = rm.mesh->materials[i];
                mr->material.id = rm.materials.empty() ? 0 : rm.materials[std::min<std::size_t>(slot, rm.materials.size() - 1)];
            }
            set_bare(d, rm.materials.empty() ? n : 0);
            d.version = rm.version;
        }
        // entries of this world that left the table, and of worlds that are gone (their entities went with them)
        for (auto it = drawn_.begin(); it != drawn_.end();) {
            const bool mine = it->first.first == token;
            if ((mine && live.contains(it->first)) || (!mine && render_token_alive(it->first.first))) { ++it; continue; }
            if (mine) r_.invalidate_sun_seal(w);
            forget(it->second);
            it = drawn_.erase(it);
        }
    }

private:
    // a block without a material list is grey by intent, one whose list has an empty entry lost a material
    void set_bare(Drawn& d, std::size_t parts) {
        for (std::size_t i = 0; i < std::max(parts, d.bare); ++i) r_.set_bare_mesh(renderer::Renderer::submesh_id(d.mesh, static_cast<std::uint32_t>(i)), i < parts);
        d.bare = parts;
    }
    void forget(Drawn& d) {
        set_bare(d, 0);
        (void)r_.destroy_mesh(d.mesh);
    }
    void upload(const Mesh& m, std::uint64_t id) {
        renderer::DynamicMesh* dm = r_.dynamic_mesh(id);
        if (dm == nullptr) return;
        dm->clear();
        std::vector<schema::Vec3> p(m.positions.size()), n(m.normals.size());
        std::vector<schema::Vec4> t(m.tangents.size());
        std::vector<schema::Vec2> uv0(m.uv0.size()), uv1(m.uv1.size());
        for (std::size_t i = 0; i < p.size(); ++i) p[i] = {m.positions[i].x, m.positions[i].y, m.positions[i].z};
        for (std::size_t i = 0; i < n.size(); ++i) n[i] = {m.normals[i].x, m.normals[i].y, m.normals[i].z};
        for (std::size_t i = 0; i < t.size(); ++i) t[i] = {m.tangents[i].x, m.tangents[i].y, m.tangents[i].z, m.tangents[i].w};
        for (std::size_t i = 0; i < uv0.size(); ++i) uv0[i] = {m.uv0[i].x, m.uv0[i].y};
        for (std::size_t i = 0; i < uv1.size(); ++i) uv1[i] = {m.uv1[i].x, m.uv1[i].y};
        (void)dm->set_index_format(renderer::IndexFormat::UInt32);
        (void)dm->set_positions(p);
        (void)dm->set_normals(n);
        (void)dm->set_tangents(t);
        (void)dm->set_uvs(0, uv0);
        (void)dm->set_uvs(1, uv1);
        dm->set_submesh_count(static_cast<std::uint32_t>(m.submeshes.size()));
        for (std::size_t s = 0; s < m.submeshes.size(); ++s) (void)dm->set_indices(m.submeshes[s], static_cast<std::uint32_t>(s));
    }

    renderer::Renderer& r_;
    std::map<std::pair<std::uint64_t, std::uint64_t>, Drawn> drawn_;  // (render token, entity id)
};

std::mutex g_mutex;
std::unordered_map<const renderer::Renderer*, std::unique_ptr<CsgSource>> g_sources;

void extension(renderer::Renderer& r, bool attach) {
    std::unique_ptr<CsgSource> gone;
    {
        const std::lock_guard<std::mutex> lock(g_mutex);
        if (attach) {
            if (g_sources.contains(&r)) return;
            auto s = std::make_unique<CsgSource>(r);
            r.add_procedural_source(s.get());
            g_sources[&r] = std::move(s);
            return;
        }
        const auto it = g_sources.find(&r);
        if (it == g_sources.end()) return;
        gone = std::move(it->second);
        g_sources.erase(it);
    }
    r.remove_procedural_source(gone.get());
}

void mesh_sink(std::uint64_t id, const assets::MeshPrimitive& p) { bind_mesh(id, p); }

[[maybe_unused]] const bool g_extension = (renderer::register_renderer_extension(&extension), renderer::register_mesh_primitive_sink(&mesh_sink), true);

}  // namespace

void attach_renderer(renderer::Renderer& r) { extension(r, true); }

void sync_render(renderer::Renderer& r, ecs::World& world) {
    attach_renderer(r);
    const std::lock_guard<std::mutex> lock(g_mutex);
    g_sources[&r]->sync(world);
}

}  // namespace jage::csg
