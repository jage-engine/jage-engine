#include "jage/player/annotate.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <unordered_map>

#include "jage/assets/assets.hpp"
#include "jage/assets/mesh.hpp"
#include "jage/assets/model_material.hpp"
#include "jage/assets/model_reads.hpp"
#include "jage/core/json.hpp"
#include "jage/core/profiler.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/ecs/stable_id.hpp"
#include "jage/physics/physics.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/origin.hpp"
#include "jage/scene/runtime.hpp"
#include "jage/streaming/index.hpp"
#include "jage/streaming/residency.hpp"

namespace jage::player::annotate {
namespace {

struct Vec3f {
    float x = 0, y = 0, z = 0;
};

Vec3f operator-(Vec3f a, Vec3f b) noexcept { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
Vec3f operator+(Vec3f a, Vec3f b) noexcept { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
Vec3f operator*(Vec3f a, float s) noexcept { return {a.x * s, a.y * s, a.z * s}; }
float dot(Vec3f a, Vec3f b) noexcept { return a.x * b.x + a.y * b.y + a.z * b.z; }
Vec3f cross(Vec3f a, Vec3f b) noexcept { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
Vec3f normalize_or_up(Vec3f v) noexcept {
    const float l2 = dot(v, v);
    if (l2 <= 1e-12f) return {0, 1, 0};
    const float inv = 1.0f / std::sqrt(l2);
    return {v.x * inv, v.y * inv, v.z * inv};
}

Vec3f transform_point(const float m[16], Vec3f p) noexcept {
    return {
        m[0] * p.x + m[4] * p.y + m[8] * p.z + m[12],
        m[1] * p.x + m[5] * p.y + m[9] * p.z + m[13],
        m[2] * p.x + m[6] * p.y + m[10] * p.z + m[14],
    };
}

Vec3f transform_dir(const float m[16], Vec3f d) noexcept {
    return {
        m[0] * d.x + m[4] * d.y + m[8] * d.z,
        m[1] * d.x + m[5] * d.y + m[9] * d.z,
        m[2] * d.x + m[6] * d.y + m[10] * d.z,
    };
}

// source: mesa-glu
bool invert_mat4(const float m[16], float inv[16]) noexcept {
    double a[16];
    for (int i = 0; i < 16; ++i) a[i] = static_cast<double>(m[i]);
    double out[16];
    out[0] = a[5] * a[10] * a[15] - a[5] * a[11] * a[14] - a[9] * a[6] * a[15] + a[9] * a[7] * a[14] + a[13] * a[6] * a[11] - a[13] * a[7] * a[10];
    out[4] = -a[4] * a[10] * a[15] + a[4] * a[11] * a[14] + a[8] * a[6] * a[15] - a[8] * a[7] * a[14] - a[12] * a[6] * a[11] + a[12] * a[7] * a[10];
    out[8] = a[4] * a[9] * a[15] - a[4] * a[11] * a[13] - a[8] * a[5] * a[15] + a[8] * a[7] * a[13] + a[12] * a[5] * a[11] - a[12] * a[7] * a[9];
    out[12] = -a[4] * a[9] * a[14] + a[4] * a[10] * a[13] + a[8] * a[5] * a[14] - a[8] * a[6] * a[13] - a[12] * a[5] * a[10] + a[12] * a[6] * a[9];
    out[1] = -a[1] * a[10] * a[15] + a[1] * a[11] * a[14] + a[9] * a[2] * a[15] - a[9] * a[3] * a[14] - a[13] * a[2] * a[11] + a[13] * a[3] * a[10];
    out[5] = a[0] * a[10] * a[15] - a[0] * a[11] * a[14] - a[8] * a[2] * a[15] + a[8] * a[3] * a[14] + a[12] * a[2] * a[11] - a[12] * a[3] * a[10];
    out[9] = -a[0] * a[9] * a[15] + a[0] * a[11] * a[13] + a[8] * a[1] * a[15] - a[8] * a[3] * a[13] - a[12] * a[1] * a[11] + a[12] * a[3] * a[9];
    out[13] = a[0] * a[9] * a[14] - a[0] * a[10] * a[13] - a[8] * a[1] * a[14] + a[8] * a[2] * a[13] + a[12] * a[1] * a[10] - a[12] * a[2] * a[9];
    out[2] = a[1] * a[6] * a[15] - a[1] * a[7] * a[14] - a[5] * a[2] * a[15] + a[5] * a[3] * a[14] + a[13] * a[2] * a[7] - a[13] * a[3] * a[6];
    out[6] = -a[0] * a[6] * a[15] + a[0] * a[7] * a[14] + a[4] * a[2] * a[15] - a[4] * a[3] * a[14] - a[12] * a[2] * a[7] + a[12] * a[3] * a[6];
    out[10] = a[0] * a[5] * a[15] - a[0] * a[7] * a[13] - a[4] * a[1] * a[15] + a[4] * a[3] * a[13] + a[12] * a[1] * a[7] - a[12] * a[3] * a[5];
    out[14] = -a[0] * a[5] * a[14] + a[0] * a[6] * a[13] + a[4] * a[1] * a[14] - a[4] * a[2] * a[13] - a[12] * a[1] * a[6] + a[12] * a[2] * a[5];
    out[3] = -a[1] * a[6] * a[11] + a[1] * a[7] * a[10] + a[5] * a[2] * a[11] - a[5] * a[3] * a[10] - a[9] * a[2] * a[7] + a[9] * a[3] * a[6];
    out[7] = a[0] * a[6] * a[11] - a[0] * a[7] * a[10] - a[4] * a[2] * a[11] + a[4] * a[3] * a[10] + a[8] * a[2] * a[7] - a[8] * a[3] * a[6];
    out[11] = -a[0] * a[5] * a[11] + a[0] * a[7] * a[9] + a[4] * a[1] * a[11] - a[4] * a[3] * a[9] - a[8] * a[1] * a[7] + a[8] * a[3] * a[5];
    out[15] = a[0] * a[5] * a[10] - a[0] * a[6] * a[9] - a[4] * a[1] * a[10] + a[4] * a[2] * a[9] + a[8] * a[1] * a[6] - a[8] * a[2] * a[5];
    const double det = a[0] * out[0] + a[1] * out[4] + a[2] * out[8] + a[3] * out[12];
    if (std::fabs(det) < 1e-12) return false;
    const double inv_det = 1.0 / det;
    for (int i = 0; i < 16; ++i) inv[i] = static_cast<float>(out[i] * inv_det);
    return true;
}

bool intersect_aabb(Vec3f orig, Vec3f dir, Vec3f bmin, Vec3f bmax, float max_dist, float& t_out, Vec3f& n_out) noexcept {
    float tmin = 0.0f;
    float tmax = max_dist;
    Vec3f n{0, 1, 0};
    const float o[3] = {orig.x, orig.y, orig.z};
    const float d[3] = {dir.x, dir.y, dir.z};
    const float mn[3] = {bmin.x, bmin.y, bmin.z};
    const float mx[3] = {bmax.x, bmax.y, bmax.z};
    for (int axis = 0; axis < 3; ++axis) {
        if (std::fabs(d[axis]) < 1e-8f) {
            if (o[axis] < mn[axis] || o[axis] > mx[axis]) return false;
        } else {
            const float inv = 1.0f / d[axis];
            float t0 = (mn[axis] - o[axis]) * inv;
            float t1 = (mx[axis] - o[axis]) * inv;
            float sign = -1.0f;
            if (t0 > t1) { const float tmp = t0; t0 = t1; t1 = tmp; sign = 1.0f; }
            if (t0 > tmin) {
                tmin = t0;
                n = {axis == 0 ? sign : 0.0f, axis == 1 ? sign : 0.0f, axis == 2 ? sign : 0.0f};
            }
            tmax = std::min(tmax, t1);
            if (tmin > tmax) return false;
        }
    }
    t_out = tmin;
    n_out = n;
    return t_out >= 0.0f && t_out <= max_dist;
}

bool intersect_triangle(Vec3f orig, Vec3f dir, Vec3f v0, Vec3f v1, Vec3f v2, float max_t, float& t_out, Vec3f& n_out) noexcept {
    const Vec3f e1 = v1 - v0;
    const Vec3f e2 = v2 - v0;
    const Vec3f h = cross(dir, e2);
    const float a = dot(e1, h);
    if (std::fabs(a) < 1e-7f) return false;
    const float f = 1.0f / a;
    const Vec3f s = orig - v0;
    const float u = f * dot(s, h);
    if (u < 0.0f || u > 1.0f) return false;
    const Vec3f q = cross(s, e1);
    const float v = f * dot(dir, q);
    if (v < 0.0f || u + v > 1.0f) return false;
    const float t = f * dot(e2, q);
    if (t <= 1e-5f || t > max_t) return false;
    Vec3f n = normalize_or_up(cross(e1, e2));
    if (dot(n, dir) > 0.0f) n = n * -1.0f;
    t_out = t;
    n_out = n;
    return true;
}

struct MeshCandidate {
    bool hit = false;
    ecs::Entity entity{};
    std::size_t submesh_slot = 0;
    float distance = std::numeric_limits<float>::max();
    Vec3f point{};
    Vec3f normal{0, 1, 0};
    Vec3f world_bounds_min{};
    Vec3f world_bounds_max{};
};

ecs::Entity find_related_mesh_renderer(ecs::World& world, ecs::Entity root) {
    if (!root.valid()) return {};
    if (world.get<renderer::MeshRenderer>(root) != nullptr) return root;
    // Walk ancestors upward via ecs::Parent.
    ecs::Entity cur = root;
    for (int depth = 0; depth < 64; ++depth) {
        const ecs::Parent* p = world.get<ecs::Parent>(cur);
        if (p == nullptr || p->entity.id == 0) break;
        const ecs::Entity pe = ecs::Entity::from_id(p->entity.id);
        if (!pe.valid() || !world.alive(pe)) break;
        if (world.get<renderer::MeshRenderer>(pe) != nullptr) return pe;
        cur = pe;
    }
    // Walk scene children downward in deterministic entity-id order (DFS).
    std::vector<ecs::Entity> stack;
    stack.push_back(root);
    std::vector<ecs::Entity> visited;
    visited.push_back(root);
    const ecs::TypeId pid = ecs::type_id<ecs::Parent>();
    while (!stack.empty()) {
        const ecs::Entity parent = stack.back();
        stack.pop_back();
        std::vector<ecs::Entity> children;
        for (const auto& arch : world.archetypes()) {
            bool has_parent = false;
            for (const auto& col : arch->columns()) if (col.type == pid) { has_parent = true; break; }
            if (!has_parent) continue;
            for (std::uint32_t c = 0; c < arch->chunk_count(); ++c) {
                for (std::uint32_t r = 0; r < arch->chunk_rows(c); ++r) {
                    const ecs::Entity e = arch->entity_at(c, r);
                    const ecs::Parent* p = world.get<ecs::Parent>(e);
                    if (p != nullptr && p->entity.id == parent.id()) children.push_back(e);
                }
            }
        }
        std::sort(children.begin(), children.end(), [](ecs::Entity a, ecs::Entity b) { return a.id() < b.id(); });
        for (ecs::Entity ch : children) {
            if (world.get<renderer::MeshRenderer>(ch) != nullptr) return ch;
        }
        for (auto it = children.rbegin(); it != children.rend(); ++it) {
            if (std::find(visited.begin(), visited.end(), *it) == visited.end()) {
                visited.push_back(*it);
                stack.push_back(*it);
            }
        }
    }
    return {};
}

bool resolve_manifest_asset(const assets::Manifest& manifest, assets::AssetId raw_id, std::string& path_out, std::string& subasset_out) {
    if (!raw_id.valid()) return false;
    const assets::AssetId id = manifest.resolve(raw_id);
    if (const assets::ManifestEntry* direct = manifest.find(id); direct != nullptr) {
        path_out = direct->path;
        subasset_out.clear();
        return true;
    }
    for (const assets::ManifestEntry& e : manifest.entries()) {
        for (const assets::SubAsset& sub : e.subassets) {
            if (sub.id == id) {
                path_out = e.path;
                subasset_out = sub.name;
                return true;
            }
        }
    }
    return false;
}

void resolve_material_metadata(const Pick3DContext& ctx, assets::AssetId mat_id, std::string& material_path, std::string& shader, std::string& shader_graph) {
    if (!mat_id.valid() || ctx.manifest == nullptr) return;
    std::string path, sub;
    if (!resolve_manifest_asset(*ctx.manifest, mat_id, path, sub)) return;
    if (sub.empty()) {
        material_path = path;
        if (!ctx.project_folder.empty()) {
            const std::string full = platform::join(platform::join(ctx.project_folder, "assets"), path);
            std::string text;
            if (platform::read_text(full, text)) {
                core::json::Value v;
                core::json::ParseError err;
                if (core::json::parse(text, v, err) && v.type() == core::json::Type::Object) {
                    if (const auto* s = v.find("shader"); s != nullptr && s->type() == core::json::Type::String) shader = s->as_string();
                    if (const auto* g = v.find("graph"); g != nullptr && g->type() == core::json::Type::String) shader_graph = g->as_string();
                    else if (const auto* g2 = v.find("shader_graph"); g2 != nullptr && g2->type() == core::json::Type::String) shader_graph = g2->as_string();
                }
            }
        }
        return;
    }
    // Embedded model material sub-asset (imported FBX/glTF material).
    material_path = path + "#" + sub;
    shader = "Lit";
    shader_graph.clear();
    if (ctx.assets_db != nullptr) {
        assets::ModelMaterial mm;
        std::string err;
        if (assets::load_model_material(*ctx.assets_db, mat_id, mm, err)) {
            if (mm.material.unlit) shader = "Unlit";
            else shader = "Lit";
        }
    }
}

void resolve_streaming_chunk(const Pick3DContext& ctx, ecs::Entity entity, ecs::Entity visual_entity, std::uint32_t phys_chunk,
                             const Vec3f& world_pos, std::optional<ChunkInfo>& out) {
    out.reset();
    if (ctx.stream_index == nullptr || ctx.stream_index->chunk_count() == 0) return;
    const streaming::WorldIndex& index = *ctx.stream_index;
    std::uint32_t unit = streaming::kNoChunk;
    auto check_owner = [&](ecs::Entity e) {
        if (unit != streaming::kNoChunk || !e.valid() || ctx.world == nullptr) return;
        if (const scene::SceneOwner* own = ctx.world->get<scene::SceneOwner>(e); own != nullptr && own->scene >= scene::kChunkOwnerBase)
            unit = own->scene & ~scene::kChunkOwnerBase;
    };
    check_owner(entity);
    check_owner(visual_entity);
    if (unit == streaming::kNoChunk && phys_chunk != physics::kNoChunk) unit = phys_chunk;
    if (unit == streaming::kNoChunk) {
        const schema::Vec3 local{world_pos.x, world_pos.y, world_pos.z};
        const schema::Vec3d at = (ctx.world != nullptr ? scene::GridFrame(*ctx.world) : scene::GridFrame()).from_local(local);
        const std::uint32_t c = index.locate(at.x, at.y, at.z);
        if (c != streaming::kNoChunk) {
            const std::uint32_t u0 = index.unit_of(c, 0);
            if (u0 < index.unit_count() && index.unit_present(u0)) {
                unit = u0;
            } else {
                const std::uint32_t layers = index.unit_layers();
                for (std::uint32_t l = 1; l < layers; ++l) {
                    const std::uint32_t ul = index.unit_of(c, l);
                    if (ul < index.unit_count() && index.unit_present(ul)) { unit = ul; break; }
                }
            }
        }
    }
    if (unit == streaming::kNoChunk || unit >= index.unit_count() || !index.unit_present(unit)) return;
    const std::uint32_t chunk = index.unit_chunk(unit);
    const std::uint32_t layer = index.unit_layer(unit);
    const streaming::ChunkRecord& rec = index.record(chunk);
    ChunkInfo ci;
    ci.unit = unit;
    ci.chunk = chunk;
    ci.layer = layer;
    ci.name = index.unit_name(unit);
    if (rec.x != streaming::kGraphCoordinate) {
        ci.cx = rec.x;
        ci.cz = rec.z;
    }
    if (ctx.stream_residency != nullptr) ci.state = std::string(streaming::state_name(ctx.stream_residency->state(unit)));
    out = std::move(ci);
}

}  // namespace

std::vector<ChunkInfo> collect_active_chunks(const streaming::WorldIndex& index, const streaming::Residency& residency) {
    std::vector<ChunkInfo> out;
    const std::uint32_t count = index.unit_count();
    for (std::uint32_t u = 0; u < count; ++u) {
        if (!index.unit_present(u)) continue;
        if (residency.state(u) != streaming::ChunkState::Activated) continue;
        const std::uint32_t chunk = index.unit_chunk(u);
        const std::uint32_t layer = index.unit_layer(u);
        const streaming::ChunkRecord& rec = index.record(chunk);
        ChunkInfo ci;
        ci.unit = u;
        ci.chunk = chunk;
        ci.layer = layer;
        ci.name = index.unit_name(u);
        if (rec.x != streaming::kGraphCoordinate) {
            ci.cx = rec.x;
            ci.cz = rec.z;
        }
        ci.state = "activated";
        out.push_back(std::move(ci));
    }
    return out;
}

bool pick_3d(const Pick3DContext& ctx, Pick3D& out) {
    JAGE_PROFILE_ZONE("annotate.pick", "annotate");
    out = {};
    if (ctx.world == nullptr) return false;
    const Vec3f origin{ctx.ray.origin.x, ctx.ray.origin.y, ctx.ray.origin.z};
    const Vec3f dir = normalize_or_up({ctx.ray.direction.x, ctx.ray.direction.y, ctx.ray.direction.z});
    const float max_dist = ctx.far_plane > 0.0f ? ctx.far_plane : 1000.0f;

    // Candidate 1: Physics raycast.
    physics::Hit phys_hit;
    physics::QueryFilter filter;
    filter.statics = true;
    filter.kinematics = true;
    filter.dynamics = true;
    filter.triggers = false;
    bool has_phys = physics::raycast(*ctx.world, {origin.x, origin.y, origin.z}, {dir.x, dir.y, dir.z}, max_dist, phys_hit, filter);

    if (has_phys && phys_hit.distance <= 0.0f) {
        has_phys = false;
        for (const auto& hit : physics::raycast_all(*ctx.world, {origin.x, origin.y, origin.z}, {dir.x, dir.y, dir.z}, max_dist, filter)) {
            if (hit.distance <= 0.0f || (has_phys && hit.distance >= phys_hit.distance)) continue;
            phys_hit = hit;
            has_phys = true;
        }
    }

    // Candidate 2: Renderer instance + triangle mesh raycast.
    MeshCandidate nearest_mesh;
    if (ctx.renderer != nullptr) {
        const auto& instances = ctx.renderer->instances();
        const schema::Vec3 ro = ctx.renderer->render_origin();
        std::unordered_map<std::uint64_t, std::vector<assets::MeshPrimitive>> prim_cache;
        const assets::KeepModels keep;
        for (std::uint32_t slot = 0; slot < static_cast<std::uint32_t>(instances.size()); ++slot) {
            const std::uint64_t eid = ctx.renderer->store_entity(slot);
            if (eid == 0) continue;
            const ecs::Entity e = ecs::Entity::from_id(eid);
            if (!ctx.world->alive(e) || !ctx.world->enabled(e)) continue;
            const renderer::GpuInstance& gi = instances[slot];
            const Vec3f bmin{gi.bounds_min[0] + ro.x, gi.bounds_min[1] + ro.y, gi.bounds_min[2] + ro.z};
            const Vec3f bmax{gi.bounds_max[0] + ro.x, gi.bounds_max[1] + ro.y, gi.bounds_max[2] + ro.z};
            float box_t = 0.0f;
            Vec3f box_n{0, 1, 0};
            if (!intersect_aabb(origin, dir, bmin, bmax, std::min(max_dist, nearest_mesh.distance), box_t, box_n)) continue;

            float best_t = box_t;
            Vec3f best_n = box_n;
            std::size_t best_sub = 0;
            bool tri_tested = false;
            bool tri_hit = false;

            const renderer::MeshRenderer* mr = ctx.world->get<renderer::MeshRenderer>(e);
            if (mr != nullptr && mr->mesh.id != 0 && ctx.assets_db != nullptr) {
                auto it = prim_cache.find(mr->mesh.id);
                if (it == prim_cache.end()) {
                    std::vector<assets::MeshPrimitive> loaded;
                    core::Sha256 hash;
                    std::string err;
                    (void)assets::load_model_primitives(*ctx.assets_db, assets::AssetId{mr->mesh.id}, loaded, hash, err);
                    it = prim_cache.emplace(mr->mesh.id, std::move(loaded)).first;
                }
                if (!it->second.empty()) {
                    // Build full world matrix from GpuInstance::world plus render_origin offset.
                    float world_m[16];
                    std::copy_n(gi.world, 16, world_m);
                    world_m[12] += ro.x;
                    world_m[13] += ro.y;
                    world_m[14] += ro.z;
                    float inv_m[16];
                    if (invert_mat4(world_m, inv_m)) {
                        tri_tested = true;
                        const Vec3f lo = transform_point(inv_m, origin);
                        const Vec3f ld = transform_dir(inv_m, dir);
                        float local_best_t = std::min(max_dist, nearest_mesh.distance);
                        for (std::size_t pi = 0; pi < it->second.size(); ++pi) {
                            const assets::MeshPrimitive& prim = it->second[pi];
                            const std::size_t idx_count = prim.indices.size();
                            for (std::size_t k = 0; k + 2 < idx_count; k += 3) {
                                const std::uint32_t i0 = prim.indices[k], i1 = prim.indices[k + 1], i2 = prim.indices[k + 2];
                                if (i0 >= prim.positions.size() || i1 >= prim.positions.size() || i2 >= prim.positions.size()) continue;
                                const Vec3f v0{prim.positions[i0].x, prim.positions[i0].y, prim.positions[i0].z};
                                const Vec3f v1{prim.positions[i1].x, prim.positions[i1].y, prim.positions[i1].z};
                                const Vec3f v2{prim.positions[i2].x, prim.positions[i2].y, prim.positions[i2].z};
                                float tri_t = 0.0f;
                                Vec3f tri_ln{};
                                if (intersect_triangle(lo, ld, v0, v1, v2, local_best_t, tri_t, tri_ln)) {
                                    const Vec3f wp = transform_point(world_m, lo + ld * tri_t);
                                    const Vec3f diff = wp - origin;
                                    const float wd = std::sqrt(dot(diff, diff));
                                    if (wd < nearest_mesh.distance && wd <= max_dist) {
                                        local_best_t = tri_t;
                                        best_t = wd;
                                        best_n = normalize_or_up(transform_dir(gi.world_inverse_transpose, tri_ln));
                                        if (dot(best_n, dir) > 0.0f) best_n = best_n * -1.0f;
                                        best_sub = pi;
                                        tri_hit = true;
                                    }
                                }
                            }
                        }
                    }
                }
            }
            if (!tri_hit && (tri_tested || box_t <= 0.0f)) continue;
            if (best_t < nearest_mesh.distance) {
                nearest_mesh.hit = true;
                nearest_mesh.entity = e;
                nearest_mesh.submesh_slot = best_sub;
                nearest_mesh.distance = best_t;
                nearest_mesh.point = origin + dir * best_t;
                nearest_mesh.normal = best_n;
                nearest_mesh.world_bounds_min = bmin;
                nearest_mesh.world_bounds_max = bmax;
            }
        }
    }

    if (!has_phys && !nearest_mesh.hit) return false;

    const bool pick_phys = has_phys && (!nearest_mesh.hit || phys_hit.distance <= nearest_mesh.distance + 1e-3f);
    out.hit = true;

    // Terrain classification via public physics::is_terrain_hit.
    if (pick_phys && physics::is_terrain_hit(*ctx.world, phys_hit)) {
        out.source = "terrain";
        out.entity_stable_id = phys_hit.stable_id != 0 ? scene::stable_ref_text(phys_hit.stable_id) : std::string{};
        out.world_pos = {phys_hit.point.x, phys_hit.point.y, phys_hit.point.z};
        out.world_normal = {phys_hit.normal.x, phys_hit.normal.y, phys_hit.normal.z};
        out.distance = phys_hit.distance;
        out.shader = "Terrain";
        resolve_streaming_chunk(ctx, {}, {}, phys_hit.chunk, {phys_hit.point.x, phys_hit.point.y, phys_hit.point.z}, out.chunk);
        if (out.chunk.has_value()) out.scene = out.chunk->name;
        else out.scene = ctx.active_scene_name;
        return true;
    }

    ecs::Entity entity{};
    Vec3f hit_pos{};
    Vec3f hit_normal{0, 1, 0};
    float hit_dist = 0.0f;
    std::uint64_t phys_stable = 0;
    std::uint32_t phys_chunk = physics::kNoChunk;

    if (pick_phys) {
        out.source = "physics";
        entity = phys_hit.entity;
        hit_pos = {phys_hit.point.x, phys_hit.point.y, phys_hit.point.z};
        hit_normal = {phys_hit.normal.x, phys_hit.normal.y, phys_hit.normal.z};
        hit_dist = phys_hit.distance;
        phys_stable = phys_hit.stable_id;
        phys_chunk = phys_hit.chunk;
        if (!entity.valid() && phys_stable != 0) entity = ecs::find_stable(*ctx.world, phys_stable);
    } else {
        out.source = "mesh";
        entity = nearest_mesh.entity;
        hit_pos = nearest_mesh.point;
        hit_normal = nearest_mesh.normal;
        hit_dist = nearest_mesh.distance;
    }

    out.world_pos = {hit_pos.x, hit_pos.y, hit_pos.z};
    out.world_normal = {hit_normal.x, hit_normal.y, hit_normal.z};
    out.distance = hit_dist;

    // Resolve visual MeshRenderer entity and submesh slot with distance/AABB-bounded collider-only fallback.
    ecs::Entity visual_entity{};
    std::size_t submesh_slot = 0;
    if (entity.valid() && ctx.world->get<renderer::MeshRenderer>(entity) != nullptr) {
        visual_entity = entity;
        if (nearest_mesh.hit && nearest_mesh.entity == entity) submesh_slot = nearest_mesh.submesh_slot;
    } else if (entity.valid()) {
        visual_entity = find_related_mesh_renderer(*ctx.world, entity);
        if (visual_entity.valid() && nearest_mesh.hit && nearest_mesh.entity == visual_entity) submesh_slot = nearest_mesh.submesh_slot;
    }
    if (!visual_entity.valid() && nearest_mesh.hit) {
        const bool within_dist = std::fabs(nearest_mesh.distance - hit_dist) <= 1.0f;
        const bool within_aabb = hit_pos.x >= nearest_mesh.world_bounds_min.x - 0.5f && hit_pos.x <= nearest_mesh.world_bounds_max.x + 0.5f &&
                                 hit_pos.y >= nearest_mesh.world_bounds_min.y - 0.5f && hit_pos.y <= nearest_mesh.world_bounds_max.y + 0.5f &&
                                 hit_pos.z >= nearest_mesh.world_bounds_min.z - 0.5f && hit_pos.z <= nearest_mesh.world_bounds_max.z + 0.5f;
        if (within_dist || within_aabb) {
            visual_entity = nearest_mesh.entity;
            submesh_slot = nearest_mesh.submesh_slot;
        }
    }

    // Entity stable ID.
    std::uint64_t stable_id = 0;
    if (entity.valid()) {
        if (const ecs::StableId* sid = ctx.world->get<ecs::StableId>(entity); sid != nullptr && sid->value != 0) stable_id = sid->value;
    }
    if (stable_id == 0 && phys_stable != 0) stable_id = phys_stable;
    if (stable_id == 0 && visual_entity.valid()) {
        if (const ecs::StableId* sid = ctx.world->get<ecs::StableId>(visual_entity); sid != nullptr && sid->value != 0) stable_id = sid->value;
    }
    if (stable_id != 0) out.entity_stable_id = scene::stable_ref_text(stable_id);

    // Entity name.
    auto resolve_name = [&](ecs::Entity e) -> std::string {
        if (!e.valid()) return {};
        if (const scene::EntityName* en = ctx.world->get<scene::EntityName>(e); en != nullptr && !en->name.empty()) {
            const std::string_view t = schema::intern_text(en->name);
            if (!t.empty()) return std::string(t);
        }
        if (ctx.scenes != nullptr) {
            const std::string_view sn = ctx.scenes->name_of(e);
            if (!sn.empty()) return std::string(sn);
        }
        return {};
    };
    out.entity_name = resolve_name(entity);
    if (out.entity_name.empty()) out.entity_name = resolve_name(visual_entity);

    // Asset, material, and shader graph metadata.
    if (visual_entity.valid()) {
        if (const renderer::MeshRenderer* mr = ctx.world->get<renderer::MeshRenderer>(visual_entity); mr != nullptr) {
            if (ctx.manifest != nullptr && mr->mesh.id != 0)
                (void)resolve_manifest_asset(*ctx.manifest, assets::AssetId{mr->mesh.id}, out.asset_path, out.subasset);
            const std::uint64_t mat_id = renderer::material_of(*mr, submesh_slot);
            if (mat_id != 0)
                resolve_material_metadata(ctx, assets::AssetId{mat_id}, out.material_path, out.shader, out.shader_graph);
        }
    }

    // Streaming chunk and scene name.
    resolve_streaming_chunk(ctx, entity, visual_entity, phys_chunk, hit_pos, out.chunk);
    if (out.chunk.has_value()) {
        out.scene = out.chunk->name;
    } else {
        auto owner_scene = [&](ecs::Entity e) -> std::string {
            if (!e.valid() || ctx.scenes == nullptr) return {};
            if (const scene::SceneOwner* own = ctx.world->get<scene::SceneOwner>(e); own != nullptr && own->scene != 0 && own->scene < scene::kChunkOwnerBase)
                return std::string(ctx.scenes->scene_name(scene::SceneHandle{own->scene}));
            return {};
        };
        out.scene = owner_scene(entity);
        if (out.scene.empty()) out.scene = owner_scene(visual_entity);
        if (out.scene.empty()) out.scene = ctx.active_scene_name;
    }
    return true;
}

}  // namespace jage::player::annotate
