// The renderer glue of jage::spline: every SplineSweep and SplineArray becomes a runtime mesh drawn by one render child with the entity's material.
#include <algorithm>
#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <unordered_map>

#include "detail.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/profiler.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/origin.hpp"
#include "jage/scene/transform.hpp"
#include "jage/spline/ground_patch.hpp"
#include "jage/spline/render.hpp"

namespace jage::spline {
namespace {

using namespace detail;

constexpr std::size_t kMaxArrayVertices = std::size_t{1} << 24;

struct Module {
    std::vector<Vec3> positions, normals;
    std::vector<Vec4> tangents;
    std::vector<Vec2> uvs;
    std::vector<std::uint32_t> indices;
};
std::mutex g_modules_mutex;
std::unordered_map<std::uint64_t, std::shared_ptr<const Module>> g_modules;

std::atomic<SweepClaim> g_claim{nullptr};

std::shared_ptr<const Module> find_module(std::uint64_t id) {
    const std::lock_guard<std::mutex> lock(g_modules_mutex);
    const auto it = g_modules.find(id);
    return it == g_modules.end() ? nullptr : it->second;
}

struct Patch {
    std::uint64_t hash = 0;
    ecs::Entity entity{};
    std::int32_t order = 0;
    renderer::GroundPatchDraw draw;
};
struct Drawn {
    std::uint64_t mesh = 0, hash = 0;
    ecs::Entity child{};
};
using Key = std::pair<std::uint64_t, std::uint64_t>;  // world id, entity id

std::uint64_t combine(std::uint64_t a, std::uint64_t b) noexcept { return core::xxh64(&b, sizeof b, a); }

Vec3d rotate(Quat q, Vec3d v) noexcept {
    const Vec3d u{static_cast<double>(q.x), static_cast<double>(q.y), static_cast<double>(q.z)};
    const double s = static_cast<double>(q.w);
    const Vec3d c1 = cross(u, v);
    return v + (c1 * (2 * s) + cross(u, c1) * 2.0);
}

class SplineSource final : public renderer::ProceduralSource {
public:
    explicit SplineSource(renderer::Renderer& r) : r_(r) {}
    ~SplineSource() override {
        for (auto& [key, d] : sweeps_) (void)r_.destroy_mesh(d.mesh);
        for (auto& [key, d] : arrays_) (void)r_.destroy_mesh(d.mesh);
    }
    void collect(renderer::Renderer&, const renderer::ProceduralView& view, std::vector<renderer::ProceduralDraw>&) override {
        if (view.primary) sync(view.world);
    }
    void record(renderer::Renderer&, const renderer::ProceduralView&, std::vector<rendergraph::ResourceUse>&) override {}
    [[nodiscard]] bool draws_nothing(ecs::World& world) const override {
        return sweeps_.empty() && arrays_.empty() && patches_.empty() && ecs::Query(world, ecs::QueryDesc{{ecs::type_id<Spline>()}, {}, {}, {}, false}).entity_count() == 0 &&
               ecs::Query(world, ecs::QueryDesc{{ecs::type_id<GroundPatch>()}, {}, {}, {}, false}).entity_count() == 0;
    }
    void await_assets(renderer::Renderer& r, ecs::World& world) override {
        ecs::Query q(world, ecs::QueryDesc{{ecs::type_id<GroundPatch>()}, {}, {}, {}, false});
        for (ecs::ChunkView& v : q.chunks()) {
            const std::span<const GroundPatch> rows = v.get_read<GroundPatch>();
            for (std::uint32_t k = 0; k < v.count; ++k) if (v.enabled(k)) (void)r.await_material(rows[k].material.id);
        }
    }

    void sync(ecs::World& w) {
        JAGE_PROFILE_ZONE("spline.render", "spline");
        const std::uint64_t world = w.id();
        std::map<Key, bool> live_sweeps, live_arrays;
        std::vector<ecs::Entity> entities;
        {
            ecs::Query q(w, ecs::QueryDesc{{ecs::type_id<Spline>()}, {}, {}, {}, false});
            for (ecs::ChunkView& v : q.chunks()) for (std::uint32_t r = 0; r < v.count; ++r) if (v.enabled(r)) entities.push_back(v.entities()[r]);
        }
        for (const ecs::Entity e : entities) {
            if (!w.alive(e)) continue;
            const Spline& spline = *w.get_read<Spline>(e);
            const SweepClaim claim = g_claim.load(std::memory_order_acquire);
            if (const SplineSweep* sweep = w.get_read<SplineSweep>(e); sweep != nullptr && (claim == nullptr || !claim(w, e))) {
                const Key key{world, e.id()};
                live_sweeps[key] = true;
                sync_sweep(w, e, key, spline, *sweep);
            }
            if (const SplineArray* array = w.get_read<SplineArray>(e)) {
                const Key key{world, e.id()};
                live_arrays[key] = true;
                sync_array(w, e, key, spline, *array);
            }
        }
        prune(w, world, sweeps_, live_sweeps);
        prune(w, world, arrays_, live_arrays);
        sync_patches(w);
    }

private:
    bool intact(ecs::World& w, const Drawn& d) const { return d.mesh == 0 || (w.alive(d.child) && w.has<renderer::MeshRenderer>(d.child)); }

    void prune(ecs::World& w, std::uint64_t world, std::map<Key, Drawn>& drawn, const std::map<Key, bool>& live) {
        for (auto it = drawn.begin(); it != drawn.end();) {
            const bool mine = it->first.first == world;
            if ((mine && live.contains(it->first)) || (!mine && world_alive(it->first.first))) { ++it; continue; }
            if (mine && w.alive(it->second.child)) w.destroy(it->second.child);
            (void)r_.destroy_mesh(it->second.mesh);
            it = drawn.erase(it);
        }
    }

    // The render child of an entity's mesh: created or kept, pointing at the runtime mesh with the material.
    void draw(ecs::World& w, ecs::Entity e, Drawn& d, std::uint64_t material, std::uint32_t layers, bool cast_shadows) {
        if (!w.alive(d.child) || !w.has<renderer::MeshRenderer>(d.child)) {
            d.child = w.create<scene::Transform, renderer::MeshRenderer>();
            if (ecs::set_parent(w, d.child, e))
                if (scene::LocalToWorld* l = w.get<scene::LocalToWorld>(d.child)) l->value = scene::world_matrix(w, e);
        }
        renderer::MeshRenderer* mr = w.get<renderer::MeshRenderer>(d.child);
        mr->mesh.id = renderer::Renderer::submesh_id(d.mesh, 0);
        mr->material.id = material;
        mr->layers = layers;
        mr->shadow_casting_mode = cast_shadows ? renderer::ShadowCastingMode::On : renderer::ShadowCastingMode::Off;
    }

    // The ground patches of the world the frame's camera sees, handed to the terrain that draws them; one is cut again when what it follows changed.
    void sync_patches(ecs::World& w) {
        std::map<std::uint64_t, Patch> live;
        {
            ecs::Query q(w, ecs::QueryDesc{{ecs::type_id<GroundPatch>()}, {}, {}, {}, false});
            for (ecs::ChunkView& v : q.chunks())
                for (std::uint32_t k = 0; k < v.count; ++k) if (v.enabled(k)) live[v.entities()[k].id()].entity = v.entities()[k];
        }
        if (live.empty() && patches_.empty()) return;
        const scene::SceneOrigin* flat = scene::world_space(w) == scene::WorldSpace::Flat ? scene::find_scene_origin(w) : nullptr;
        const Vec3d origin = flat != nullptr ? flat->ecef : Vec3d{};  // the terrain's grid stands in the world
        std::vector<const Patch*> laid;
        for (auto& [id, p] : live) {
            const GroundPatch& g = *w.get_read<GroundPatch>(p.entity);
            const Spline* spline = w.get_read<Spline>(p.entity);
            const SplineCorridor* corridor = spline != nullptr && !(g.width > 0) ? w.get_read<SplineCorridor>(p.entity) : nullptr;
            const SplineSweep* sweep = corridor != nullptr ? w.get_read<SplineSweep>(p.entity) : nullptr;
            const scene::Mat4 m = scene::world_of(w, p.entity);
            std::uint64_t h = combine(w.id(), core::xxh64(&m, sizeof m, spline != nullptr ? spline_hash(*spline) : 0));
            h = core::xxh64(&origin, sizeof origin, h);
            const float words[] = {g.width, g.length, g.repeat, g.depth, g.level, g.edge, g.water, g.start, g.end, static_cast<float>(g.order)};
            h = core::xxh64(words, sizeof words, h);
            if (corridor != nullptr) {
                h = combine(h, core::xxh64(corridor->widths.data(), corridor->widths.size() * sizeof(float), 0));
                const float bed[] = {corridor->width, corridor->start, corridor->end, corridor->step};
                h = core::xxh64(bed, sizeof bed, h);
                if (sweep != nullptr) h = combine(h, sweep_hash(*sweep));
            }
            const auto before = patches_.find(id);
            if (before != patches_.end() && before->second.hash == h) p = std::move(before->second);
            else {
                p.hash = h;
                p.order = g.order;
                lay(p, w, g, m, origin, corridor, sweep);
            }
            p.draw.material = r_.bound_material(g.material.id);
            if (p.draw.material == 0xFFFFFFFFu) r_.ask_material(g.material.id);
            else if (!p.draw.cuts.empty()) laid.push_back(&p);
        }
        std::stable_sort(laid.begin(), laid.end(), [](const Patch* a, const Patch* b) { return a->order < b->order; });
        std::vector<renderer::GroundPatchDraw> draws;
        for (const Patch* p : laid) draws.push_back(p->draw);
        r_.set_ground_patches(std::move(draws));
        patches_ = std::move(live);
    }
    void lay(Patch& p, ecs::World& w, const GroundPatch& g, const scene::Mat4& m, const Vec3d& origin, const SplineCorridor* corridor, const SplineSweep* sweep) const {
        p.draw = {};
        p.draw.entity = p.entity.id();
        p.draw.repeat = g.repeat; p.draw.depth = g.depth; p.draw.level = g.level; p.draw.edge = g.edge; p.draw.water = g.water;
        const auto turned = [&](Vec3d v) {
            const auto c = [&](std::size_t r) { return static_cast<double>(m.m[r]) * v.x + static_cast<double>(m.m[4 + r]) * v.y + static_cast<double>(m.m[8 + r]) * v.z; };
            return Vec3d{c(0), c(1), c(2)};
        };
        std::vector<PatchCut> cuts;
        bool closed = false;
        if (const Curve* curve = w.has<Spline>(p.entity) ? curve_of(w, p.entity) : nullptr) cuts = ground_patch_cuts(*curve, g, corridor, sweep, closed);
        else {
            const double half = 0.5 * static_cast<double>(g.width > 0 ? g.width : 3.0f), along = static_cast<double>(g.length > 0 ? g.length : static_cast<float>(half * 2));
            for (const double t : {0.0, 1.0}) cuts.push_back({{0, 0, (0.5 - t) * along}, {half, 0, 0}, t * along});
        }
        p.draw.ends = !closed;
        for (const PatchCut& c : cuts) {
            const Vec3d at = turned(c.middle), side = turned(c.side);
            p.draw.cuts.push_back({{at.x + static_cast<double>(m.m[12]) + origin.x, at.y + static_cast<double>(m.m[13]) + origin.y, at.z + static_cast<double>(m.m[14]) + origin.z}, {static_cast<float>(side.x), static_cast<float>(side.z)}, static_cast<float>(c.along)});
        }
    }

    void clear(ecs::World& w, Drawn& d) {
        if (d.mesh != 0) (void)r_.destroy_mesh(d.mesh);
        if (w.alive(d.child)) w.destroy(d.child);
        d = Drawn{};
    }

    void upload(std::uint64_t id, const std::vector<Vec3>& p, const std::vector<Vec3>& n, const std::vector<Vec4>& t, const std::vector<Vec2>& uv, const std::vector<std::uint32_t>& indices) {
        renderer::DynamicMesh* dm = r_.dynamic_mesh(id);
        if (dm == nullptr) return;
        dm->clear();
        (void)dm->set_index_format(renderer::IndexFormat::UInt32);
        (void)dm->set_positions(p);
        (void)dm->set_normals(n);
        (void)dm->set_tangents(t);
        (void)dm->set_uvs(0, uv);
        dm->set_submesh_count(1);
        (void)dm->set_indices(indices, 0);
    }

    void sync_sweep(ecs::World& w, ecs::Entity e, const Key& key, const Spline& spline, const SplineSweep& sweep) {
        Drawn& d = sweeps_[key];
        const std::uint64_t h = combine(spline_hash(spline), sweep_hash(sweep));
        if (d.hash == h && intact(w, d)) return;
        const std::shared_ptr<const SweepMesh> mesh = sweep_of(w, e);
        if (mesh == nullptr) return;
        if (mesh->empty()) { clear(w, d); d.hash = h; return; }
        if (d.mesh == 0) d.mesh = r_.create_mesh("spline-sweep");
        upload(d.mesh, mesh->positions, mesh->normals, mesh->tangents, mesh->uvs, mesh->indices);
        draw(w, e, d, sweep.material.id, sweep.layers, sweep.cast_shadows);
        d.hash = h;
    }

    void sync_array(ecs::World& w, ecs::Entity e, const Key& key, const Spline& spline, const SplineArray& array) {
        Drawn& d = arrays_[key];
        const std::uint64_t h = combine(spline_hash(spline), array_hash(array));
        if (d.hash == h && intact(w, d)) return;
        const std::shared_ptr<const Module> module = array.mesh.id != 0 ? find_module(array.mesh.id) : nullptr;
        // a prefab array is entities the scene holds, and a mesh not bound yet draws once it is
        if (module == nullptr || module->indices.empty()) { if (array.mesh.id == 0 || !array.prefab.empty()) { clear(w, d); d.hash = h; } return; }
        const Curve* curve = curve_of(w, e);
        if (curve == nullptr) return;
        const std::vector<Placement> placements = array_placements(*curve, array_params(array));
        const std::size_t per = module->positions.size();
        if (placements.empty() || per == 0 || placements.size() * per > kMaxArrayVertices) { clear(w, d); d.hash = h; return; }
        std::vector<Vec3> p, n;
        std::vector<Vec4> t;
        std::vector<Vec2> uv;
        std::vector<std::uint32_t> indices;
        p.reserve(placements.size() * per);
        n.reserve(placements.size() * per);
        t.reserve(placements.size() * per);
        uv.reserve(placements.size() * per);
        indices.reserve(placements.size() * module->indices.size());
        const bool has_n = module->normals.size() == per, has_t = module->tangents.size() == per, has_uv = module->uvs.size() == per;
        for (const Placement& pl : placements) {
            const std::uint32_t base = static_cast<std::uint32_t>(p.size());
            const Vec3d at = to_double(pl.position);
            for (std::size_t i = 0; i < per; ++i) {
                p.push_back(to_float(at + rotate(pl.rotation, to_double(module->positions[i]))));
                n.push_back(has_n ? to_float(rotate(pl.rotation, to_double(module->normals[i]))) : Vec3{0, 1, 0});
                const Vec4 mt = has_t ? module->tangents[i] : Vec4{1, 0, 0, 1};
                const Vec3 rt = to_float(rotate(pl.rotation, to_double(Vec3{mt.x, mt.y, mt.z})));
                t.push_back(Vec4{rt.x, rt.y, rt.z, mt.w});
                uv.push_back(has_uv ? module->uvs[i] : Vec2{});
            }
            for (const std::uint32_t idx : module->indices) indices.push_back(base + idx);
        }
        if (d.mesh == 0) d.mesh = r_.create_mesh("spline-array");
        upload(d.mesh, p, n, t, uv, indices);
        draw(w, e, d, array.material.id, array.layers, array.cast_shadows);
        d.hash = h;
    }

    renderer::Renderer& r_;
    std::map<Key, Drawn> sweeps_, arrays_;
    std::map<std::uint64_t, Patch> patches_;  // by entity, of the last world drawn
};

std::mutex g_mutex;
std::unordered_map<const renderer::Renderer*, std::unique_ptr<SplineSource>> g_sources;

void extension(renderer::Renderer& r, bool attach) {
    std::unique_ptr<SplineSource> gone;
    {
        const std::lock_guard<std::mutex> lock(g_mutex);
        if (attach) {
            if (g_sources.contains(&r)) return;
            auto s = std::make_unique<SplineSource>(r);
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

void mesh_sink(std::uint64_t id, const assets::MeshPrimitive& p) { bind_module(id, p); }

[[maybe_unused]] const bool g_extension = (renderer::register_renderer_extension(&extension), renderer::register_mesh_primitive_sink(&mesh_sink), true);

}  // namespace

void bind_module(std::uint64_t asset_id, const assets::MeshPrimitive& p) {
    auto m = std::make_shared<Module>();
    for (const assets::Vec3& v : p.positions) m->positions.push_back({v.x, v.y, v.z});
    for (const assets::Vec3& v : p.normals) m->normals.push_back({v.x, v.y, v.z});
    for (const assets::Vec4& v : p.tangents) m->tangents.push_back({v.x, v.y, v.z, v.w});
    for (const assets::Vec2& v : p.uv0) m->uvs.push_back({v.x, v.y});
    m->indices = p.indices;
    const std::lock_guard<std::mutex> lock(g_modules_mutex);
    g_modules[asset_id] = std::move(m);
}

void claim_sweeps(SweepClaim claim) noexcept { g_claim.store(claim, std::memory_order_release); }

void attach_renderer(renderer::Renderer& r) { extension(r, true); }

void sync_render(renderer::Renderer& r, ecs::World& world) {
    attach_renderer(r);
    const std::lock_guard<std::mutex> lock(g_mutex);
    g_sources[&r]->sync(world);
}

}  // namespace jage::spline
