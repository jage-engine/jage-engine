// Rays against the drawn scene: a tree of triangles per mesh, the instances of the Scene view's store, the terrain of a streamed world.
#include "jage/editor/scene_ray.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <limits>
#include <memory>
#include <mutex>
#include <ranges>
#include <unordered_map>
#include <utility>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/assets/mesh.hpp"
#include "jage/assets/model_reads.hpp"
#include "jage/core/content_hash.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/saturate.hpp"
#include "jage/csg/body.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/ecs/stable_id.hpp"
#include "jage/editor/edit_mirror.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/physics/physics.hpp"
#include "jage/scene/origin.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/transform.hpp"
#include "jage/streaming/convert.hpp"
#include "jage/water/lake.hpp"
#include "jage/water/dry.hpp"
#include "jage/water/water.hpp"
#include "placed_instances.hpp"
#include "streamed_world.hpp"
#include "triangle_tree.hpp"

namespace jage::editor {
namespace {

// The asset index the reading jobs share: the session's own is the main thread's.
struct Reader {
    std::mutex mutex;
    std::unique_ptr<assets::Database> db;
    assets::KeptModels models;
    std::atomic<std::size_t> left{0};  // jobs that will still read
};
struct MeshTree {
    std::vector<TriangleTree> parts;  // by primitive: a renderer draws part i in its material i
    std::uint64_t made_of = 0;        // the import it was read from (import_of)
    jobs::Counter done;
    std::shared_ptr<const platform::ResolvedRoot> root;
    std::shared_ptr<Reader> reader;
};

// The vertices of a mesh and its skin, read for a mesh that bones or shapes move and for the place of a hit.
struct MeshShape {
    std::vector<assets::MeshPrimitive> parts;
    std::uint64_t made_of = 0;
    assets::MeshSkin skin;
    jobs::Counter done;
    std::shared_ptr<const platform::ResolvedRoot> root;
    std::shared_ptr<Reader> reader;
};

// A mesh posed on a job.
struct PoseWork {
    std::uint64_t form = 0;
    std::shared_ptr<const MeshTree> from;
    std::shared_ptr<const MeshShape> shape;
    std::vector<renderer::Renderer::PosedSkin> forms;
    std::vector<TriangleTree> parts;
    jobs::Counter done;
};

// The import behind a mesh: its folder is named by everything that went into it. 0 for one that is not there.
std::uint64_t import_of(Session& s, std::uint64_t mesh) {
    if (s.assets() == nullptr) return 0;
    std::shared_ptr<const assets::AssetRecord> record = s.assets()->find(assets::AssetId{mesh});
    if (record == nullptr) record = s.assets()->find_subasset_owner(assets::AssetId{mesh});
    if (record == nullptr || !record->imported || record->in_flight || !record->error.empty()) return 0;
    return core::xxh64(record->intermediate_dir.data(), record->intermediate_dir.size(), 1);
}

struct RayCache final : CommandState {
    std::uint64_t assets = 0;
    std::shared_ptr<Reader> reader = std::make_shared<Reader>();
    std::unordered_map<std::uint64_t, std::shared_ptr<MeshTree>> meshes;  // by mesh asset
    struct Greybox { std::uint64_t version = 0; TriangleTree tree; };
    std::unordered_map<std::uint64_t, Greybox> greyboxes;                 // by render child
    struct Posed { std::uint64_t form = 0; std::shared_ptr<const MeshTree> from; std::vector<TriangleTree> parts; std::shared_ptr<PoseWork> work; };
    std::unordered_map<std::uint64_t, Posed> posed;                       // by entity: its mesh as its bones and shapes have it
    std::unordered_map<std::uint64_t, std::shared_ptr<MeshShape>> shapes; // by mesh asset
    std::vector<std::shared_ptr<MeshTree>> left;                          // dropped while a job still reads them
    std::vector<std::shared_ptr<MeshShape>> shapes_left;
    std::vector<std::shared_ptr<PoseWork>> poses_left;
    ~RayCache() override {
        drop(nullptr);
        for (const std::shared_ptr<MeshTree>& t : left) jobs::wait(t->done);
        for (const std::shared_ptr<MeshShape>& t : shapes_left) jobs::wait(t->done);
        for (const std::shared_ptr<PoseWork>& t : poses_left) jobs::wait(t->done);
    }
    // What was read from an import that is no longer the mesh's; without a session everything.
    void drop(Session* s) {
        const auto sweep = [s](auto& held, auto& waiting) {
            std::erase_if(waiting, [](const auto& t) { return t->done.done(); });
            std::erase_if(held, [&](auto& entry) {
                auto& t = entry.second;
                if (s != nullptr && t != nullptr && t->made_of != 0 && t->made_of == import_of(*s, entry.first)) return false;
                if (t != nullptr && !t->done.done()) waiting.push_back(std::move(t));
                return true;
            });
        };
        sweep(meshes, left);
        sweep(shapes, shapes_left);
        drop_poses([s](std::uint64_t) { return s == nullptr; });
        reader = std::make_shared<Reader>();
    }
    template <typename Gone>
    void drop_poses(const Gone& gone) {
        std::erase_if(poses_left, [](const std::shared_ptr<PoseWork>& t) { return t->done.done(); });
        std::erase_if(posed, [&](auto& p) {
            if (!gone(p.first)) return false;
            if (p.second.work != nullptr && !p.second.work->done.done()) poses_left.push_back(std::move(p.second.work));
            return true;
        });
    }
};

void read_triangles(assets::Database& db, std::uint64_t mesh, std::vector<TriangleTree>& trees) {
    std::vector<assets::MeshPrimitive> parts;
    core::Sha256 hash;
    std::string error;
    (void)assets::load_model_primitives(db, assets::AssetId{mesh}, parts, hash, error);
    for (const assets::MeshPrimitive& p : parts) {
        TriangleTree& tree = trees.emplace_back();
        tree.part = static_cast<std::uint32_t>(trees.size() - 1);
        for (std::size_t i = 0; i + 2 < p.indices.size(); i += 3) {
            Corners t{};
            bool whole = true;
            for (std::size_t k = 0; k < 3; ++k) {
                const std::uint32_t at = p.indices[i + k];
                whole = whole && at < p.positions.size();
                if (whole) t[k] = {p.positions[at].x, p.positions[at].y, p.positions[at].z};
            }
            if (whole) tree.add(t); else if (!p.positions.empty()) tree.nothing({p.positions[0].x, p.positions[0].y, p.positions[0].z});
        }
    }
}

void open_index(Reader& reader, const std::shared_ptr<const platform::ResolvedRoot>& root) {
    if (reader.db != nullptr) return;
    reader.db = std::make_unique<assets::Database>(root);
    if (!reader.db->open()) core::emit(core::Severity::Warning, "editor", "the asset index did not open for snapping");
}

// The triangles of a mesh, read and built on a job the first time; null while they are on the way, unless it waits for them.
const std::vector<TriangleTree>* tree_of_mesh(Session& s, RayCache& cache, std::uint64_t mesh, bool wait, bool& pending) {
    std::shared_ptr<MeshTree>& slot = cache.meshes[mesh];
    if (slot == nullptr) {
        slot = std::make_shared<MeshTree>();
        slot->made_of = import_of(s, mesh);
        slot->root = s.project()->resolved_root();
        slot->reader = cache.reader;
        slot->reader->left.fetch_add(1);
        jobs::JobDesc d;
        d.name = "editor.ray.mesh";
        d.subsystem = "editor";
        d.background = true;
        d.signal = &slot->done;
        d.fn = [t = slot, mesh] {
            JAGE_PROFILE_ZONE("editor.ray.mesh", "editor");
            {
                const std::lock_guard<std::mutex> lock(t->reader->mutex);
                open_index(*t->reader, t->root);
                {
                    const assets::KeepModels keep(t->reader->models);
                    read_triangles(*t->reader->db, mesh, t->parts);
                }
                if (t->reader->left.fetch_sub(1) == 1) (void)t->reader->models.take_all();
            }
            for (TriangleTree& part : t->parts) part.build();
        };
        jobs::run(std::move(d));
    }
    if (!slot->done.done()) {
        if (!wait) { pending = true; return nullptr; }
        jobs::wait(slot->done);
    }
    return &slot->parts;
}

// A mesh's vertices and skin, read on a job the first time; null while they are on the way, unless it waits for them.
std::shared_ptr<const MeshShape> shape_of_mesh(Session& s, RayCache& cache, std::uint64_t mesh, bool wait, bool& pending) {
    std::shared_ptr<MeshShape>& slot = cache.shapes[mesh];
    if (slot == nullptr) {
        slot = std::make_shared<MeshShape>();
        slot->made_of = import_of(s, mesh);
        slot->root = s.project()->resolved_root();
        slot->reader = cache.reader;
        slot->reader->left.fetch_add(1);
        jobs::JobDesc d;
        d.name = "editor.ray.shape";
        d.subsystem = "editor";
        d.background = true;
        d.signal = &slot->done;
        d.fn = [t = slot, mesh] {
            JAGE_PROFILE_ZONE("editor.ray.shape", "editor");
            const std::lock_guard<std::mutex> lock(t->reader->mutex);
            open_index(*t->reader, t->root);
            {
                const assets::KeepModels keep(t->reader->models);
                core::Sha256 hash;
                std::string error;
                (void)assets::load_model_primitives(*t->reader->db, assets::AssetId{mesh}, t->parts, hash, error);
                if (std::any_of(t->parts.begin(), t->parts.end(), [](const assets::MeshPrimitive& p) { return !p.joints.empty(); }))
                    (void)assets::load_model_skin(*t->reader->db, assets::AssetId{mesh}, t->skin, error);
            }
            for (assets::MeshPrimitive& p : t->parts) { p.tangents = {}; p.uv1 = p.uv2 = p.uv3 = {}; p.colors = {}; }  // nobody asks for these
            if (t->reader->left.fetch_sub(1) == 1) (void)t->reader->models.take_all();
        };
        jobs::run(std::move(d));
    }
    if (!slot->done.done()) {
        if (!wait) { pending = true; return nullptr; }
        jobs::wait(slot->done);
    }
    return slot;
}

// Moves the trees of a mesh into the form its bones and shapes have.
void pose(const MeshShape& shape, const std::vector<renderer::Renderer::PosedSkin>& forms, std::vector<TriangleTree>& parts) {
    JAGE_PROFILE_ZONE("editor.ray.pose", "editor");
    std::vector<schema::Vec3> at;
    for (std::size_t i = 0; i < parts.size() && i < forms.size(); ++i) {
        const assets::MeshPrimitive& p = shape.parts[i];
        forms[i].apply(p, at);
        parts[i].refit([&](std::uint32_t source, Corners& t) {
            for (std::size_t k = 0; k < 3; ++k)
                if (const std::size_t v = source * std::size_t{3} + k; v < p.indices.size() && p.indices[v] < at.size()) t[k] = {at[p.indices[v]].x, at[p.indices[v]].y, at[p.indices[v]].z};
        });
    }
}

// The trees of a mesh as its bones and shapes have it; null when it stands as it was made or, with `pending`, is still read.
// Without `now` a job poses it and its last finished pose, one or a few frames old, stands in.
const std::vector<TriangleTree>* posed_trees(Session& s, RayCache& cache, const ecs::World& world, ecs::Entity e, std::uint64_t mesh, bool wait, bool now, bool& pending) {
    const renderer::Renderer* const r = scene_view(s).renderer();
    if (r == nullptr || !world.has<renderer::SkinnedMesh>(e)) return nullptr;
    const std::shared_ptr<const MeshShape> shape = shape_of_mesh(s, cache, mesh, wait, pending);
    if (shape == nullptr) return nullptr;
    const std::shared_ptr<MeshTree> made = cache.meshes[mesh];
    std::vector<renderer::Renderer::PosedSkin> forms(shape->parts.size());
    std::uint64_t form = 1;
    bool moved = false;
    for (std::size_t i = 0; i < forms.size(); ++i) {
        moved = r->posed_skin(world, e, shape->parts[i], shape->skin.inverse_bind, forms[i]) || moved;
        form = core::xxh64(forms[i].joints.data(), forms[i].joints.size() * sizeof(scene::Mat4), form);
        form = core::xxh64(forms[i].shapes.data(), forms[i].shapes.size() * sizeof(float), form + i);
    }
    if (!moved) { cache.drop_poses([id = e.id()](std::uint64_t at) { return at == id; }); return nullptr; }
    RayCache::Posed& posed = cache.posed[e.id()];
    if (posed.from != made) { posed.parts.clear(); posed.from = made; posed.form = 0; }
    const auto take = [&] {
        if (posed.work == nullptr || !posed.work->done.done()) return;
        const std::shared_ptr<PoseWork> ready = std::move(posed.work);
        if (ready->from == made) { posed.parts = std::move(ready->parts); posed.form = ready->form; }
    };
    take();
    if (posed.form == form) return &posed.parts;
    if (now || wait) {
        if (posed.work != nullptr) cache.poses_left.push_back(std::move(posed.work));  // an older pose than this one
        if (posed.parts.empty()) posed.parts = made->parts;
        pose(*shape, forms, posed.parts);
        posed.form = form;
        return &posed.parts;
    }
    if (posed.work == nullptr) {
        posed.work = std::make_shared<PoseWork>();
        posed.work->form = form;
        posed.work->from = made;
        posed.work->shape = shape;
        posed.work->forms = std::move(forms);
        jobs::JobDesc d;
        d.name = "editor.ray.pose";
        d.subsystem = "editor";
        d.signal = &posed.work->done;
        d.fn = [w = posed.work] { w->parts = w->from->parts; pose(*w->shape, w->forms, w->parts); };
        jobs::run(std::move(d));
        take();  // without workers it ran in place
    }
    if (posed.form != 0) return &posed.parts;
    pending = true;
    return nullptr;
}

// The greybox submeshes by their render child.
void refresh_greyboxes(RayCache& cache, ecs::World& world) {
    std::unordered_map<std::uint64_t, RayCache::Greybox> kept;
    for (const auto& [entity, mesh] : csg::render_meshes(world)) {
        const std::vector<ecs::Entity>& children = csg::render_children(world, entity);
        for (std::size_t i = 0; i < children.size() && i < mesh.mesh->submeshes.size(); ++i) {
            const std::uint64_t id = children[i].id();
            if (const auto it = cache.greyboxes.find(id); it != cache.greyboxes.end() && it->second.version == mesh.version) { kept.emplace(id, std::move(it->second)); continue; }
            RayCache::Greybox g;
            g.version = mesh.version;
            g.tree.part = static_cast<std::uint32_t>(i);
            const std::vector<std::uint32_t>& idx = mesh.mesh->submeshes[i];
            for (std::size_t k = 0; k + 2 < idx.size(); k += 3) {
                Corners t{};
                for (std::size_t c = 0; c < 3; ++c) { const csg::Vec3& p = mesh.mesh->positions[idx[k + c]]; t[c] = {p.x, p.y, p.z}; }
                g.tree.add(t);
            }
            g.tree.build();
            kept.emplace(id, std::move(g));
        }
    }
    cache.greyboxes = std::move(kept);
}

RayCache& ray_cache(Session& s, ecs::World& world) {
    std::unique_ptr<CommandState>& slot = s.command_state("editor.scene_ray");
    if (slot == nullptr) slot = std::make_unique<RayCache>();
    RayCache& cache = static_cast<RayCache&>(*slot);
    if (cache.assets != s.assets_revision()) { cache.assets = s.assets_revision(); cache.drop(&s); }
    refresh_greyboxes(cache, world);
    cache.drop_poses([&world](std::uint64_t id) { return !world.alive(ecs::Entity::from_id(id)); });
    return cache;
}

// The parts an entity draws: none for one that only casts a shadow, none of a part without a material and none the view leaves out.
std::vector<const TriangleTree*> trees_of(Session& s, RayCache& cache, const ecs::World& world, ecs::Entity e, bool wait, bool& pending, bool now = false) {
    if (const auto g = cache.greyboxes.find(e.id()); g != cache.greyboxes.end()) return {&g->second.tree};
    const auto* mr = world.get_read<renderer::MeshRenderer>(e);
    std::vector<const TriangleTree*> out;
    if (mr == nullptr || mr->mesh.id == 0 || mr->shadow_casting_mode == renderer::ShadowCastingMode::ShadowsOnly || mr->weather_cover == renderer::WeatherCover::Only) return out;
    const std::vector<TriangleTree>* parts = tree_of_mesh(s, cache, mr->mesh.id, wait, pending);
    if (parts != nullptr) {
        bool reads = false;
        const std::vector<TriangleTree>* const posed = posed_trees(s, cache, world, e, mr->mesh.id, wait, now, reads);
        if (reads) { pending = true; return out; }
        if (posed != nullptr) parts = posed;
    }
    const renderer::Renderer* const r = scene_view(s).renderer();
    for (std::size_t i = 0; parts != nullptr && i < parts->size(); ++i)
        if (renderer::material_of(*mr, i) != 0 && (r == nullptr || !r->is_part_held(world.id(), e.id(), i))) out.push_back(&(*parts)[i]);
    return out;
}

// The columns of an instance's matrix and its inverse, in double: a ray goes into the mesh's space, a normal comes back.
using trace::Placed;
Placed placed_at(const float* m, const schema::Vec3& origin) { return Placed(m, {static_cast<double>(origin.x), static_cast<double>(origin.y), static_cast<double>(origin.z)}); }

}  // namespace

namespace {

// True when any layer of `chunk` is activated (resident) in the streamed world.
bool chunk_resident(const StreamedWorld& sw, std::uint32_t chunk) {
    if (chunk == streaming::kNoChunk || chunk >= sw.index.chunk_count()) return false;
    const std::uint32_t layers = sw.index.unit_layers(), chunks = sw.index.chunk_count();
    for (std::uint32_t l = 0; l < layers; ++l)
        if (sw.residency.activated(l * chunks + chunk)) return true;
    return false;
}

// Maps a Transform-local point into the streamed world's authored GridFrame.
core::Vec3d to_grid(const ecs::World& world, const scene::GridFrame& grid, double x, double y, double z) noexcept {
    if (scene::find_scene_origin(world) == nullptr) return {x, y, z};
    return grid.from_local({static_cast<float>(x), static_cast<float>(y), static_cast<float>(z)});
}

// True when a local point lies inside a resident chunk of the streamed world.
bool point_resident(const StreamedWorld& sw, const ecs::World& world, const scene::GridFrame& grid, double x, double y, double z) {
    const core::Vec3d a = to_grid(world, grid, x, y, z);
    const std::uint32_t at = sw.index.locate(a.x, a.y, a.z);
    if (at != streaming::kNoChunk) return chunk_resident(sw, at);
    if (sw.index.grid().nx > 0 && sw.index.grid().nz > 0) {
        bool outlier = false;
        return chunk_resident(sw, streaming::owning_cell(sw.index.grid(), a.x, a.z, outlier));
    }
    return true;
}

// Resident-only snap filter: skips ChunkStandIn, inactive chunk units, and far world-document meshes outside resident chunks.
bool instance_resident(const StreamedWorld& sw, const ecs::World& world, const scene::GridFrame& grid, ecs::Entity e, const double lo[3], const double hi[3], bool& chunk_owned) {
    chunk_owned = false;
    ecs::Entity cur = e;
    for (int hops = 0; hops < 64 && cur.valid() && world.alive(cur); ++hops) {
        if (world.has<streaming::ChunkStandIn>(cur)) return false;
        if (const auto* o = world.get_read<scene::SceneOwner>(cur); o != nullptr && (o->scene & scene::kChunkOwnerBase) != 0) {
            const std::uint32_t unit = o->scene & ~scene::kChunkOwnerBase;
            chunk_owned = true;
            return unit < sw.index.unit_count() && sw.residency.activated(unit);
        }
        cur = ecs::parent_of(world, cur);
    }
    double alo[3] = {lo[0], lo[1], lo[2]}, ahi[3] = {hi[0], hi[1], hi[2]};
    if (scene::find_scene_origin(world) != nullptr) {
        alo[0] = alo[1] = alo[2] = std::numeric_limits<double>::infinity();
        ahi[0] = ahi[1] = ahi[2] = -std::numeric_limits<double>::infinity();
        for (int m = 0; m < 8; ++m) {
            const core::Vec3d a = grid.from_local({static_cast<float>((m & 1) ? hi[0] : lo[0]), static_cast<float>((m & 2) ? hi[1] : lo[1]), static_cast<float>((m & 4) ? hi[2] : lo[2])});
            alo[0] = std::min(alo[0], a.x); ahi[0] = std::max(ahi[0], a.x);
            alo[1] = std::min(alo[1], a.y); ahi[1] = std::max(ahi[1], a.y);
            alo[2] = std::min(alo[2], a.z); ahi[2] = std::max(ahi[2], a.z);
        }
    }
    const streaming::GridLookup& g = sw.index.grid();
    bool any_chunk = false;
    if (g.nx > 0 && g.nz > 0) {
        any_chunk = true;
        const std::int64_t x0 = std::clamp<std::int64_t>(g.unbounded(alo[0], g.origin_x), 0, g.nx - 1);
        const std::int64_t x1 = std::clamp<std::int64_t>(g.unbounded(ahi[0], g.origin_x), 0, g.nx - 1);
        const std::int64_t z0 = std::clamp<std::int64_t>(g.unbounded(alo[2], g.origin_z), 0, g.nz - 1);
        const std::int64_t z1 = std::clamp<std::int64_t>(g.unbounded(ahi[2], g.origin_z), 0, g.nz - 1);
        const std::uint64_t span = static_cast<std::uint64_t>(x1 - x0 + 1) * static_cast<std::uint64_t>(z1 - z0 + 1);
        if (span <= 64) {
            for (std::int64_t z = z0; z <= z1; ++z)
                for (std::int64_t x = x0; x <= x1; ++x)
                    if (chunk_resident(sw, sw.index.chunk_at(static_cast<std::int32_t>(x), static_cast<std::int32_t>(z)))) return true;
        } else {
            for (std::uint32_t c = 0; c < sw.index.grid_chunk_count(); ++c) {
                if (!chunk_resident(sw, c)) continue;
                const streaming::ChunkRecord& rec = sw.index.record(c);
                if (static_cast<std::int64_t>(rec.x) >= x0 && static_cast<std::int64_t>(rec.x) <= x1 &&
                    static_cast<std::int64_t>(rec.z) >= z0 && static_cast<std::int64_t>(rec.z) <= z1) return true;
            }
        }
    }
    for (std::uint32_t c = sw.index.grid_chunk_count(); c < sw.index.chunk_count(); ++c) {
        any_chunk = true;
        if (!chunk_resident(sw, c)) continue;
        const streaming::ChunkRecord& rec = sw.index.record(c);
        if (ahi[0] >= static_cast<double>(rec.min[0]) && alo[0] <= static_cast<double>(rec.max[0]) && ahi[1] >= static_cast<double>(rec.min[1]) && alo[1] <= static_cast<double>(rec.max[1]) && ahi[2] >= static_cast<double>(rec.min[2]) && alo[2] <= static_cast<double>(rec.max[2])) return true;
    }
    return !any_chunk;
}

bool nearest_surface(Session& s, const schema::Vec3& origin, const schema::Vec3& direction, float reach, std::span<const std::uint64_t> skip, SurfaceHit& hit, bool wait, bool as_drawn, const LeftOut* left_out, bool pose_now) {
    SceneView& view = scene_view(s);
    ecs::World* world = view.shown_world();
    const D3 o{static_cast<double>(origin.x), static_cast<double>(origin.y), static_cast<double>(origin.z)};
    D3 d{static_cast<double>(direction.x), static_cast<double>(direction.y), static_cast<double>(direction.z)};
    const double length = std::sqrt(dot(d, d));
    if (world == nullptr || !(length > 0) || !(reach > 0)) return false;
    d = {d.x / length, d.y / length, d.z / length};
    double best = static_cast<double>(reach);
    D3 normal{0, 1, 0};
    Met place;
    bool any = false, pending = false;  // pending: the nearest hit is a box whose mesh is on the way
    std::uint64_t entity = 0;
    const scene::GridFrame grid(*world);
    if (const renderer::Renderer* r = view.renderer(); r != nullptr) {
        RayCache& cache = ray_cache(s, *world);
        const schema::Vec3 ro = r->render_origin();
        const PlacedInstances instances = view.placed(as_drawn);
        for (std::uint32_t i = 0; i < static_cast<std::uint32_t>(instances.size()); ++i) {
            const PlacedInstance gi = instances[i];
            if (!(gi.bounds_min[0] <= gi.bounds_max[0])) continue;
            double t0 = 0, t1 = best;
            const double from[3] = {o.x - static_cast<double>(ro.x), o.y - static_cast<double>(ro.y), o.z - static_cast<double>(ro.z)}, dir[3] = {d.x, d.y, d.z};
            bool meets = true;
            for (int c = 0; c < 3 && meets; ++c) {
                const double lo = static_cast<double>(gi.bounds_min[c]) - 1e-3, hi = static_cast<double>(gi.bounds_max[c]) + 1e-3;
                if (dir[c] == 0) { meets = from[c] >= lo && from[c] <= hi; continue; }
                double a = (lo - from[c]) / dir[c], b = (hi - from[c]) / dir[c];
                if (a > b) std::swap(a, b);
                t0 = std::max(t0, a);
                t1 = std::min(t1, b);
                meets = t0 <= t1;
            }
            if (!meets) continue;
            const std::uint64_t id = gi.entity;
            const ecs::Entity e = ecs::Entity::from_id(id);
            if (id == 0 || !world->alive(e) || std::binary_search(skip.begin(), skip.end(), id) || r->is_entity_held(world->id(), id)) continue;
            if (left_out != nullptr && *left_out && (*left_out)(id)) continue;
            bool billboard = false;
            if (as_drawn) {
                if (const auto* group = world->get_read<renderer::LodGroup>(e))
                    billboard = r->lod_choice(id, world->id()).drawn == group->levels.size();
            }
            if (const auto* lod = world->get_read<renderer::LodMember>(e); lod && !billboard) {
                if (!as_drawn && lod->level != 0) continue;
                if (as_drawn) {
                    const auto choice = r->lod_choice(lod->group.id, world->id());
                    if (choice.wanted != 0xFFFFFFFFu && lod->level != choice.drawn) continue;
                }
            }
            const StreamedWorld* sw = view.streamed();
            bool chunk_owned = false;
            if (sw != nullptr) {
                const double wlo[3] = {static_cast<double>(gi.bounds_min[0]) + static_cast<double>(ro.x), static_cast<double>(gi.bounds_min[1]) + static_cast<double>(ro.y), static_cast<double>(gi.bounds_min[2]) + static_cast<double>(ro.z)};
                const double whi[3] = {static_cast<double>(gi.bounds_max[0]) + static_cast<double>(ro.x), static_cast<double>(gi.bounds_max[1]) + static_cast<double>(ro.y), static_cast<double>(gi.bounds_max[2]) + static_cast<double>(ro.z)};
                if (!instance_resident(*sw, *world, grid, e, wlo, whi, chunk_owned)) continue;
            }
            if (billboard) {
                // Pick the camera-facing quad through its centre. The depth query rejects transparent pixels.
                const D3 centre{(static_cast<double>(gi.bounds_min[0]) + static_cast<double>(gi.bounds_max[0])) * 0.5 - from[0],
                                (static_cast<double>(gi.bounds_min[1]) + static_cast<double>(gi.bounds_max[1])) * 0.5 - from[1],
                                (static_cast<double>(gi.bounds_min[2]) + static_cast<double>(gi.bounds_max[2])) * 0.5 - from[2]};
                const double at = dot(centre, d);
                if (at <= 0 || at < t0 || at > t1 || at >= best) continue;
                if (sw && !chunk_owned && !point_resident(*sw, *world, grid, o.x + d.x * at, o.y + d.y * at, o.z + d.z * at)) continue;
                best = at;
                normal = {-d.x, -d.y, -d.z};
                entity = id;
                place = {};
                any = true;
                pending = false;
                continue;
            }
            bool coming = false;
            const std::vector<const TriangleTree*> trees = trees_of(s, cache, *world, e, wait, coming, pose_now);
            if (coming && t0 <= 0) hit.around = true;
            if (coming && t0 > 0 && (sw == nullptr || chunk_owned || point_resident(*sw, *world, grid, o.x + d.x * t0, o.y + d.y * t0, o.z + d.z * t0))) {
                // the side of the box the ray enters through
                best = t0;
                const D3 at{from[0] + d.x * t0, from[1] + d.y * t0, from[2] + d.z * t0};
                const double p[3] = {at.x, at.y, at.z};
                double side[3] = {0, 0, 0}, nearest = std::numeric_limits<double>::infinity();
                for (int c = 0; c < 3; ++c)
                    for (const double face : {static_cast<double>(gi.bounds_min[c]) - 1e-3, static_cast<double>(gi.bounds_max[c]) + 1e-3})
                        if (std::fabs(p[c] - face) < nearest) { nearest = std::fabs(p[c] - face); side[0] = side[1] = side[2] = 0; side[c] = face < static_cast<double>(gi.bounds_min[c]) ? -1 : 1; }
                normal = {side[0], side[1], side[2]};
                entity = id;
                any = pending = true;
            }
            if (trees.empty()) continue;
            const Placed m = placed_at(gi.world, ro);
            Met n;
            double candidate = best;
            bool met = false;
            if (m.ok) for (const TriangleTree* tree : trees) met = tree->hit(m.into(o - m.at), m.into(d), candidate, n) || met;
            if (!met) continue;
            if (sw != nullptr && !chunk_owned && !point_resident(*sw, *world, grid, o.x + d.x * candidate, o.y + d.y * candidate, o.z + d.z * candidate)) continue;
            best = candidate;
            normal = m.normal(n.normal);
            place = n;
            entity = id;
            any = true;
            pending = false;
        }
    }
    {
        const StreamedWorld* sw = view.streamed();
        physics::QueryFilter statics;
        statics.kinematics = statics.dynamics = statics.triggers = false;
        for (const physics::Hit& h : physics::raycast_all(*world, origin, schema::Vec3{static_cast<float>(d.x), static_cast<float>(d.y), static_cast<float>(d.z)}, static_cast<float>(best), statics)) {
            if (static_cast<double>(h.distance) >= best || !physics::is_terrain_hit(*world, h)) continue;
            if (sw != nullptr) {
                const bool resident = h.chunk != streaming::kNoChunk ? chunk_resident(*sw, h.chunk) : point_resident(*sw, *world, grid, static_cast<double>(h.point.x), static_cast<double>(h.point.y), static_cast<double>(h.point.z));
                if (!resident) continue;
            }
            best = static_cast<double>(h.distance);
            normal = {static_cast<double>(h.normal.x), static_cast<double>(h.normal.y), static_cast<double>(h.normal.z)};
            entity = 0;
            any = true;
            pending = false;
        }
    }
    if (!any) return false;
    double n = std::sqrt(dot(normal, normal));
    if (dot(normal, d) > 0) n = -n;
    hit.distance = static_cast<float>(best);
    hit.point = {static_cast<float>(o.x + d.x * best), static_cast<float>(o.y + d.y * best), static_cast<float>(o.z + d.z * best)};
    hit.normal = n != 0 ? schema::Vec3{static_cast<float>(normal.x / n), static_cast<float>(normal.y / n), static_cast<float>(normal.z / n)} : schema::Vec3{0, 1, 0};
    hit.entity = entity;
    hit.pending = pending;
    const bool known = entity != 0 && !pending;
    hit.part = known ? place.part : 0;
    hit.triangle = known ? place.source : 0;
    hit.weights = known ? std::array<float, 3>{static_cast<float>(1 - place.u - place.v), static_cast<float>(place.u), static_cast<float>(place.v)} : std::array<float, 3>{1, 0, 0};
    return true;
}
}  // namespace

bool surface_ray(Session& s, const schema::Vec3& origin, const schema::Vec3& direction, float reach, std::span<const std::uint64_t> skip, SurfaceHit& hit, bool wait, bool as_drawn, const LeftOut* left_out, bool pose_now) {
    JAGE_PROFILE_ZONE("editor.ray", "editor");
    SceneView& view = scene_view(s);
    const float length = std::sqrt(direction.x * direction.x + direction.y * direction.y + direction.z * direction.z);
    if (!(length > 0)) return false;
    const schema::Vec3 d{direction.x / length, direction.y / length, direction.z / length};
    // a surface the frame shows something behind of is none a person sees: the hole of a leaf, a part its shader cuts away
    float gone = 0;
    hit.around = false;
    for (int through = 0; through < 64 && gone < reach; ++through) {
        const schema::Vec3 from{origin.x + d.x * gone, origin.y + d.y * gone, origin.z + d.z * gone};
        if (!nearest_surface(s, from, d, reach - gone, skip, hit, wait, as_drawn, left_out, pose_now)) return false;
        hit.distance += gone;
        if (hit.entity == 0 || hit.pending || (!as_drawn && view.drawn_elsewhere(hit.entity)) || !view.sees_past(hit.point, hit.entity)) return true;
        if (!as_drawn && view.shown_world()->get_read<renderer::LodMember>(ecs::Entity::from_id(hit.entity))) return true;
        gone = hit.distance + std::max(0.001f, hit.distance * 1e-5f);
    }
    return false;
}

bool mesh_place(Session& s, const SurfaceHit& hit, MeshPlace& out, bool wait) {
    out = {};
    SceneView& view = scene_view(s);
    const ecs::World* const world = view.shown_world();
    const ecs::Entity e = ecs::Entity::from_id(hit.entity);
    if (world == nullptr || hit.entity == 0 || hit.pending || !world->alive(e)) return false;
    out.part = hit.part;
    out.triangle = hit.triangle;
    out.weights = hit.weights;
    out.object = view.owner_of(hit.entity);
    const auto* mr = world->get_read<renderer::MeshRenderer>(e);
    RayCache& cache = ray_cache(s, *view.shown_world());
    if (cache.greyboxes.contains(hit.entity) || mr == nullptr || mr->mesh.id == 0) {
        const scene::Mat4 into = scene::world_of(*world, e).inverse();
        out.rest = into.transform_point(hit.point);
        const schema::Vec3 tip = into.transform_point({hit.point.x + hit.normal.x, hit.point.y + hit.normal.y, hit.point.z + hit.normal.z});
        out.rest_normal = scene::normalize({tip.x - out.rest.x, tip.y - out.rest.y, tip.z - out.rest.z});
        return true;
    }
    out.mesh = mr->mesh.id;
    const std::shared_ptr<const MeshShape> shape = shape_of_mesh(s, cache, out.mesh, wait, out.pending);
    if (shape == nullptr || hit.part >= shape->parts.size()) return false;
    const assets::MeshPrimitive& p = shape->parts[hit.part];
    if (hit.triangle * std::size_t{3} + 2 >= p.indices.size()) return false;
    std::array<D3, 3> at;
    for (std::size_t k = 0; k < 3; ++k) {
        const std::uint32_t v = p.indices[hit.triangle * std::size_t{3} + k];
        if (v >= p.positions.size()) return false;
        at[k] = {static_cast<double>(p.positions[v].x), static_cast<double>(p.positions[v].y), static_cast<double>(p.positions[v].z)};
        const float w = hit.weights[k];
        out.rest.x += p.positions[v].x * w; out.rest.y += p.positions[v].y * w; out.rest.z += p.positions[v].z * w;
        if (v < p.uv0.size()) { out.uv[0] += p.uv0[v].x * w; out.uv[1] += p.uv0[v].y * w; }
    }
    const D3 n = cross(at[1] - at[0], at[2] - at[0]);
    if (const double length = std::sqrt(dot(n, n)); length > 0) out.rest_normal = {static_cast<float>(n.x / length), static_cast<float>(n.y / length), static_cast<float>(n.z / length)};
    return true;
}

namespace {
// Whether a triangle meets a box: the separating axes of both (Akenine-Moeller).
bool meets_box(const std::array<D3, 3>& t, const D3& lo, const D3& hi) {
    const D3 mid{(lo.x + hi.x) / 2, (lo.y + hi.y) / 2, (lo.z + hi.z) / 2}, half{(hi.x - lo.x) / 2, (hi.y - lo.y) / 2, (hi.z - lo.z) / 2};
    const std::array<D3, 3> v{t[0] - mid, t[1] - mid, t[2] - mid};
    const std::array<D3, 3> e{v[1] - v[0], v[2] - v[1], v[0] - v[2]};
    const auto apart = [&](D3 axis) {
        const double a = dot(v[0], axis), b = dot(v[1], axis), c = dot(v[2], axis);
        const double reach = half.x * std::fabs(axis.x) + half.y * std::fabs(axis.y) + half.z * std::fabs(axis.z);
        return std::min({a, b, c}) > reach || std::max({a, b, c}) < -reach;
    };
    for (const D3 axis : {D3{1, 0, 0}, D3{0, 1, 0}, D3{0, 0, 1}}) {
        if (apart(axis)) return false;
        for (const D3& side : e) if (apart(cross(axis, side))) return false;
    }
    return !apart(cross(e[0], e[1]));
}

// The terrain's cells under a box, each two triangles whose corners a ray of its own sets on the ground.
template <typename Take>
void terrain_in_box(Session& s, ecs::World& world, const D3& lo, const D3& hi, const Take& take) {
    const StreamedWorld* w = scene_view(s).streamed();
    if (w == nullptr || w->terrain_block.samples < 2) return;
    const streaming::GridLookup& g = w->index.grid();
    const double step = g.cell / static_cast<double>(w->terrain_block.samples - 1);
    if (!(step > 0)) return;
    const bool shifted = scene::find_scene_origin(world) != nullptr;
    const scene::GridFrame grid(world);
    D3 alo = lo, ahi = hi;
    if (shifted) {
        alo = {std::numeric_limits<double>::infinity(), std::numeric_limits<double>::infinity(), std::numeric_limits<double>::infinity()};
        ahi = {-alo.x, -alo.y, -alo.z};
        for (int m = 0; m < 8; ++m) {
            const core::Vec3d a = grid.from_local({static_cast<float>((m & 1) ? hi.x : lo.x), static_cast<float>((m & 2) ? hi.y : lo.y), static_cast<float>((m & 4) ? hi.z : lo.z)});
            alo.x = std::min(alo.x, a.x); ahi.x = std::max(ahi.x, a.x);
            alo.y = std::min(alo.y, a.y); ahi.y = std::max(ahi.y, a.y);
            alo.z = std::min(alo.z, a.z); ahi.z = std::max(ahi.z, a.z);
        }
    }
    const double x0 = std::floor((alo.x - g.origin_x) / step), z0 = std::floor((alo.z - g.origin_z) / step);
    const double wide_x = std::ceil((ahi.x - g.origin_x) / step) - x0, wide_z = std::ceil((ahi.z - g.origin_z) / step) - z0;
    constexpr double kMost = 1024;  // samples a side: a box is a tool's surroundings, never a world
    const auto nx = static_cast<std::size_t>(std::clamp(wide_x, 1.0, kMost)) + 1, nz = static_cast<std::size_t>(std::clamp(wide_z, 1.0, kMost)) + 1;
    physics::QueryFilter statics;
    statics.kinematics = statics.dynamics = statics.triggers = false;
    const double rise = step * 8, top_y = ahi.y + rise, bot_y = alo.y - rise, length = top_y - bot_y;
    std::vector<std::pair<bool, D3>> at(nx * nz);
    for (std::size_t z = 0; z < nz; ++z)
        for (std::size_t x = 0; x < nx; ++x) {
            const double ax = g.origin_x + (x0 + static_cast<double>(x)) * step;
            const double az = g.origin_z + (z0 + static_cast<double>(z)) * step;
            schema::Vec3 orig{static_cast<float>(ax), static_cast<float>(top_y), static_cast<float>(az)};
            schema::Vec3 dir{0, -1, 0};
            float ray_len = static_cast<float>(length);
            if (shifted) {
                orig = scene::to_local(world, grid.to_world({ax, top_y, az}));
                const schema::Vec3 end = scene::to_local(world, grid.to_world({ax, bot_y, az}));
                const D3 span{static_cast<double>(end.x) - static_cast<double>(orig.x), static_cast<double>(end.y) - static_cast<double>(orig.y), static_cast<double>(end.z) - static_cast<double>(orig.z)};
                const double dlen = std::sqrt(dot(span, span));
                if (!(dlen > 0)) continue;
                dir = {static_cast<float>(span.x / dlen), static_cast<float>(span.y / dlen), static_cast<float>(span.z / dlen)};
                ray_len = static_cast<float>(dlen);
            }
            for (const physics::Hit& h : physics::raycast_all(world, orig, dir, ray_len, statics))
                if (physics::is_terrain_hit(world, h)) {
                    at[z * nx + x] = {true, shifted ? D3{static_cast<double>(h.point.x), static_cast<double>(h.point.y), static_cast<double>(h.point.z)} : D3{ax, static_cast<double>(h.point.y), az}};
                    break;
                }
        }
    for (std::size_t z = 0; z + 1 < nz; ++z)
        for (std::size_t x = 0; x + 1 < nx; ++x) {
            const auto &a = at[z * nx + x], &b = at[z * nx + x + 1], &c = at[(z + 1) * nx + x], &d = at[(z + 1) * nx + x + 1];
            if (a.first && b.first && c.first) take(std::array<D3, 3>{a.second, c.second, b.second});
            if (b.first && c.first && d.first) take(std::array<D3, 3>{b.second, c.second, d.second});
        }
}
}  // namespace

TriangleAnswer triangles_in_box(Session& s, const TriangleQuery& query, std::span<SurfaceTriangle> out) {
    JAGE_PROFILE_ZONE("editor.ray.box", "editor");
    TriangleAnswer answer;
    SceneView& view = scene_view(s);
    ecs::World* world = view.shown_world();
    const D3 lo{static_cast<double>(query.lo.x), static_cast<double>(query.lo.y), static_cast<double>(query.lo.z)};
    const D3 hi{static_cast<double>(query.hi.x), static_cast<double>(query.hi.y), static_cast<double>(query.hi.z)};
    if (world == nullptr || !(lo.x <= hi.x && lo.y <= hi.y && lo.z <= hi.z)) return answer;
    const auto take = [&](const std::array<D3, 3>& t, std::uint64_t entity, std::uint8_t flags) {
        if (!meets_box(t, lo, hi)) return;
        const std::size_t at = answer.total++;
        if (at < query.first || at - query.first >= out.size()) return;
        const auto narrow = [](const D3& p) { return schema::Vec3{static_cast<float>(p.x), static_cast<float>(p.y), static_cast<float>(p.z)}; };
        out[at - query.first] = {narrow(t[0]), narrow(t[1]), narrow(t[2]), entity, flags};
        ++answer.written;
    };
    const scene::GridFrame grid(*world);
    if (const renderer::Renderer* r = view.renderer(); r != nullptr) {
        RayCache& cache = ray_cache(s, *world);
        const schema::Vec3 ro = r->render_origin();
        const PlacedInstances instances = view.placed();
        // an entity draws one instance per material: its first one stands for it, in the order of the ids, so pages fit together
        std::vector<std::pair<std::uint64_t, std::uint32_t>> met;
        for (std::uint32_t i = 0; i < static_cast<std::uint32_t>(instances.size()); ++i) {
            const PlacedInstance gi = instances[i];
            if (!(gi.bounds_min[0] <= gi.bounds_max[0])) continue;
            const double origin[3] = {static_cast<double>(ro.x), static_cast<double>(ro.y), static_cast<double>(ro.z)};
            const double box_lo[3] = {lo.x, lo.y, lo.z}, box_hi[3] = {hi.x, hi.y, hi.z};
            double wlo[3], whi[3];
            bool apart = false;
            for (int c = 0; c < 3; ++c) {
                wlo[c] = static_cast<double>(gi.bounds_min[c]) + origin[c] - 1e-3;
                whi[c] = static_cast<double>(gi.bounds_max[c]) + origin[c] + 1e-3;
                apart = apart || wlo[c] > box_hi[c] || whi[c] < box_lo[c];
            }
            if (apart) continue;
            const std::uint64_t id = gi.entity;
            const ecs::Entity e = ecs::Entity::from_id(id);
            if (id == 0 || !world->alive(e) || r->is_entity_held(world->id(), id)) continue;
            if (std::binary_search(query.skip.begin(), query.skip.end(), id)) continue;
            if (!query.only.empty() && !std::binary_search(query.only.begin(), query.only.end(), id)) continue;
            if (const auto* lod = world->get_read<renderer::LodMember>(e); lod && lod->level != 0) continue;
            bool chunk_owned = false;
            if (const StreamedWorld* sw = view.streamed(); sw != nullptr && !instance_resident(*sw, *world, grid, e, wlo, whi, chunk_owned)) continue;
            met.emplace_back(id, i);
        }
        std::sort(met.begin(), met.end());
        met.erase(std::unique(met.begin(), met.end(), [](const auto& a, const auto& b) { return a.first == b.first; }), met.end());
        for (const auto& [id, i] : met) {
            const ecs::Entity e = ecs::Entity::from_id(id);
            const Placed m = placed_at(instances[i].world, ro);
            if (!m.ok) continue;
            bool coming = false;
            const std::vector<const TriangleTree*> trees = trees_of(s, cache, *world, e, query.wait, coming);
            answer.pending = answer.pending || coming;
            // the box in the mesh's space
            std::array<float, 3> into_lo{}, into_hi{};
            for (int k = 0; k < 8; ++k) {
                const D3 p = m.into(D3{(k & 1) != 0 ? hi.x : lo.x, (k & 2) != 0 ? hi.y : lo.y, (k & 4) != 0 ? hi.z : lo.z} - m.at);
                const float q[3] = {static_cast<float>(p.x), static_cast<float>(p.y), static_cast<float>(p.z)};
                for (std::size_t c = 0; c < 3; ++c) { into_lo[c] = k == 0 ? q[c] : std::min(into_lo[c], q[c]); into_hi[c] = k == 0 ? q[c] : std::max(into_hi[c], q[c]); }
            }
            const bool mirrored = dot(m.x, cross(m.y, m.z)) < 0;
            const std::uint8_t still = world->has<physics::RigidBody>(e) ? std::uint8_t{0} : SurfaceTriangle::kStatic;
            const auto* mr = world->get_read<renderer::MeshRenderer>(e);
            std::size_t slot = 0;
            for (const TriangleTree* tree : trees) {
                while (trees.size() > 1 && mr != nullptr && renderer::material_of(*mr, slot) == 0 && slot < 64) ++slot;
                std::uint8_t flags = still;
                if (const std::uint32_t handle = mr != nullptr ? r->bound_material(renderer::material_of(*mr, slot)) : renderer::MaterialStore::kNoMaterial; handle != renderer::MaterialStore::kNoMaterial) {
                    const renderer::MaterialStore& materials = const_cast<renderer::Renderer*>(r)->materials();
                    if (materials.double_sided(handle)) flags |= SurfaceTriangle::kTwoSided;
                    const renderer::GpuMaterial* record = materials.record(handle);
                    if (materials.transparent(handle) || (record != nullptr && (record->flags & renderer::kAlphaClip) != 0)) flags |= SurfaceTriangle::kSeeThrough;
                }
                ++slot;
                tree->in_box(into_lo, into_hi, [&](const Corners& t) {
                    std::array<D3, 3> w{m.out(wide(t[0])), m.out(wide(t[1])), m.out(wide(t[2]))};
                    if (mirrored) std::swap(w[1], w[2]);
                    take(w, id, flags);
                });
            }
        }
    }
    if (query.only.empty()) terrain_in_box(s, *world, lo, hi, [&](const std::array<D3, 3>& t) { take(t, 0, SurfaceTriangle::kTerrain | SurfaceTriangle::kStatic); });
    return answer;
}

bool draws_foliage(Session& s, std::uint64_t entity) {
    SceneView& view = scene_view(s);
    ecs::World* world = view.shown_world();
    renderer::Renderer* r = view.renderer();
    const ecs::Entity e = ecs::Entity::from_id(entity);
    if (world == nullptr || r == nullptr || entity == 0 || !world->alive(e)) return false;
    const auto* mr = world->get_read<renderer::MeshRenderer>(e);
    if (mr == nullptr) return false;
    for (std::size_t slot = 0; slot < std::min<std::size_t>(renderer::material_count(*mr), 64); ++slot) {
        const std::uint32_t handle = r->bound_material(renderer::material_of(*mr, slot));
        if (handle == renderer::MaterialStore::kNoMaterial) continue;
        const renderer::GpuMaterial* record = r->materials().record(handle);
        if (r->materials().transparent(handle) || (record != nullptr && (record->flags & renderer::kAlphaClip) != 0)) return true;
    }
    return false;
}

void build_drawn_map(Session& s, EntityDrawnMap& out) {
    out.bounds_by_world.clear();
    out.world_by_stable.clear();
    SceneView& view = scene_view(s);
    if (!s.playing() && view.streamed() == nullptr && view.renderer() == nullptr) {
        std::string sync_err;
        (void)edit_mirror(s).sync(sync_err);
    }
    if (const renderer::Renderer* r = view.renderer(); r != nullptr) {
        const schema::Vec3 ro = r->render_origin();
        const float o[3] = {ro.x, ro.y, ro.z};
        const PlacedInstances instances = view.placed();
        out.bounds_by_world.reserve(instances.size());
        for (std::uint32_t i = 0; i < static_cast<std::uint32_t>(instances.size()); ++i) {
            const PlacedInstance gi = instances[i];
            if (!(gi.bounds_min[0] <= gi.bounds_max[0])) continue;
            const std::uint64_t id = gi.entity;
            if (id == 0) continue;
            auto [it, inserted] = out.bounds_by_world.emplace(id, std::array<float, 6>{
                gi.bounds_min[0] + o[0], gi.bounds_min[1] + o[1], gi.bounds_min[2] + o[2],
                gi.bounds_max[0] + o[0], gi.bounds_max[1] + o[1], gi.bounds_max[2] + o[2]});
            if (!inserted) {
                for (std::size_t c = 0; c < 3; ++c) {
                    it->second[c] = std::min(it->second[c], gi.bounds_min[c] + o[c]);
                    it->second[c + 3] = std::max(it->second[c + 3], gi.bounds_max[c] + o[c]);
                }
            }
        }
    }
    if (view.streamed() != nullptr) {
        if (ecs::World* world = view.shown_world(); world != nullptr) {
            ecs::Query q(*world, ecs::QueryDesc{{ecs::type_id<ecs::StableId>()}, {}, {}, {}, false});
            for (ecs::ChunkView& v : q.chunks()) {
                const auto stables = v.get_read<ecs::StableId>();
                for (std::uint32_t row = 0; row < v.count; ++row) {
                    if (stables[row].value != 0) out.world_by_stable.emplace(stables[row].value, v.entities()[row].id());
                }
            }
        }
    }
}

bool lookup_drawn_bounds(Session& s, const scene::Document& doc, const EntityDrawnMap& map,
                         std::span<const scene::LocalId> ids, float lo[3], float hi[3],
                         std::vector<std::uint64_t>* world_ids) {
    bool any = false;
    for (int c = 0; c < 3; ++c) { lo[c] = 1e30f; hi[c] = -1e30f; }
    SceneView& view = scene_view(s);
    ecs::World* world = view.shown_world();
    if (world == nullptr) return false;
    const bool streamed = view.streamed() != nullptr;
    EditMirror* mirror = (!s.playing() && !streamed) ? &edit_mirror(s) : nullptr;
    std::vector<ecs::Entity> walk;
    walk.reserve(ids.size());
    for (const scene::LocalId id : ids) {
        const scene::Entity* e = doc.find(id);
        if (e == nullptr) continue;
        ecs::Entity we{};
        if (s.playing()) {
            we = s.play_entity(id);
        } else if (streamed) {
            if (const auto it = map.world_by_stable.find(e->stable); it != map.world_by_stable.end()) we = ecs::Entity::from_id(it->second);
        } else if (mirror != nullptr) {
            we = mirror->entity(id);
        }
        if (we.valid()) walk.push_back(we);
    }
    while (!walk.empty()) {
        const ecs::Entity e = walk.back();
        walk.pop_back();
        if (!world->alive(e)) continue;
        if (world_ids != nullptr) world_ids->push_back(e.id());
        if (const auto it = map.bounds_by_world.find(e.id()); it != map.bounds_by_world.end()) {
            any = true;
            for (int c = 0; c < 3; ++c) {
                lo[c] = std::min(lo[c], it->second[static_cast<std::size_t>(c)]);
                hi[c] = std::max(hi[c], it->second[static_cast<std::size_t>(c + 3)]);
            }
        }
        for (const schema::EntityRef c : ecs::children_of(*world, e)) walk.push_back(ecs::Entity::from_id(c.id));
    }
    return any;
}

namespace {
struct DropInstance {
    double lo[3] = {0, 0, 0};
    double hi[3] = {0, 0, 0};
    std::uint64_t entity = 0;
    std::vector<const TriangleTree*> trees;
    Placed placed;
    bool coming = false;
    bool chunk_owned = false;
    DropInstance(const float* m, const schema::Vec3& origin) : placed(placed_at(m, origin)) {}
};

struct CellKey {
    std::int64_t x = 0, z = 0;
    bool operator==(const CellKey&) const = default;
};

struct CellHash {
    std::size_t operator()(CellKey k) const noexcept {
        return static_cast<std::size_t>(static_cast<std::uint64_t>(k.x) * 11400714819323198485ull ^
                                        static_cast<std::uint64_t>(k.z) * 14029467366897019727ull);
    }
};

struct LakeSnapshot {
    std::shared_ptr<const water::LakeShape> outline;
    schema::Vec3 position{};
    schema::Quat rotation{};
    schema::Vec3 half{};
    schema::Vec3 normal{0, 1, 0};
    float top = 0;
    std::uint64_t entity = 0;
};

schema::Vec3 quat_rotate(schema::Quat q, schema::Vec3 v) noexcept {
    const float tx = 2.0f * (q.y * v.z - q.z * v.y);
    const float ty = 2.0f * (q.z * v.x - q.x * v.z);
    const float tz = 2.0f * (q.x * v.y - q.y * v.x);
    return {v.x + q.w * tx + (q.y * tz - q.z * ty),
            v.y + q.w * ty + (q.z * tx - q.x * tz),
            v.z + q.w * tz + (q.x * ty - q.y * tx)};
}

schema::Quat quat_conj(schema::Quat q) noexcept { return {-q.x, -q.y, -q.z, q.w}; }
}  // namespace

// A negative cover depth marks a water pixel. Ground patches lie on the terrain, in draw order.
void SceneView::pick_surface(const Camera& camera, std::uint32_t width, std::uint32_t height, std::uint32_t x, std::uint32_t y, float cover, std::vector<std::uint64_t>& hits) {
    if (!renderer_ || camera.mode_2d || !(std::abs(cover) > 0 && std::abs(cover) < 1e29f)) return;
    if (cover > 0 && (!hits.empty() || renderer_->ground_patches().empty())) return;
    ecs::World* world = shown_world();
    if (!world) return;
    const auto locked = marked_entities(s_.edit_marks.locked);
    const auto pickable = [&](std::uint64_t id) {
        return id != 0 && !renderer_->is_entity_held(world->id(), id) && std::find(locked.begin(), locked.end(), id) == locked.end();
    };
    float eye[3], dir[3], right[3], up[3], forward[3];
    view_ray(camera, static_cast<float>(width), static_cast<float>(height), static_cast<float>(x) + 0.5f, static_cast<float>(y) + 0.5f, eye, dir);
    camera_axes(camera, right, up, forward);
    const float t = std::abs(cover) / (dir[0] * forward[0] + dir[1] * forward[1] + dir[2] * forward[2]);
    const schema::Vec3 point{eye[0] + dir[0] * t, eye[1] + dir[1] * t, eye[2] + dir[2] * t};
    if (cover < 0) {
        // The depth already includes the waves. Ask for the lake or river at that place without building an ocean sampler.
        const auto ocean = water::ocean_at(*world, 0, 60, false);
        water::SurfaceSample body;
        const bool local = water::sample_surface(*world, ocean, point, 0, body);
        if (local && pickable(body.surface.id()) && (!ocean.present || std::abs(point.y - body.height) <= std::abs(point.y - ocean.level))) hits = {body.surface.id()};
        else if (ocean.present && pickable(ocean.entity.id())) hits = {ocean.entity.id()};
        return;
    }
    const auto* origin = scene::world_space(*world) == scene::WorldSpace::Flat ? scene::find_scene_origin(*world) : nullptr;
    const double px = double(point.x) + (origin ? origin->ecef.x : 0), pz = double(point.z) + (origin ? origin->ecef.z : 0);
    const auto inside = [px, pz](D3 a, D3 b, D3 c) {
        const auto side = [px, pz](D3 u, D3 v) { return (v.x - u.x) * (pz - u.z) - (v.z - u.z) * (px - u.x); };
        const double ab = side(a, b), bc = side(b, c), ca = side(c, a);
        return (ab + bc + ca != 0) && ((ab >= 0 && bc >= 0 && ca >= 0) || (ab <= 0 && bc <= 0 && ca <= 0));
    };
    const auto edge = [](const renderer::GroundPatchCut& cut, double side) {
        return D3{cut.middle.x + side * double(cut.side.x), 0, cut.middle.z + side * double(cut.side.y)};
    };
    for (const auto& patch : std::views::reverse(renderer_->ground_patches())) {
        if (!pickable(patch.entity)) continue;
        for (std::size_t i = 1; i < patch.cuts.size(); ++i) {
            const auto& a = patch.cuts[i - 1];
            const auto& b = patch.cuts[i];
            if (inside(edge(a, -1), edge(a, 1), edge(b, -1)) || inside(edge(b, -1), edge(a, 1), edge(b, 1))) {
                hits = {patch.entity};
                return;
            }
        }
    }
}

void batch_drop_ground(Session& s, std::span<const std::uint64_t> skip, std::span<const DropQueryItem> items,
                       const DropQueryOptions& options, std::vector<DropQueryResult>& out) {
    JAGE_PROFILE_ZONE("editor.drop.batch", "editor");
    out.assign(items.size(), DropQueryResult{});
    if (items.empty() || !(options.reach > 0)) return;

    SceneView& view = scene_view(s);
    if (!s.playing() && view.streamed() == nullptr && view.renderer() == nullptr) {
        std::string sync_err;
        (void)edit_mirror(s).sync(sync_err);
    }
    ecs::World* world = view.shown_world();
    if (world == nullptr) return;
    const scene::GridFrame grid_frame(*world);

    std::vector<std::uint64_t> skip_all(skip.begin(), skip.end());
    if (options.colliders && !s.playing() && !s.edit_marks.hidden.empty()) {
        std::vector<ecs::Entity> walk;
        ecs::Query q(*world, ecs::QueryDesc{{ecs::type_id<ecs::StableId>()}, {}, {}, {}, false});
        for (ecs::ChunkView& v : q.chunks()) {
            const auto stables = v.get_read<ecs::StableId>();
            for (std::uint32_t row = 0; row < v.count; ++row) {
                if (s.edit_marks.hidden.contains(stables[row].value)) walk.push_back(v.entities()[row]);
            }
        }
        while (!walk.empty()) {
            const ecs::Entity e = walk.back();
            walk.pop_back();
            if (!world->alive(e)) continue;
            skip_all.push_back(e.id());
            for (const schema::EntityRef c : ecs::children_of(*world, e)) walk.push_back(ecs::Entity::from_id(c.id));
        }
    }
    std::sort(skip_all.begin(), skip_all.end());
    skip_all.erase(std::unique(skip_all.begin(), skip_all.end()), skip_all.end());

    if (options.colliders && !s.playing()) physics::sync(*world);

    double sel_lo_x = std::numeric_limits<double>::infinity(), sel_hi_x = -std::numeric_limits<double>::infinity();
    double sel_lo_z = std::numeric_limits<double>::infinity(), sel_hi_z = -std::numeric_limits<double>::infinity();
    bool need_water = false;
    for (const DropQueryItem& it : items) {
        sel_lo_x = std::min(sel_lo_x, static_cast<double>(it.lo[0]));
        sel_hi_x = std::max(sel_hi_x, static_cast<double>(it.hi[0]));
        sel_lo_z = std::min(sel_lo_z, static_cast<double>(it.lo[2]));
        sel_hi_z = std::max(sel_hi_z, static_cast<double>(it.hi[2]));
        if (options.water == WaterDropMode::Surface || (options.water == WaterDropMode::Auto && it.buoyant)) need_water = true;
    }
    sel_lo_x -= 0.1; sel_hi_x += 0.1;
    sel_lo_z -= 0.1; sel_hi_z += 0.1;

    constexpr double kCell = 16.0;
    std::vector<DropInstance> drop_instances;
    std::unordered_map<CellKey, std::vector<std::uint32_t>, CellHash> grid;
    std::vector<std::uint32_t> large_instances;
    if (const renderer::Renderer* r = view.renderer(); r != nullptr) {
        RayCache& cache = ray_cache(s, *world);
        const schema::Vec3 ro = r->render_origin();
        const PlacedInstances instances = view.placed();
        for (std::uint32_t i = 0; i < static_cast<std::uint32_t>(instances.size()); ++i) {
            const PlacedInstance gi = instances[i];
            if (!(gi.bounds_min[0] <= gi.bounds_max[0])) continue;
            const double lo_x = static_cast<double>(gi.bounds_min[0]) + static_cast<double>(ro.x) - 1e-3;
            const double hi_x = static_cast<double>(gi.bounds_max[0]) + static_cast<double>(ro.x) + 1e-3;
            const double lo_z = static_cast<double>(gi.bounds_min[2]) + static_cast<double>(ro.z) - 1e-3;
            const double hi_z = static_cast<double>(gi.bounds_max[2]) + static_cast<double>(ro.z) + 1e-3;
            if (hi_x < sel_lo_x || lo_x > sel_hi_x || hi_z < sel_lo_z || lo_z > sel_hi_z) continue;
            const std::uint64_t id = gi.entity;
            const ecs::Entity e = ecs::Entity::from_id(id);
            if (id == 0 || !world->alive(e) || std::binary_search(skip_all.begin(), skip_all.end(), id) || r->is_entity_held(world->id(), id)) continue;
            if (options.left_out && options.left_out(id)) continue;
            if (const auto* lod = world->get_read<renderer::LodMember>(e); lod && lod->level != 0) continue;
            bool chunk_owned = false;
            const double lo_y = static_cast<double>(gi.bounds_min[1]) + static_cast<double>(ro.y) - 1e-3;
            const double hi_y = static_cast<double>(gi.bounds_max[1]) + static_cast<double>(ro.y) + 1e-3;
            if (const StreamedWorld* sw = view.streamed(); sw != nullptr) {
                const double wlo[3] = {lo_x, lo_y, lo_z}, whi[3] = {hi_x, hi_y, hi_z};
                if (!instance_resident(*sw, *world, grid_frame, e, wlo, whi, chunk_owned)) continue;
            }
            bool coming = false;
            std::vector<const TriangleTree*> trees = trees_of(s, cache, *world, e, options.wait, coming);
            if (!coming && trees.empty()) continue;
            DropInstance inst(gi.world, ro);
            if (!coming && !inst.placed.ok) continue;
            inst.lo[0] = lo_x; inst.hi[0] = hi_x;
            inst.lo[1] = lo_y; inst.hi[1] = hi_y;
            inst.lo[2] = lo_z; inst.hi[2] = hi_z;
            inst.entity = id;
            inst.trees = std::move(trees);
            inst.coming = coming;
            inst.chunk_owned = chunk_owned;
            const auto slot = static_cast<std::uint32_t>(drop_instances.size());
            drop_instances.push_back(std::move(inst));
            const std::int64_t cx0 = core::saturate_cast<std::int64_t>(std::floor(lo_x / kCell));
            const std::int64_t cx1 = core::saturate_cast<std::int64_t>(std::floor(hi_x / kCell));
            const std::int64_t cz0 = core::saturate_cast<std::int64_t>(std::floor(lo_z / kCell));
            const std::int64_t cz1 = core::saturate_cast<std::int64_t>(std::floor(hi_z / kCell));
            const std::int64_t span_x = cx1 - cx0 + 1, span_z = cz1 - cz0 + 1;
            if (span_x > 0 && span_z > 0 && span_x <= 8 && span_z <= 8) {
                for (std::int64_t cx = cx0; cx <= cx1; ++cx) {
                    for (std::int64_t cz = cz0; cz <= cz1; ++cz) grid[{cx, cz}].push_back(slot);
                }
            } else {
                large_instances.push_back(slot);
            }
        }
    }

    water::OceanBinding ocean;
    std::vector<std::shared_ptr<const std::vector<double>>> ocean_phases;
    std::vector<LakeSnapshot> lakes;
    bool has_rivers = false;
    if (need_water) {
        ocean = water::ocean_at(*world, 0, 60);
        if (ocean.present && ocean.sampler) ocean_phases = water::sea_phases(ocean, 0.0);
        ecs::Query wq(*world, ecs::QueryDesc{{ecs::type_id<water::Water>(), ecs::type_id<scene::Transform>()}, {}, {}, {}, false});
        for (ecs::ChunkView& v : wq.chunks()) {
            const auto ws = v.get_read<water::Water>();
            const auto ts = v.get_read<scene::Transform>();
            for (std::uint32_t row = 0; row < v.count; ++row) {
                if (!v.enabled(row)) continue;
                const ecs::Entity e = v.entities()[row];
                if (std::binary_search(skip_all.begin(), skip_all.end(), e.id())) continue;
                if (ws[row].kind == water::WaterKind::River) { has_rivers = true; continue; }
                LakeSnapshot lb;
                lb.outline = water::lake_shape_of(*world, v, row, ts[row].scale);
                lb.position = ts[row].position;
                lb.rotation = ts[row].rotation;
                lb.half = {ws[row].size.x * 0.5f * ts[row].scale.x, ws[row].size.y * 0.5f * ts[row].scale.y, ws[row].size.z * 0.5f * ts[row].scale.z};
                const schema::Vec3 up_off = quat_rotate(lb.rotation, {0, lb.half.y, 0});
                lb.top = lb.position.y + up_off.y;
                lb.normal = quat_rotate(lb.rotation, {0, 1, 0});
                lb.entity = e.id();
                lakes.push_back(lb);
            }
        }
    }

    const double reach = static_cast<double>(options.reach);
    const auto cast_down = [&](double ox, double oy, double oz, bool use_water, double& out_y, D3& out_normal, bool& out_water, bool& out_pending, std::uint64_t& out_entity) -> bool {
        const std::int64_t cx = core::saturate_cast<std::int64_t>(std::floor(ox / kCell));
        const std::int64_t cz = core::saturate_cast<std::int64_t>(std::floor(oz / kCell));
        const auto cell_it = grid.find({cx, cz});
        double gone = 0.0;
        for (int through = 0; through < 64 && gone < reach; ++through) {
            const double from_y = oy - gone;
            double best = reach - gone;
            bool any = false, pending = false, is_water = false;
            std::uint64_t entity = 0;
            D3 normal{0, 1, 0};

            const auto test_inst = [&](std::uint32_t slot) {
                const DropInstance& inst = drop_instances[slot];
                if (ox < inst.lo[0] || ox > inst.hi[0] || oz < inst.lo[2] || oz > inst.hi[2]) return;
                if (inst.lo[1] > from_y || inst.hi[1] < from_y - best) return;
                const StreamedWorld* sw_drop = view.streamed();
                if (inst.coming) {
                    const double t0 = std::max(0.0, from_y - inst.hi[1]);
                    if (t0 > 0.0 && t0 < best && (sw_drop == nullptr || inst.chunk_owned || point_resident(*sw_drop, *world, grid_frame, ox, from_y - t0, oz))) {
                        best = t0;
                        normal = {0, 1, 0};
                        entity = inst.entity;
                        any = pending = true;
                        is_water = false;
                    }
                    return;
                }
                const D3 o_local = inst.placed.into(D3{ox, from_y, oz} - inst.placed.at);
                const D3 d_local = inst.placed.into({0, -1, 0});
                Met n;
                double candidate = best;
                bool met = false;
                for (const TriangleTree* tree : inst.trees) met = tree->hit(o_local, d_local, candidate, n) || met;
                if (!met) return;
                if (sw_drop != nullptr && !inst.chunk_owned && !point_resident(*sw_drop, *world, grid_frame, ox, from_y - candidate, oz)) return;
                best = candidate;
                normal = inst.placed.normal(n.normal);
                entity = inst.entity;
                any = true;
                pending = false;
                is_water = false;
            };
            for (const std::uint32_t slot : large_instances) test_inst(slot);
            if (cell_it != grid.end()) for (const std::uint32_t slot : cell_it->second) test_inst(slot);

            {
                physics::QueryFilter statics;
                statics.kinematics = statics.dynamics = statics.triggers = false;
                const schema::Vec3 orig{static_cast<float>(ox), static_cast<float>(from_y), static_cast<float>(oz)};
                const StreamedWorld* sw_phys = view.streamed();
                const auto hit_resident = [&](const physics::Hit& h) {
                    if (sw_phys == nullptr) return true;
                    return h.chunk != streaming::kNoChunk ? chunk_resident(*sw_phys, h.chunk) : point_resident(*sw_phys, *world, grid_frame, static_cast<double>(h.point.x), static_cast<double>(h.point.y), static_cast<double>(h.point.z));
                };
                physics::Hit first;
                if (physics::raycast(*world, orig, {0, -1, 0}, static_cast<float>(best), first, statics)) {
                    const std::uint64_t hid = first.entity.id();
                    const bool skipped = hid != 0 && std::binary_search(skip_all.begin(), skip_all.end(), hid);
                    const bool usable = !skipped && (options.colliders || physics::is_terrain_hit(*world, first)) && hit_resident(first);
                    if (usable && static_cast<double>(first.distance) < best) {
                        best = static_cast<double>(first.distance);
                        normal = {static_cast<double>(first.normal.x), static_cast<double>(first.normal.y), static_cast<double>(first.normal.z)};
                        entity = 0;
                        any = true;
                        pending = false;
                        is_water = false;
                    } else if (!usable) {
                        for (const physics::Hit& h : physics::raycast_all(*world, orig, {0, -1, 0}, static_cast<float>(best), statics)) {
                            const std::uint64_t id = h.entity.id();
                            if (static_cast<double>(h.distance) >= best) continue;
                            if (id != 0 && std::binary_search(skip_all.begin(), skip_all.end(), id)) continue;
                            if (!options.colliders && !physics::is_terrain_hit(*world, h)) continue;
                            if (!hit_resident(h)) continue;
                            best = static_cast<double>(h.distance);
                            normal = {static_cast<double>(h.normal.x), static_cast<double>(h.normal.y), static_cast<double>(h.normal.z)};
                            entity = 0;
                            any = true;
                            pending = false;
                            is_water = false;
                        }
                    }
                }
            }

            if (use_water) {
                if (ocean.present && ocean.sampler) {
                    const water::OceanSample ws = water::sample_sea(ocean, ocean_phases, ox, oz);
                    const double wy = static_cast<double>(ocean.level) + static_cast<double>(ws.height);
                    const double dist = from_y - wy;
                    const float sea_y = static_cast<float>(wy);
                    if (dist >= 0.0 && dist < best && !water::sea_kept_out(ocean, {static_cast<float>(ox), sea_y, static_cast<float>(oz)}, sea_y)) {
                        best = dist;
                        normal = {static_cast<double>(ws.normal.x), static_cast<double>(ws.normal.y), static_cast<double>(ws.normal.z)};
                        entity = 0;
                        any = true;
                        pending = false;
                        is_water = true;
                    }
                }
                for (const LakeSnapshot& lb : lakes) {
                    const schema::Vec3 rel{static_cast<float>(ox) - lb.position.x, lb.top - lb.position.y, static_cast<float>(oz) - lb.position.z};
                    const schema::Vec3 local = quat_rotate(quat_conj(lb.rotation), rel);
                    if (lb.outline) {
                        if (!lb.outline->covers(double(local.x) / double(lb.outline->scale.x), double(local.z) / double(lb.outline->scale.y))) continue;
                    } else if (std::fabs(local.x) > lb.half.x || std::fabs(local.z) > lb.half.z) continue;
                    if (ocean.dry && ocean.dry->excludes({static_cast<float>(ox), lb.top, static_cast<float>(oz)}, lb.top, lb.top, true)) continue;
                    const double dist = from_y - static_cast<double>(lb.top);
                    if (dist >= 0.0 && dist < best) {
                        best = dist;
                        normal = {static_cast<double>(lb.normal.x), static_cast<double>(lb.normal.y), static_cast<double>(lb.normal.z)};
                        entity = 0;
                        any = true;
                        pending = false;
                        is_water = true;
                    }
                }
                if (has_rivers) {
                    water::SurfaceSample ss;
                    if (water::sample_surface(*world, ocean, {static_cast<float>(ox), static_cast<float>(from_y), static_cast<float>(oz)}, 0.0, ss)) {
                        const double dist = from_y - static_cast<double>(ss.height);
                        if (dist >= 0.0 && dist < best) {
                            best = dist;
                            normal = {static_cast<double>(ss.normal.x), static_cast<double>(ss.normal.y), static_cast<double>(ss.normal.z)};
                            entity = 0;
                            any = true;
                            pending = false;
                            is_water = true;
                        }
                    }
                }
            }

            if (!any) return false;
            const double hit_y = from_y - best;
            if (entity != 0 && !pending && view.sees_past({static_cast<float>(ox), static_cast<float>(hit_y), static_cast<float>(oz)}, entity) &&
                !world->get_read<renderer::LodMember>(ecs::Entity::from_id(entity))) {
                gone += best + std::max(0.001, (gone + best) * 1e-5);
                continue;
            }
            const double nlen = std::sqrt(dot(normal, normal));
            if (nlen > 1e-12) {
                const double sgn = normal.y < 0.0 ? -1.0 / nlen : 1.0 / nlen;
                normal = {normal.x * sgn, normal.y * sgn, normal.z * sgn};
            } else {
                normal = {0, 1, 0};
            }
            out_y = hit_y;
            out_normal = normal;
            out_water = is_water;
            out_pending = pending;
            out_entity = entity;
            return true;
        }
        return false;
    };

    const auto eval_item = [&](std::size_t idx) {
        const DropQueryItem& it = items[idx];
        const bool use_water = options.water == WaterDropMode::Surface || (options.water == WaterDropMode::Auto && it.buoyant);
        const bool point_only = it.lo[0] == it.hi[0] && it.lo[2] == it.hi[2];
        bool has_center = false, center_water = false, center_pending = false;
        double center_y = 0.0;
        D3 center_n{0, 1, 0};
        bool has_best = false, best_water = false, best_pending = false;
        std::uint64_t center_entity = 0, best_entity = 0;
        double best_y = 0.0;
        D3 best_n{0, 1, 0};
        const int rays = point_only ? 1 : 9;
        for (int i = 0; i < rays; ++i) {
            const double u = point_only ? 0.5 : 0.02 + 0.48 * static_cast<double>(i % 3);
            const double v = point_only ? 0.5 : 0.02 + 0.48 * static_cast<double>(i / 3);
            const double ox = static_cast<double>(it.lo[0]) + (static_cast<double>(it.hi[0]) - static_cast<double>(it.lo[0])) * u;
            const double oy = static_cast<double>(it.hi[1]) + 0.01;
            const double oz = static_cast<double>(it.lo[2]) + (static_cast<double>(it.hi[2]) - static_cast<double>(it.lo[2])) * v;
            double hy = 0.0;
            D3 hn{0, 1, 0};
            bool hw = false, hp = false;
            std::uint64_t he = 0;
            if (!cast_down(ox, oy, oz, use_water, hy, hn, hw, hp, he)) continue;
            if (point_only || i == 4) {
                has_center = true;
                center_y = hy;
                center_n = hn;
                center_water = hw;
                center_pending = hp;
                center_entity = he;
            }
            if (!has_best || hy > best_y) {
                has_best = true;
                best_y = hy;
                best_n = hn;
                best_water = hw;
                best_pending = hp;
                best_entity = he;
            }
        }
        DropQueryResult res;
        if (options.align && has_center) {
            res.hit = true;
            res.ground = static_cast<float>(center_y);
            res.normal = {static_cast<float>(center_n.x), static_cast<float>(center_n.y), static_cast<float>(center_n.z)};
            res.on_water = center_water;
            res.pending = center_pending;
            res.entity = center_entity;
        } else if (has_best) {
            res.hit = true;
            res.ground = static_cast<float>(best_y);
            res.normal = {static_cast<float>(best_n.x), static_cast<float>(best_n.y), static_cast<float>(best_n.z)};
            res.on_water = best_water;
            res.pending = best_pending;
            res.entity = best_entity;
        }
        if (has_best) { res.highest = static_cast<float>(best_y); res.highest_pending = best_pending; }
        out[idx] = res;
    };

    if (items.size() >= 16 && jobs::started() && !has_rivers) {
        jobs::Counter done;
        jobs::ParallelForDesc desc;
        desc.name = "editor.drop.batch";
        desc.subsystem = "editor";
        desc.count = items.size();
        desc.batch = 8;
        desc.signal = &done;
        desc.fn = [&](std::size_t begin, std::size_t end) {
            for (std::size_t k = begin; k < end; ++k) eval_item(k);
        };
        jobs::parallel_for(std::move(desc));
        jobs::wait(done);
    } else {
        for (std::size_t k = 0; k < items.size(); ++k) eval_item(k);
    }
}

namespace {
// The samples of the terrain cell a ray hits, each set on the ground by a ray of its own.
void terrain_samples(Session& s, ecs::World& world, const schema::Vec3& at, std::vector<D3>& out) {
    const StreamedWorld* w = scene_view(s).streamed();
    if (w == nullptr || w->terrain_block.samples < 2) return;
    const streaming::GridLookup& g = w->index.grid();
    const double step = g.cell / static_cast<double>(w->terrain_block.samples - 1);
    const bool shifted = scene::find_scene_origin(world) != nullptr;
    const scene::GridFrame grid(world);
    const core::Vec3d aa = shifted ? grid.from_local(at) : core::Vec3d{static_cast<double>(at.x), static_cast<double>(at.y), static_cast<double>(at.z)};
    const double gx = std::floor((aa.x - g.origin_x) / step), gz = std::floor((aa.z - g.origin_z) / step);
    physics::QueryFilter statics;
    statics.kinematics = statics.dynamics = statics.triggers = false;
    const double rise = step * 8;
    for (int i = 0; i < 4; ++i) {
        const double ax = g.origin_x + (gx + (i & 1)) * step, az = g.origin_z + (gz + (i >> 1)) * step;
        schema::Vec3 orig{static_cast<float>(ax), static_cast<float>(aa.y + rise), static_cast<float>(az)};
        schema::Vec3 dir{0, -1, 0};
        float ray_len = static_cast<float>(2 * rise);
        if (shifted) {
            orig = scene::to_local(world, grid.to_world({ax, aa.y + rise, az}));
            const schema::Vec3 end = scene::to_local(world, grid.to_world({ax, aa.y - rise, az}));
            const D3 span{static_cast<double>(end.x) - static_cast<double>(orig.x), static_cast<double>(end.y) - static_cast<double>(orig.y), static_cast<double>(end.z) - static_cast<double>(orig.z)};
            const double dlen = std::sqrt(dot(span, span));
            if (!(dlen > 0)) continue;
            dir = {static_cast<float>(span.x / dlen), static_cast<float>(span.y / dlen), static_cast<float>(span.z / dlen)};
            ray_len = static_cast<float>(dlen);
        }
        for (const physics::Hit& h : physics::raycast_all(world, orig, dir, ray_len, statics))
            if (physics::is_terrain_hit(world, h)) {
                out.push_back(shifted ? D3{static_cast<double>(h.point.x), static_cast<double>(h.point.y), static_cast<double>(h.point.z)} : D3{ax, static_cast<double>(h.point.y), az});
                break;
            }
    }
}
}  // namespace

bool nearest_vertex(Session& s, const schema::Vec3& origin, const schema::Vec3& direction, float spread, std::span<const std::uint64_t> entities, bool only, VertexHit& hit, bool wait, bool cylinder) {
    JAGE_PROFILE_ZONE("editor.ray.vertex", "editor");
    SceneView& view = scene_view(s);
    ecs::World* world = view.shown_world();
    const renderer::Renderer* r = view.renderer();
    const D3 o{static_cast<double>(origin.x), static_cast<double>(origin.y), static_cast<double>(origin.z)};
    D3 d{static_cast<double>(direction.x), static_cast<double>(direction.y), static_cast<double>(direction.z)};
    const double length = std::sqrt(dot(d, d));
    if (world == nullptr || r == nullptr || !(length > 0)) return false;
    d = {d.x / length, d.y / length, d.z / length};
    hit = VertexHit{};
    struct Candidate { double off; D3 at; std::uint64_t entity; };
    std::vector<Candidate> near;
    const auto offer = [&](D3 p, std::uint64_t entity) {
        const D3 v = p - o;
        const double along = dot(v, d);
        if (!(along > 0)) return;
        const D3 side{v.x - d.x * along, v.y - d.y * along, v.z - d.z * along};
        const double off = cylinder ? std::sqrt(dot(side, side)) : std::sqrt(dot(side, side)) / along;
        if (off <= static_cast<double>(spread)) near.push_back({off, p, entity});
    };
    const scene::GridFrame grid(*world);
    RayCache& cache = ray_cache(s, *world);
    const schema::Vec3 ro = r->render_origin();
    const PlacedInstances instances = view.placed();
    for (std::uint32_t i = 0; i < static_cast<std::uint32_t>(instances.size()); ++i) {
        const PlacedInstance gi = instances[i];
        if (!(gi.bounds_min[0] <= gi.bounds_max[0])) continue;
        // the bounding ball against the ray's cone
        D3 mid, half;
        mid = {static_cast<double>(gi.bounds_min[0] + gi.bounds_max[0]) / 2 + static_cast<double>(ro.x), static_cast<double>(gi.bounds_min[1] + gi.bounds_max[1]) / 2 + static_cast<double>(ro.y), static_cast<double>(gi.bounds_min[2] + gi.bounds_max[2]) / 2 + static_cast<double>(ro.z)};
        half = {static_cast<double>(gi.bounds_max[0] - gi.bounds_min[0]) / 2, static_cast<double>(gi.bounds_max[1] - gi.bounds_min[1]) / 2, static_cast<double>(gi.bounds_max[2] - gi.bounds_min[2]) / 2};
        const double ball = std::sqrt(dot(half, half));
        const D3 v = mid - o;
        const double along = dot(v, d);
        const D3 side{v.x - d.x * along, v.y - d.y * along, v.z - d.z * along};
        if (along < -ball || std::sqrt(dot(side, side)) > ball + static_cast<double>(spread) * (cylinder ? 1.0 : std::max(0.0, along) + ball)) continue;
        const std::uint64_t id = gi.entity;
        const ecs::Entity e = ecs::Entity::from_id(id);
        if (id == 0 || !world->alive(e) || std::binary_search(entities.begin(), entities.end(), id) != only || r->is_entity_held(world->id(), id)) continue;
        const StreamedWorld* sw = view.streamed();
        bool chunk_owned = false;
        if (!only && sw != nullptr) {
            const double wlo[3] = {static_cast<double>(gi.bounds_min[0]) + static_cast<double>(ro.x), static_cast<double>(gi.bounds_min[1]) + static_cast<double>(ro.y), static_cast<double>(gi.bounds_min[2]) + static_cast<double>(ro.z)};
            const double whi[3] = {static_cast<double>(gi.bounds_max[0]) + static_cast<double>(ro.x), static_cast<double>(gi.bounds_max[1]) + static_cast<double>(ro.y), static_cast<double>(gi.bounds_max[2]) + static_cast<double>(ro.z)};
            if (!instance_resident(*sw, *world, grid, e, wlo, whi, chunk_owned)) continue;
        }
        const std::vector<const TriangleTree*> trees = trees_of(s, cache, *world, e, wait, hit.pending);
        const Placed m = placed_at(gi.world, ro);
        if (trees.empty() || !m.ok) continue;
        const D3 local = m.into(d);
        const double stretch = std::sqrt(dot(local, local));
        if (!(stretch > 0)) continue;
        // a mesh scaled unevenly: the widest of its axes bounds the cone in its own space
        const double widest = std::max({std::sqrt(dot(m.rx, m.rx)), std::sqrt(dot(m.ry, m.ry)), std::sqrt(dot(m.rz, m.rz))});
        const double local_spread = cylinder ? static_cast<double>(spread) * widest : static_cast<double>(spread) * std::max(1.0, widest / stretch);
        const bool check_point = !only && sw != nullptr && !chunk_owned;
        for (const TriangleTree* tree : trees) tree->corners_near(m.into(o - m.at), {local.x / stretch, local.y / stretch, local.z / stretch}, local_spread, [&](D3 p) {
            const D3 wp = m.out(p);
            if (!check_point || point_resident(*sw, *world, grid, wp.x, wp.y, wp.z)) offer(wp, id);
        }, cylinder);
    }
    SurfaceHit ground;
    if (const StreamedWorld* sw = view.streamed(); !only && sw != nullptr && surface_ray(s, origin, direction, 100000, entities, ground, wait) && ground.entity == 0) {
        std::vector<D3> samples;
        terrain_samples(s, *world, ground.point, samples);
        for (const D3& p : samples) if (point_resident(*sw, *world, grid, p.x, p.y, p.z)) offer(p, 0);
    }
    std::sort(near.begin(), near.end(), [](const Candidate& a, const Candidate& b) { return a.off < b.off; });
    // the nearest one nothing hides: what stands before it is at least a hundredth of the way nearer
    std::size_t tried = 0;
    for (const Candidate& c : near) {
        if (++tried > 64) break;
        const D3 v = c.at - o;
        const double along = dot(v, d);
        const double far = cylinder ? along : std::sqrt(dot(v, v));
        const schema::Vec3 vis_o = cylinder ? schema::Vec3{static_cast<float>(c.at.x - d.x * along), static_cast<float>(c.at.y - d.y * along), static_cast<float>(c.at.z - d.z * along)} : origin;
        const schema::Vec3 vis_d = cylinder ? schema::Vec3{static_cast<float>(d.x), static_cast<float>(d.y), static_cast<float>(d.z)} : schema::Vec3{static_cast<float>(v.x), static_cast<float>(v.y), static_cast<float>(v.z)};
        SurfaceHit before;
        if (!only && far > 0 && surface_ray(s, vis_o, vis_d, static_cast<float>(far * 0.99), entities, before, wait) && !before.pending) continue;
        hit.point = {static_cast<float>(c.at.x), static_cast<float>(c.at.y), static_cast<float>(c.at.z)};
        hit.entity = c.entity;
        hit.off = static_cast<float>(c.off);
        return true;
    }
    return false;
}

}  // namespace jage::editor
