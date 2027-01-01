// The terrain renderer's GPU side (manual 15, "Terrain"): the slot arrays, the layer arrays, the patch, the node buffers of the draws.
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <iterator>
#include <mutex>
#include <utility>
#include <vector>

#include "jage/core/hash.hpp"
#include "jage/core/json.hpp"
#include "jage/core/saturate.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/renderer/graph_materials.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/rhi/shader_code.hpp"
#include "jage/shadergraph/codegen.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/terrain/render.hpp"
#include "render_impl.hpp"
#include "render_internal.hpp"

namespace jage::terrain {
namespace r = rhi;
namespace rn = renderer;

namespace {
static_assert(kLayerWrap == rn::Renderer::kRenderOriginGrid, "a layer repeats whole within the render origin's grid");

std::uint32_t bits(float v) { return detail::float_bits(v); }

// The patch: four quadrants of 5 x 5 vertices (x the column, y the quadrant, z the row of the node grid), every quad split along one diagonal
void patch_mesh(std::vector<rn::GpuVertex>& vertices, std::vector<std::uint32_t>& indices) {
    for (std::uint32_t q = 0; q < 4; ++q)
        for (std::uint32_t j = 0; j <= 4; ++j)
            for (std::uint32_t i = 0; i <= 4; ++i) {
                rn::GpuVertex v{};
                v.px = static_cast<float>((q & 1u) * 4u + i);
                v.py = static_cast<float>(q);
                v.pz = static_cast<float>((q >> 1) * 4u + j);
                v.ny = 1;
                vertices.push_back(v);
            }
    for (std::uint32_t q = 0; q < 4; ++q)
        for (std::uint32_t j = 0; j < 4; ++j)
            for (std::uint32_t i = 0; i < 4; ++i) {
                const std::uint32_t a = q * 25 + j * 5 + i, b = a + 1, c = a + 6, d = a + 5;
                for (const std::uint32_t k : {a, c, b, a, d, c}) indices.push_back(k);
            }
}

// patch_mesh's triangles, each led by its own vertex whose y is the quadrant plus 4 kind, first or with `lead_last` last (manual 15, "Terrain")
void face_patch_mesh(std::vector<rn::GpuVertex>& vertices, std::vector<std::uint32_t>& indices, bool lead_last) {
    for (std::uint32_t q = 0; q < 4; ++q) {
        const std::uint32_t first = static_cast<std::uint32_t>(vertices.size());
        const auto add = [&](std::uint32_t i, std::uint32_t j, std::uint32_t kind) {
            rn::GpuVertex v{};
            v.px = static_cast<float>((q & 1u) * 4u + i);
            v.py = static_cast<float>(q + 4u * kind);
            v.pz = static_cast<float>((q >> 1) * 4u + j);
            v.ny = 1;
            vertices.push_back(v);
            return static_cast<std::uint32_t>(vertices.size() - 1);
        };
        for (std::uint32_t j = 0; j <= 4; ++j)
            for (std::uint32_t i = 0; i <= 4; ++i) (void)add(i, j, i >= 1 && j <= 3 ? 1u : 0u);
        const auto grid = [&](std::uint32_t i, std::uint32_t j) { return first + j * 5 + i; };
        for (std::uint32_t j = 0; j < 4; ++j)
            for (std::uint32_t i = 0; i < 4; ++i) {
                const std::uint32_t a = grid(i, j), b = grid(i + 1, j), c = grid(i + 1, j + 1);
                const std::uint32_t d = i == 0 || j == 3 ? grid(i, j + 1) : add(i, j + 1, 2u);
                if (i == 0 || j == 3) vertices[d].py = static_cast<float>(q + 8u);
                if (lead_last) for (const std::uint32_t k : {a, c, b, c, a, d}) indices.push_back(k);
                else for (const std::uint32_t k : {b, a, c, d, c, a}) indices.push_back(k);
            }
    }
}

r::BindingKind binding_kind(shaders::BindingKind k) {
    switch (k) {
        case shaders::BindingKind::ConstantBuffer: return r::BindingKind::ConstantBuffer;
        case shaders::BindingKind::Texture: return r::BindingKind::Texture;
        case shaders::BindingKind::Sampler: return r::BindingKind::Sampler;
        case shaders::BindingKind::StorageTexture: return r::BindingKind::StorageTexture;
        case shaders::BindingKind::PushConstant: return r::BindingKind::PushConstants;
        default: return r::BindingKind::StorageBuffer;
    }
}
std::string shader_path() { return platform::join(platform::join(shaders::engine_library_path(), "renderer"), "terrain_cdlod.slang"); }
struct NodeRange {
    std::uint32_t first = 0, count = 0;
    schema::Vec3 lo{3e38f, 3e38f, 3e38f}, hi{-3e38f, -3e38f, -3e38f};
    std::uint32_t range = 0xFFFFFFFFu;
    void grow(const TerrainNode& n, rn::ViewWork* work) {
        if (work) work->node(range, n.level, n.lo, n.hi);
        lo = {std::min(lo.x, n.lo.x), std::min(lo.y, n.lo.y), std::min(lo.z, n.lo.z)};
        hi = {std::max(hi.x, n.hi.x), std::max(hi.y, n.hi.y), std::max(hi.z, n.hi.z)};
    }
};
}  // namespace

TerrainRenderer::Impl::~Impl() {
    if (near_of != nullptr) {
        near_of->far_of = nullptr;
        near_of = nullptr;
    }
    if (far_of != nullptr) {
        Impl* far = far_of;
        far_of = nullptr;
        far->near_of = nullptr;
        far->cover = FarCover{};
        // a far pair of its own (texture slots) names this terrain's textures: it goes before they do
        if (far->plain_material != far->material && far->plain_material != plain_material)
            for (const char* m : {"-plain-material", "-plain-holes"}) (void)rnd.materials().remove(far->key_name + m);
        if (far->material != material) for (const char* m : {"-material", "-holes"}) (void)rnd.materials().remove(far->key_name + m);
        far->material = 0;
        far->holes_material = 0;
        far->plain_material = 0;
        far->plain_holes_material = 0;
        far->layered = false;
        far->orphaned = true;
        far->stats.camera_nodes = far->stats.selected = 0;
        far->stats.shadow_nodes = far->stats.shadow_draws = 0;
        far->stats.sample_bytes = 0;
        far->stats.sample_collisions = 0;
        far->nodes.clear();
        far->draw_order.clear();
        far->last_sample_words.clear();
        far->rnd.remove_clipmap_provider(far->clipmap.get());
        far->rnd.remove_procedural_source(far);
        far->rnd.remove_terrain_sample_source(far);
    }
    rnd.remove_procedural_source(this);
    relief_release();
    if (!pending.empty()) { dev.wait(r::QueueType::Graphics, pending.back().fence); for (const Pending& p : pending) { dev.destroy(p.buffer); dev.destroy_command_list(p.list); } }
    if (array.valid()) dev.destroy(array);
    if (surface.valid()) dev.destroy(surface);
    if (blends.valid()) dev.destroy(blends);
    for (const char* m : {"-patch", "-face-patch"}) (void)rnd.meshes().remove(key_name + m);
    if (plain_material != material) for (const char* m : {"-plain-material", "-plain-holes"}) (void)rnd.materials().remove(key_name + m);
    for (const char* m : {"-material", "-holes"}) (void)rnd.materials().remove(key_name + m);
    for (const char* t : {"-albedo", "-normal", "-mask", "-colour", "-image"}) (void)rnd.textures().remove(key_name + t);
    for (detail::Probe* p : {normals_probe.get(), surface_probe.get(), sample_probe.get()}) if (p != nullptr && p->pipeline.valid()) dev.destroy(p->pipeline);
}

std::vector<std::uint32_t> TerrainRenderer::Impl::build_header(const SampleFrame& f, std::uint32_t flags, const schema::Vec3& cam,
                                                               const LodRanges& r, float c_start, float c_inv) const {
    std::vector<std::uint32_t> w(kHeaderWords, 0);
    w[0] = array_index; w[1] = samples + 2; w[2] = samples - 1; w[3] = flags | (blends.valid() ? detail::kFlagSoft : 0u);
    w[4] = bits(f.spacing); w[5] = bits(f.quantum); w[6] = bits(f.base); w[7] = bits(f.spacing + f.spacing);
    w[8] = std::bit_cast<std::uint32_t>(f.origin_x); w[9] = std::bit_cast<std::uint32_t>(f.origin_z);
    w[10] = bits(f.offset_x); w[11] = bits(f.offset_z);
    w[12] = bits(cam.x); w[13] = bits(cam.y); w[14] = bits(cam.z);
    w[15] = r.levels;
    w[16] = blends_index;
    for (std::uint32_t l = 0; l < kMaxLevels; ++l) {
        const float start = r.morph_start[l], end = r.morph_end[l];
        w[kMorphWord + 2 * l] = bits(start);
        w[kMorphWord + 2 * l + 1] = bits(end > start ? 1.0f / (end - start) : 0.0f);
    }
    w[32] = surface_index;
    w[33] = bits(c_start); w[34] = bits(c_inv);
    w[35] = bits(world_inverse_x); w[36] = bits(world_inverse_z);
    w[37] = layers();
    // stochastic sampling: the cells from the world's origin to the render origin, in double, wrapping as the shader's integers do
    if (stochastic_cells != 0) {
        const core::Vec3d o = rnd.world_origin_double();
        const auto cells = [&](double at) { return static_cast<std::uint32_t>(core::saturate_cast<std::int64_t>(std::round(at / static_cast<double>(kLayerWrap))) * static_cast<std::int64_t>(stochastic_cells)); };
        w[38] = cells(o.x); w[39] = cells(o.z);
    }
    return w;
}

std::vector<std::uint32_t> TerrainRenderer::Impl::header() const {
    const std::uint32_t flags = (tint ? detail::kFlagLevelTint : 0u) | (morph ? 0u : detail::kFlagNoMorph) | material_flags;
    return build_header(frame, flags, camera, ranges, colour_start, colour_inverse);
}

void TerrainRenderer::Impl::append(std::vector<std::uint32_t>& w, const TerrainNode& n) {
    w.push_back(n.slot | (n.level << 16) | (n.mask << 20));
    w.push_back(std::bit_cast<std::uint32_t>(n.chunk_x));
    w.push_back(std::bit_cast<std::uint32_t>(n.chunk_z));
    w.push_back(n.local_x | (n.local_z << 16));
}

rn::ProceduralDraw TerrainRenderer::Impl::draw(r::BufferHandle buffer, std::uint32_t first_node, std::uint32_t count, const schema::Vec3& lo, const schema::Vec3& hi, bool holes, bool camera_pass, std::uint64_t content) const {
    rn::ProceduralDraw d;
    d.mesh = camera_pass ? face_mesh : mesh;
    const bool plain = !stochastic_on;
    d.material = holes ? (plain ? plain_holes_material : holes_material) : (plain ? plain_material : material);
    const schema::Vec3& o = rnd.render_origin();
    d.bounds_min = {lo.x + o.x, lo.y + o.y, lo.z + o.z};
    d.bounds_max = {hi.x + o.x, hi.y + o.y, hi.z + o.z};
    d.layers = layers();
    d.relative = true;
    d.instance_count = count;
    d.draw_buffer = buffer;
    d.draw_base = kHeaderWords / kNodeWords + first_node;
    d.draw_stride = kNodeWords;
    d.content = content;
    return d;
}

void TerrainRenderer::Impl::reclaim() {
    if (pending.empty()) return;
    const std::uint64_t done = dev.completed_value(r::QueueType::Graphics);
    std::erase_if(pending, [&](const Pending& p) { if (p.fence > done) return false; dev.destroy(p.buffer); dev.destroy_command_list(p.list); return true; });
}

void TerrainRenderer::Impl::collect(rn::Renderer& renderer, const rn::ProceduralView& v, std::vector<rn::ProceduralDraw>& out) {
    (void)renderer;
    if (!v.capture) { collect_camera(v, out); return; }
    const TerrainStats before = stats;
    stats = TerrainStats{};
    stats.resident = before.resident;
    collect_camera(v, out);
    note_face(v, before);
}

void TerrainRenderer::Impl::note_face(const rn::ProceduralView& v, const TerrainStats& before) {
    const TerrainStats face = stats;
    stats = before;
    if (std::exchange(probe_frame, v.frame) != v.frame) { stats.probe_nodes = stats.probe_shadow_nodes = 0; stats.probe_ns = 0; }
    stats.probe_nodes += face.camera_nodes;
    stats.probe_shadow_nodes += face.shadow_nodes;
    stats.probe_ns += face.select_ns;
}

// In a probe's face a quad past the first level spans two of its pixels at most; three patches are the least that morph without cracks.
float TerrainRenderer::Impl::level_distance(const rn::ProceduralView& v) const {
    const float set = v.settings.terrain_lod_distance, tan_half = std::tan(v.camera.camera.fov * 0.5f * 3.14159265f / 180.0f);
    if (!v.capture || !(tan_half > 0)) return set;
    const float near_spacing = frame.spacing / range_scale;
    return std::min(set, near_spacing * std::max(3.0f * static_cast<float>(kPatchQuads), static_cast<float>(v.height) / (2.0f * tan_half)));
}

void TerrainRenderer::Impl::collect_camera(const rn::ProceduralView& v, std::vector<rn::ProceduralDraw>& out) {
    draw_order.clear();
    stats.camera_nodes = stats.selected = 0;
    stats.per_level = {};
    stats.vertices = 0;
    stats.clamped_nodes = 0;
    reclaim();
    shadows_on = v.settings.terrain_shadows;
    if (!v.settings.terrain || orphaned || stats.resident == 0) { nodes.clear(); return; }
    JAGE_PROFILE_ZONE("terrain.select", "terrain");
    const std::int64_t t0 = platform::monotonic_ns();
    frame = sample_frame_world(terrain, grid, rnd.world_origin_double());
    const float distance = level_distance(v);
    const schema::Vec3 eye = v.camera.world.transform_point({0, 0, 0});
    // the faces a probe draws in one frame share their selection: it knows no direction
    const bool same = v.capture && face_distance == distance && selected_frame == v.frame && camera.x == eye.x && camera.y == eye.y && camera.z == eye.z;
    camera = eye;
    if (!same) {
        ranges = lod_ranges(distance * range_scale, levels, v.settings.terrain_lod, morph_top, near_of != nullptr);
        if (near_of != nullptr) cover.finer = distance * range_scale * 0.5f;
        if (uniform >= 0) { ranges = lod_ranges(distance, levels, false); select_uniform(view, frame, static_cast<std::uint32_t>(uniform), nodes); }
        else select_nodes(view, frame, ranges, camera, nodes, near_of != nullptr ? &cover : nullptr, &stats.clamped_nodes);
    }
    face_distance = v.capture ? distance : 0;
    selected_frame = v.frame;
    frame_flags(v.settings);
    if (near_of != nullptr) material_flags |= detail::kFlagNoLayers;
    // near the camera the ground's own relief draws in place of the nodes it covers (manual 42, "Relief")
    stats.relief_nodes = stats.relief_tiles = 0;
    const detail::ReliefField* field = relief_field(v, out);
    const float steps_to = field != nullptr && field->fine.steps != 0 && relief->depth > 0 ? field->fine.fade_start + 1.0f / field->fine.fade_inverse : 0.0f;
    if (field != nullptr) detail::relief_nodes(nodes, field->plan, 0, steps_to, relief->reach(), camera, &relief->patches, true, relief->nodes);
    const std::vector<TerrainNode>& drawn_nodes = field != nullptr ? relief->nodes.plain : nodes;
    const rn::Frustum frustum = rn::Frustum::from(v.cull_projection * v.view);
    std::vector<std::uint32_t> words = header();
    // front to back, so the ground a hill hides fails the depth test before it is shaded; the selection keeps its order for the shadow views
    order.resize(drawn_nodes.size());
    nearest.resize(drawn_nodes.size());
    for (std::uint32_t i = 0; i < order.size(); ++i) {
        const TerrainNode& n = drawn_nodes[i];
        const float dx = std::max({n.lo.x - camera.x, 0.0f, camera.x - n.hi.x}), dy = std::max({n.lo.y - camera.y, 0.0f, camera.y - n.hi.y}), dz = std::max({n.lo.z - camera.z, 0.0f, camera.z - n.hi.z});
        order[i] = i;
        nearest[i] = dx * dx + dy * dy + dz * dz;
    }
    std::stable_sort(order.begin(), order.end(), [&](std::uint32_t a, std::uint32_t b) { return nearest[a] < nearest[b]; });
    // the plain nodes first, then the ones that hold a cut quad (the holes variant's draw)
    NodeRange parts[2];
    for (int pass = 0; pass < 2; ++pass) {
        NodeRange& p = parts[pass];
        bool outside = false;
        p.first = static_cast<std::uint32_t>((words.size() - kHeaderWords) / kNodeWords);
        for (const std::uint32_t i : order) {
            const TerrainNode& n = drawn_nodes[i];
            if (n.cut != (pass == 1)) continue;
            if (v.settings.frustum_culling && !frustum.intersects_box(n.lo, n.hi)) { outside = true; continue; }
            append(words, n);
            draw_order.push_back(i);
            ++stats.per_level[n.level];
            p.grow(n, rnd.view_work());
        }
        p.count = static_cast<std::uint32_t>((words.size() - kHeaderWords) / kNodeWords) - p.first;
        if (p.count == 0 && outside) {
            const rn::ProceduralDraw ground = draw({}, 0, 0, {}, {}, pass == 1, true);
            if (const rn::GpuMesh* patch = rnd.meshes().mesh(ground.mesh)) rnd.world_holds(ground.material, patch->layout);
        }
    }
    stats.selected = static_cast<std::uint32_t>(nodes.size());
    stats.camera_nodes = static_cast<std::uint32_t>((words.size() - kHeaderWords) / kNodeWords);
    stats.hole_nodes = parts[1].count;
    stats.hole_draws = parts[1].count != 0 ? 1u : 0u;
    stats.vertices = static_cast<std::uint64_t>(stats.camera_nodes) * detail::kFacePatchVertices;
    stats.gpu_bytes = array_bytes + mesh_bytes + stats.surface_bytes + stats.layer_bytes + stats.colour_bytes + words.size() * 4;
    if (stats.camera_nodes != 0) {
        const r::BufferHandle buffer = rnd.upload_frame_buffer(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(words.data()), words.size() * 4), r::BufferUsage::Storage, "terrain-nodes");
        for (int pass = 0; pass < 2; ++pass) if (parts[pass].count != 0) {
            out.push_back(draw(buffer, parts[pass].first, parts[pass].count, parts[pass].lo, parts[pass].hi, pass == 1, true));
            out.back().terrain_range = parts[pass].range;
        }
    }
    stats.relief_bytes = 0;
    if (field != nullptr) {
        const auto sees = [&](const TerrainNode& n) { return !v.settings.frustum_culling || frustum.intersects_box(n.lo, n.hi); };
        relief_draws(relief->nodes.rings, *field, sees, true, false, true, out);
        relief_draws(relief->nodes.flat, *field, sees, true, false, false, out);
        stats.relief_bytes = relief->bytes + relief->patches.bytes;
        stats.gpu_bytes += stats.relief_bytes;
    }
    stats.select_ns = platform::monotonic_ns() - t0;
}

void TerrainRenderer::Impl::collect_shadows(rn::Renderer& renderer, const rn::ProceduralView& v, std::span<const rn::ProceduralShadowView> views, std::vector<std::vector<rn::ProceduralDraw>>& out) {
    (void)renderer;
    if (!v.capture) { collect_casters(v, views, out); return; }
    const TerrainStats before = stats;
    stats = TerrainStats{};
    collect_casters(v, views, out);
    note_face(v, before);
}

void TerrainRenderer::Impl::collect_casters(const rn::ProceduralView& v, std::span<const rn::ProceduralShadowView> views, std::vector<std::vector<rn::ProceduralDraw>>& out) {
    stats.shadow_nodes = stats.shadow_draws = 0;
    if (!v.settings.terrain || orphaned || !shadows_on || nodes.empty() || selected_frame != v.frame) return;
    const std::int64_t t0 = platform::monotonic_ns();
    const detail::ReliefField* field = relief != nullptr ? relief->current : nullptr;
    // one buffer for the views that follow the camera: the header once, then each view's nodes culled by its own frustum and receivers, the cut ones last
    collect_view_nodes(views, out, field != nullptr ? relief->nodes.plain : nodes, false);
    if (field != nullptr)
        for (std::size_t k = 0; k < views.size() && k < out.size(); ++k) if (!views[k].own_eye) relief_casters(relief->nodes, *field, views[k], out[k]);
    // a sun level: its nodes selected and morphed from its own eye, so what it keeps holds until that eye steps; its strips and rects take the same selection
    std::vector<std::pair<schema::Vec3, std::vector<TerrainNode>>> own;
    const schema::Vec3 eye = camera;
    for (std::size_t k = 0; k < views.size() && k < out.size(); ++k) {
        if (!views[k].own_eye) continue;
        if (field != nullptr && relief_shadows(*field, views[k], out[k])) continue;
        const schema::Vec3 at = views[k].eye;
        auto it = std::find_if(own.begin(), own.end(), [&](const auto& o) { return o.first.x == at.x && o.first.y == at.y && o.first.z == at.z; });
        if (it == own.end()) {
            own.emplace_back(at, std::vector<TerrainNode>{});
            it = std::prev(own.end());
            if (uniform >= 0) it->second = nodes;
            else select_nodes(view, frame, ranges, at, it->second, near_of != nullptr ? &cover : nullptr, nullptr);
        }
        camera = at;
        collect_view_nodes(views.subspan(k, 1), std::span<std::vector<rn::ProceduralDraw>>(out).subspan(k, 1), it->second, true);
        camera = eye;
    }
    stats.select_ns += platform::monotonic_ns() - t0;
}

void TerrainRenderer::Impl::collect_view_nodes(std::span<const rn::ProceduralShadowView> views, std::span<std::vector<rn::ProceduralDraw>> out, const std::vector<TerrainNode>& from, bool own) {
    std::vector<std::uint32_t> words = header();
    std::vector<NodeRange> parts(views.size() * 2);
    for (std::size_t k = 0; k < views.size(); ++k)
        for (std::size_t pass = 0; pass < 2; ++pass) {
            NodeRange& p = parts[k * 2 + pass];
            p.first = static_cast<std::uint32_t>((words.size() - kHeaderWords) / kNodeWords);
            if (views[k].own_eye == own)
                for (const TerrainNode& n : from) {
                    if ((n.cut && hole_casters) != (pass == 1) || !views[k].casts(n.lo, n.hi)) continue;
                    append(words, n);
                    p.grow(n, rnd.view_work());
                }
            p.count = static_cast<std::uint32_t>((words.size() - kHeaderWords) / kNodeWords) - p.first;
        }
    if (words.size() <= kHeaderWords) return;
    const r::BufferHandle buffer = rnd.upload_frame_buffer(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(words.data()), words.size() * 4), r::BufferUsage::Storage, "terrain-shadow-nodes");
    // what each draw draws, for the shadow caches: the header (without the camera's words where they follow the camera) and its nodes (slot, level, chunk)
    std::uint64_t head = 0;
    for (std::uint32_t k = 0; k < kHeaderWords; ++k) if (own || k < 12 || k > 14) head = core::hash_combine(head, words[k]);
    const auto content = [&](const NodeRange& p) {
        std::uint64_t h = head;
        for (std::uint32_t k = 0; k < p.count * kNodeWords; ++k) h = core::hash_combine(h, words[kHeaderWords + p.first * kNodeWords + k]);
        for (std::uint32_t k = 0; !slot_edits.empty() && k < p.count; ++k) h = core::hash_combine(h, slot_edits[words[kHeaderWords + (p.first + k) * kNodeWords] & 0xFFFFu]);
        return h;
    };
    for (std::size_t k = 0; k < views.size() && k < out.size(); ++k)
        for (std::size_t pass = 0; pass < 2; ++pass) {
            const NodeRange& p = parts[k * 2 + pass];
            if (p.count == 0) continue;
            out[k].push_back(draw(buffer, p.first, p.count, p.lo, p.hi, pass == 1, false, content(p)));
            out[k].back().terrain_range = p.range;
            stats.shadow_nodes += p.count;
            ++stats.shadow_draws;
            if (pass == 1) ++stats.hole_draws;
        }
    stats.gpu_bytes += words.size() * 4;
}

void TerrainRenderer::Impl::frame_flags(const rn::RenderSettings& s) {
    stochastic_on = s.terrain_stochastic;
    material_flags = (s.terrain_layers ? 0u : detail::kFlagNoLayers) | (s.terrain_normal_maps ? 0u : detail::kFlagNoNormalMaps) | (s.terrain_mask_maps && !heights_only ? 0u : detail::kFlagNoMasks)
                   | (all_specular_off ? detail::kFlagAllSpecularOff : 0u)
                   | (mixed_specular_off ? detail::kFlagMixedSpecularOff : 0u);
    const float d = std::max(s.terrain_colour_distance, 1.0f);
    colour_start = d * 0.75f;
    colour_inverse = 1.0f / (d * 0.25f);
}

// Quad `i`'s second layer in array layers and its share, both 0 without one.
void TerrainRenderer::Impl::put_blend(const RenderTile& t, std::size_t i, std::uint8_t* texel) const noexcept {
    if (i >= t.blend.size() || (t.blend[i] >> 8) == 0 || (i < t.surface.size() && t.surface[i] == kCutQuad)) return;
    texel[0] = array_layer(static_cast<std::uint8_t>(t.blend[i] & 0xFFu));
    texel[1] = static_cast<std::uint8_t>(t.blend[i] >> 8);
}

// The map of the second layers, once a tile holds one: the resident tiles hold none, so their slots are cleared from one buffer.
bool TerrainRenderer::Impl::make_blends(const RenderTile& t) {
    if (!soft || blends.valid() || std::ranges::none_of(t.blend, [](std::uint16_t v) { return (v >> 8) != 0; })) return false;
    const auto without = [&](const std::string& why) {
        soft = false;
        core::emit(core::Severity::Warning, "terrain", why + ": soft borders are drawn hard, by their dominant layers");
        return false;
    };
    r::TextureDesc td;
    td.type = r::TextureType::Texture2DArray;
    td.format = r::Format::RG8Unorm;
    td.width = td.height = samples + 1;
    td.layers = slots;
    td.usage = r::TextureUsage::Sampled | r::TextureUsage::Bindless | r::TextureUsage::CopyDest;
    td.residency = r::BindlessResidency::Global;
    td.name = "terrain-blends";
    blends = dev.create_texture(td);
    if (!blends.valid()) return without("the terrain's map of second layers of " + std::to_string(slots) + " slots was not made");
    std::string error;
    const std::uint32_t pitch = r::texture_copy_pitch(td.width * 2);
    const bool cleared = copy_slot(std::vector<std::uint8_t>(static_cast<std::size_t>(pitch) * td.height, 0), [&](r::CommandList& cl, r::BufferHandle buffer) {
        for (std::uint32_t k = 0; k < slots; ++k) {
            if (tiles[k] == nullptr) continue;
            r::TextureRegion region;
            region.layer = k;
            region.width = region.height = td.width;
            cl.copy_buffer_to_texture(buffer, 0, pitch, blends, region);
        }
    }, true, error);
    if (!cleared) { dev.destroy(blends); blends = {}; return without(error); }
    blends_index = dev.bindless_alias(dev.bindless_index(blends), r::kBindlessGlobalWindow);
    stats.surface_bytes += static_cast<std::uint64_t>(td.width) * td.height * slots * 2u;
    return true;
}

bool TerrainRenderer::Impl::upload(std::uint32_t slot, const RenderTile& t, std::string& error) {
    const std::uint32_t side = samples + 2, row = side * 2, pitch = r::texture_copy_pitch(row);
    const std::uint32_t qside = samples + 1, qpitch = r::texture_copy_pitch(qside), bpitch = r::texture_copy_pitch(qside * 2);
    (void)make_blends(t);
    const std::size_t heights_bytes = ((static_cast<std::size_t>(pitch) * side) + 511u) & ~std::size_t{511u};  // D3D12 places a copy at 512 bytes
    const std::size_t blends_at = blends.valid() ? (heights_bytes + static_cast<std::size_t>(qpitch) * qside + 511u) & ~std::size_t{511u} : 0u;
    std::vector<std::uint8_t> staging(blends.valid() ? blends_at + static_cast<std::size_t>(bpitch) * qside : heights_bytes + static_cast<std::size_t>(qpitch) * qside, 0);
    for (std::uint32_t z = 0; z < side; ++z)
        for (std::uint32_t x = 0; x < side; ++x) {
            const std::uint16_t c = t.codes[static_cast<std::size_t>(z) * side + x];
            staging[static_cast<std::size_t>(z) * pitch + x * 2] = static_cast<std::uint8_t>(c >> 8);
            staging[static_cast<std::size_t>(z) * pitch + x * 2 + 1] = static_cast<std::uint8_t>(c & 0xFFu);
        }
    // the surface map in array layers: a world layer without an array layer reads as the first
    for (std::uint32_t z = 0; z < qside; ++z)
        for (std::uint32_t x = 0; x < qside; ++x) {
            const std::size_t i = static_cast<std::size_t>(z) * qside + x;
            staging[heights_bytes + static_cast<std::size_t>(z) * qpitch + x] = array_layer(i < t.surface.size() ? t.surface[i] : std::uint8_t{0});
            if (blends.valid()) put_blend(t, i, staging.data() + blends_at + static_cast<std::size_t>(z) * bpitch + std::size_t{x} * 2);
        }
    const bool ok = copy_slot(staging, [&](r::CommandList& cl, r::BufferHandle buffer) {
        r::TextureRegion region;
        region.layer = slot;
        region.width = side;
        region.height = side;
        cl.copy_buffer_to_texture(buffer, 0, pitch, array, region);
        r::TextureRegion qregion;
        qregion.layer = slot;
        qregion.width = qside;
        qregion.height = qside;
        cl.copy_buffer_to_texture(buffer, heights_bytes, qpitch, surface, qregion);
        if (blends.valid()) cl.copy_buffer_to_texture(buffer, blends_at, bpitch, blends, qregion);
    }, true, error);
    if (ok && slot < sample_stale.size()) sample_stale[slot] = 1;
    return ok;
}

// Staging bytes copied into the slot arrays on the graphics queue, between ShaderRead states; the frames after it wait for it on the GPU.
bool TerrainRenderer::Impl::copy_slot(std::span<const std::uint8_t> staging, const std::function<void(r::CommandList&, r::BufferHandle)>& copies, bool surface_too, std::string& error) {
    r::BufferDesc bd;
    bd.size = staging.size();
    bd.usage = r::BufferUsage::CopySource;
    bd.memory = r::MemoryKind::Upload;
    bd.name = "terrain-slot-staging";
    reclaim();
    const r::BufferHandle buffer = dev.create_buffer(bd, staging);
    if (!buffer.valid()) { error = "the terrain's slot staging buffer was not made"; return false; }
    r::CommandList* cl = dev.create_command_list(r::QueueType::Graphics, "terrain-slot-upload");
    cl->begin();
    if (upload_prologue) upload_prologue(*cl);
    const std::uint32_t maps = !surface_too ? 1u : blends.valid() ? 3u : 2u;
    const r::TextureBarrier to_copy[] = {{array, array_state, r::ResourceState::CopyDest}, {surface, surface_state, r::ResourceState::CopyDest}, {blends, blends_state, r::ResourceState::CopyDest}};
    cl->barrier(std::span<const r::TextureBarrier>(to_copy, maps), {});
    copies(*cl, buffer);
    const r::TextureBarrier to_read[] = {{array, r::ResourceState::CopyDest, r::ResourceState::ShaderRead}, {surface, r::ResourceState::CopyDest, r::ResourceState::ShaderRead}, {blends, r::ResourceState::CopyDest, r::ResourceState::ShaderRead}};
    cl->barrier(std::span<const r::TextureBarrier>(to_read, maps), {});
    cl->end();
    r::CommandList* lists[] = {cl};
    r::wait_for_pause(dev);
    // the renderer orders the frames after the copy on the GPU, no CPU wait; the staging buffer goes once the GPU passed it
    const std::uint64_t fence = dev.submit(r::QueueType::Graphics, lists);
    rnd.order_after(r::QueueType::Graphics, fence);
    ++sample_revision;
    stats.upload_value = fence;
    pending.push_back(Pending{buffer, cl, fence});
    array_state = r::ResourceState::ShaderRead;
    if (surface_too) surface_state = r::ResourceState::ShaderRead;
    if (maps == 3u) blends_state = r::ResourceState::ShaderRead;
    stats.upload_bytes += staging.size();
    return true;
}

bool TerrainRenderer::Impl::upload_heights(std::uint32_t slot, const RenderTile& t, const TileRect& rect, std::string& error) {
    const std::int32_t last = static_cast<std::int32_t>(samples);
    const std::int32_t x0 = std::max(rect.x0, -1) + 1, z0 = std::max(rect.z0, -1) + 1, x1 = std::min(rect.x1, last) + 1, z1 = std::min(rect.z1, last) + 1;
    if (x0 > x1 || z0 > z1) return true;
    const std::uint32_t side = samples + 2, width = static_cast<std::uint32_t>(x1 - x0 + 1), height = static_cast<std::uint32_t>(z1 - z0 + 1), pitch = r::texture_copy_pitch(width * 2);
    std::vector<std::uint8_t> staging(static_cast<std::size_t>(pitch) * height, 0);
    for (std::uint32_t z = 0; z < height; ++z)
        for (std::uint32_t x = 0; x < width; ++x) {
            const std::uint16_t c = t.codes[(static_cast<std::size_t>(z0) + z) * side + static_cast<std::size_t>(x0) + x];
            staging[static_cast<std::size_t>(z) * pitch + x * 2] = static_cast<std::uint8_t>(c >> 8);
            staging[static_cast<std::size_t>(z) * pitch + x * 2 + 1] = static_cast<std::uint8_t>(c & 0xFFu);
        }
    const bool ok = copy_slot(staging, [&](r::CommandList& cl, r::BufferHandle buffer) {
        r::TextureRegion region;
        region.layer = slot;
        region.x = static_cast<std::uint32_t>(x0);
        region.y = static_cast<std::uint32_t>(z0);
        region.width = width;
        region.height = height;
        cl.copy_buffer_to_texture(buffer, 0, pitch, array, region);
    }, false, error);
    if (ok && slot < sample_stale.size()) sample_stale[slot] = 1;
    return ok;
}

bool TerrainRenderer::Impl::upload_surface(std::uint32_t slot, const RenderTile& t, const TileRect& changed, std::string& error) {
    const std::int32_t last = static_cast<std::int32_t>(samples) - 1;
    const TileRect rect = make_blends(t) ? TileRect{-1, -1, last, last} : changed;
    const std::int32_t x0 = std::max(rect.x0, -1) + 1, z0 = std::max(rect.z0, -1) + 1, x1 = std::min(rect.x1, last) + 1, z1 = std::min(rect.z1, last) + 1;
    if (x0 > x1 || z0 > z1) return true;
    const std::uint32_t side = samples + 1, width = static_cast<std::uint32_t>(x1 - x0 + 1), height = static_cast<std::uint32_t>(z1 - z0 + 1), pitch = r::texture_copy_pitch(width), bpitch = r::texture_copy_pitch(width * 2);
    const std::size_t blends_at = (static_cast<std::size_t>(pitch) * height + 511u) & ~std::size_t{511u};
    std::vector<std::uint8_t> staging(blends.valid() ? blends_at + static_cast<std::size_t>(bpitch) * height : static_cast<std::size_t>(pitch) * height, 0);
    for (std::uint32_t z = 0; z < height; ++z)
        for (std::uint32_t x = 0; x < width; ++x) {
            const std::size_t i = (static_cast<std::size_t>(z0) + z) * side + static_cast<std::size_t>(x0) + x;
            staging[static_cast<std::size_t>(z) * pitch + x] = array_layer(i < t.surface.size() ? t.surface[i] : std::uint8_t{0});
            if (blends.valid()) put_blend(t, i, staging.data() + blends_at + static_cast<std::size_t>(z) * bpitch + std::size_t{x} * 2);
        }
    const bool ok = copy_slot(staging, [&](r::CommandList& cl, r::BufferHandle buffer) {
        r::TextureRegion region;
        region.layer = slot;
        region.x = static_cast<std::uint32_t>(x0);
        region.y = static_cast<std::uint32_t>(z0);
        region.width = width;
        region.height = height;
        cl.copy_buffer_to_texture(buffer, 0, pitch, surface, region);
        if (blends.valid()) cl.copy_buffer_to_texture(buffer, blends_at, bpitch, blends, region);
    }, true, error);
    if (ok && slot < sample_stale.size()) sample_stale[slot] = 1;
    return ok;
}

// The pair of materials, plain or of the surface graph. On a texture slots device their window also holds this terrain's two arrays.
rn::GpuMaterial TerrainRenderer::Impl::plain_record(rn::GpuMaterial record) noexcept {
    record.variant &= ~static_cast<std::uint32_t>(rn::kLitStochastic);
    record.stochastic[0] = record.stochastic[1] = 0.0f;
    return record;
}

TerrainRenderer::Impl::MaterialSource TerrainRenderer::Impl::source_now() const {
    MaterialSource now = source;
    if (const rn::GpuMaterial* m = rnd.materials().record(material)) now.record.splat_sampler = m->splat_sampler;
    return now;
}

// A record's two materials: the solid ground's and the holes variant's
bool TerrainRenderer::Impl::make_pair(const MaterialSource& from, const rn::GpuMaterial& asked, const char* name, const char* holes_name, std::uint32_t& solid, std::uint32_t& holes, std::string& error) {
    rn::GpuMaterial record = asked;
    if (!from.has_graph) {
        solid = rnd.materials().add(key_name + name, record, rn::kTerrainShader, false, true, rn::MaterialStore::kAnyWindow, from.layers);
        holes = rnd.materials().add(key_name + holes_name, record, rn::kTerrainHolesShader, false, true, rn::MaterialStore::kAnyWindow, from.layers);
        return true;
    }
    record.variant &= ~static_cast<std::uint32_t>(rn::kLitTerrainMasks);  // a surface graph reads its masks behind a run-time branch: the bit is kLitGraphSnow there
    const auto load = [&](const char* suffix, const rn::PreparedTerrainGraph& graph, std::uint32_t& index) {
        return rn::load_terrain_graph_material(rnd.materials(), rnd.textures(), key_name + suffix, from.graph, graph, from.assets_dir, from.load, record, from.layers, index, error, from.load_import);
    };
    return load(name, (*from.graphs)[0], solid) && load(holes_name, (*from.graphs)[1], holes);
}

bool TerrainRenderer::Impl::make_materials(const MaterialSource& from, std::string& error) {
    JAGE_PROFILE_ZONE("terrain.materials", "terrain");
    const bool slot_device = dev.capabilities().binding == r::BindingModel::TextureSlots;
    rn::GpuMaterial rec = from.record;
    if (slot_device) { rec.mask_array = dev.bindless_index(array); rec.control_array = dev.bindless_index(surface); }
    if (!make_pair(from, rec, "-material", "-holes", material, holes_material, error)) return false;
    if ((rec.variant & rn::kLitStochastic) != 0) {
        if (!make_pair(from, plain_record(rec), "-plain-material", "-plain-holes", plain_material, plain_holes_material, error)) return false;
    } else {
        plain_material = material;
        plain_holes_material = holes_material;
    }
    if (!slot_device) return true;
    // the header names the arrays by their entries in the window, which every material shares as they hold one texture set
    const rn::GpuMaterial* placed = rnd.materials().record(material);
    const rn::GpuMaterial* holes = rnd.materials().record(holes_material);
    const rn::GpuMaterial* plain = rnd.materials().record(plain_material);
    const rn::GpuMaterial* plain_holes = rnd.materials().record(plain_holes_material);
    if (placed == nullptr || holes == nullptr || plain == nullptr || plain_holes == nullptr ||
        rnd.materials().window(material) != rnd.materials().window(holes_material) ||
        rnd.materials().window(material) != rnd.materials().window(plain_material) ||
        rnd.materials().window(material) != rnd.materials().window(plain_holes_material) ||
        placed->mask_array != holes->mask_array || placed->control_array != holes->control_array ||
        placed->mask_array != plain->mask_array || placed->control_array != plain->control_array ||
        placed->mask_array != plain_holes->mask_array || placed->control_array != plain_holes->control_array) {
        error = "the terrain's materials did not take one texture window";
        return false;
    }
    array_index = placed->mask_array;
    surface_index = placed->control_array;
    return true;
}

namespace {
std::mutex& terrain_mutex() { static std::mutex mutex; return mutex; }
std::vector<TerrainRenderer*>& live_terrain() { static std::vector<TerrainRenderer*> all; return all; }
}  // namespace

TerrainRenderer* TerrainRenderer::of(const renderer::Renderer& renderer) noexcept {
    const std::lock_guard lock(terrain_mutex());
    for (auto* t : live_terrain()) if (&t->impl_->rnd == &renderer && !t->impl_->near_of) return t;
    return nullptr;
}
std::uint64_t TerrainRenderer::tile_revision() const noexcept { return impl_->tile_revision; }
const scene::WorldTerrain& TerrainRenderer::block() const noexcept { return impl_->terrain; }
const scene::WorldGrid& TerrainRenderer::grid() const noexcept { return impl_->grid; }
std::shared_ptr<const RenderTile> TerrainRenderer::snapshot(std::uint32_t cx, std::uint32_t cz) const {
    const auto slot = slot_of(cx,cz);
    return slot == 0xFFFFFFFFu ? nullptr : impl_->tiles[slot];
}
TerrainRenderer::TerrainRenderer(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {
    const std::lock_guard lock(terrain_mutex());
    live_terrain().push_back(this);
}
TerrainRenderer::~TerrainRenderer() {
    {
        const std::lock_guard lock(terrain_mutex());
        std::erase(live_terrain(),this);
    }
    // Drain contact readers before the sampling implementation starts destruction.
    impl_->rnd.remove_clipmap_provider(impl_->clipmap.get());
    impl_->rnd.remove_terrain_sample_source(impl_.get());
}

std::unique_ptr<TerrainRenderer> TerrainRenderer::create(rn::Renderer& rnd, const scene::WorldTerrain& t, const scene::WorldGrid& g, std::uint32_t slots, const TerrainMaterial& m, std::string& error) {
    auto impl = std::make_unique<Impl>(rnd, t, g);
    Impl& s = *impl;
    s.samples = t.samples;
    if (!t.set || !tile_levels(t.samples, s.levels, error)) { if (error.empty()) error = "the world has no terrain block"; return nullptr; }
    s.slots = detail::TerrainPool::slot_count(slots);
    // the first name the renderer's mesh store does not hold: the keys count this renderer's terrains alone
    for (std::uint32_t n = 1; s.key_name.empty() || rnd.meshes().find(s.key_name + "-patch") != 0; ++n) s.key_name = "terrain-" + std::to_string(n);
    // the layers and the colour map in upload buffers, the surface material's graph and the slots' arrays: made on a job by StreamedTerrain::stage, else here
    const detail::TerrainStagePlan plan = detail::terrain_stage_plan(rnd);
    std::shared_ptr<detail::StagedTerrainMaterial> staged = m.staged;
    if (staged == nullptr || staged->plan != plan || staged->taken) {
        staged = std::make_shared<detail::StagedTerrainMaterial>();
        if (!detail::stage_terrain_material(m, plan, rnd.materials().global_keywords(), rnd.textures(), *staged, error)) return nullptr;
    }
    staged->taken = true;
    const bool slot_device = plan.slot_device;
    std::shared_ptr<detail::TerrainPool> pool = std::exchange(staged->pool, nullptr);
    if (pool == nullptr || pool->samples != t.samples || pool->slots != s.slots || !pool->heights.valid() || !pool->surface.valid()) pool = std::make_shared<detail::TerrainPool>(s.dev, slot_device, t.samples, s.slots);
    if (!pool->heights.valid()) { error = "the terrain's slot array of " + std::to_string(s.slots) + " slots was not made"; return nullptr; }
    if (!pool->surface.valid()) { error = "the terrain's surface array of " + std::to_string(s.slots) + " slots was not made"; return nullptr; }
    s.array = std::exchange(pool->heights, {});
    s.surface = std::exchange(pool->surface, {});
    if (!slot_device) {
        s.array_index = s.dev.bindless_alias(s.dev.bindless_index(s.array), r::kBindlessGlobalWindow);
        s.surface_index = s.dev.bindless_alias(s.dev.bindless_index(s.surface), r::kBindlessGlobalWindow);
    }
    s.array_bytes = static_cast<std::uint64_t>(t.samples + 2) * (t.samples + 2) * 2u * s.slots;
    // the surface maps: a quad's array layer (kCutQuad where cut) with the one-quad apron
    s.soft = !slot_device && !rnd.low_profile();
    s.stats.surface_bytes = static_cast<std::uint64_t>(t.samples + 1) * (t.samples + 1) * s.slots;
    std::vector<rn::GpuVertex> vertices;
    std::vector<std::uint32_t> indices;
    patch_mesh(vertices, indices);
    s.mesh = rnd.meshes().add_vertices(s.key_name + "-patch", vertices, indices);
    const auto mesh_bytes = [&](std::uint32_t mesh) { const rn::GpuMesh* m = rnd.meshes().mesh(mesh); return m == nullptr ? 0u : m->lods[0].vertex_count * sizeof(rn::GpuVertex) + m->lods[0].index_bytes(); };
    s.mesh_bytes = mesh_bytes(s.mesh);
    vertices.clear();
    indices.clear();
    // OpenGL ES hands a flat value from a triangle's last vertex (manual 08, "Flat values")
    face_patch_mesh(vertices, indices, s.dev.capabilities().backend == r::Backend::Gles);
    s.face_mesh = rnd.meshes().add_vertices(s.key_name + "-face-patch", vertices, indices);
    s.mesh_bytes += mesh_bytes(s.face_mesh);
    rn::GpuMaterial rec;
    rec.base_color[0] = m.color.r; rec.base_color[1] = m.color.g; rec.base_color[2] = m.color.b; rec.base_color[3] = 1;
    rec.smoothness = m.smoothness;
    rec.metallic = 0;
    if (m.specular_off) rec.features |= rn::GpuMaterial::kFeatureSpecularOff;
    // stochastic sampling: the cells form of JAGE/Terrain, the layers' means already in their records (manual 15, "Stochastic sampling");
    // the material's own switch over a prebaked table's, so a caller's --stochastic draws it
    const rn::StochasticSettings& stochastic = m.stochastic.enabled || !m.prebaked.valid ? m.stochastic : m.prebaked.stochastic;
    const bool cells_on = m.stochastic_sampling && stochastic.enabled;
    if (cells_on) { rec.variant |= rn::kLitStochastic; rec.stochastic[0] = rn::stochastic_word(stochastic); }
    rec.tiling_offset[0] = rec.tiling_offset[1] = 1.0f / std::max(m.tile, 0.01f);
    const detail::LayerArrays& la = staged->layers;
    s.clipmap = std::make_shared<JageTerrainClipmap>(t, g, m, la);
    float depth = 0, rise = 0, sink = 0;
    for (const rn::GpuTerrainLayer& layer : la.records)
        if (const float d = layer.mask_remap_offset[3]; layer.has_mask > 0) { depth = std::max(depth, d); rise = std::max(rise, d * (1 - layer.stochastic_mask_mean)); sink = std::max(sink, d * layer.stochastic_mask_mean); }
    if (depth > 0) { s.relief_state().depth = depth; s.relief_state().rise = rise; s.relief_state().sink = sink; }
    bool any_spec_off = m.specular_off;
    bool all_spec_off = m.specular_off;
    if (!la.records.empty()) {
        all_spec_off = true;
        for (const rn::GpuTerrainLayer& r : la.records) {
            const bool off = r.specular_off != 0.0f;
            any_spec_off = any_spec_off || off;
            all_spec_off = all_spec_off && off;
        }
    }
    s.all_specular_off = all_spec_off;
    s.heights_only = m.heights_only;
    s.mixed_specular_off = any_spec_off && !all_spec_off;
    if (s.all_specular_off) rec.features |= rn::GpuMaterial::kFeatureSpecularOff;
    if (!la.records.empty()) {
        s.layered = true;
        s.remap = la.remap;
        s.layer_present = la.layer_present;
        const auto take = [&](const char* name, const std::shared_ptr<rn::TextureStore::StagedArray>& a) {
            JAGE_PROFILE_ZONE("terrain.layer-array", "terrain");
            return a != nullptr ? rnd.textures().add_encoded_array(s.key_name + name, *a) : 0u;
        };
        rec.splat_array = take("-albedo", staged->albedo);
        rec.normal_array = take("-normal", staged->normal);
        if (staged->mask_layers != 0) { rec.mask_array = take("-mask", staged->mask); rec.flags |= rn::kMaskMap; if (!m.heights_only) rec.variant |= rn::kLitTerrainMasks; }
        if (rec.splat_array == 0 || (staged->has_normal && rec.normal_array == 0) || (staged->mask_layers != 0 && rec.mask_array == 0)) { error = "the terrain's layer arrays were not made"; return nullptr; }
        // the height blend's depth: the material's own over a prebaked table's, as the stochastic switch
        rec.height_transition = std::clamp(m.height_blend > 0.0f || !m.prebaked.valid ? m.height_blend : m.prebaked.height_blend, 0.0f, 1.0f);
        // layers with a depth meet by their heights without being told to
        if (rec.height_transition <= 0.0f && std::ranges::any_of(la.records, [](const rn::GpuTerrainLayer& l) { return l.has_mask != 0.0f && l.mask_remap_offset[3] > 0.0f; })) rec.height_transition = detail::kDepthBlend;
        if (rec.height_transition > 0.0f && staged->mask_layers != 0) rec.flags |= rn::kHeightBlend;
        s.stats.mask_layers = staged->mask_layers;
        s.stats.mask_bytes = la.mask_bytes;
        assets::SamplerSettings ss;
        ss.filter = assets::TextureFilter::Trilinear;
        ss.aniso = 16;
        rec.splat_sampler = rnd.textures().material_sampler(ss, s.key_name + "-albedo");
        s.stats.layers = static_cast<std::uint32_t>(la.records.size());
        s.stats.layer_size = la.size;
        s.stats.layer_bytes = la.bytes;
        s.stats.encode_ms = la.ms;
        s.first_inverse_tile = la.records[0].splat_st[0];
        // square cells of `scale` repeats of layer 0 along x, rounded to a whole number in kLayerWrap: a move of the render origin moves whole cells
        if (cells_on) {
            const double repeats = std::round(static_cast<double>(kLayerWrap) * std::fabs(static_cast<double>(la.records[0].splat_st[0])));
            s.stochastic_cells = core::saturate_cast<std::uint32_t>(std::clamp(std::round(repeats / static_cast<double>(std::max(stochastic.scale, 0.0625f))), 1.0, 1048576.0));
            rec.stochastic[1] = static_cast<float>(s.stochastic_cells);
        }
        if (staged->has_colour) {
            s.stats.colour_bytes += staged->colour_bytes;
            rec.base_map = take("-colour", staged->colour);
            if (rn::feature_refusal(s.dev.capabilities(), "gi.scene_clipmap").empty()) s.clipmap->colour_map(staged->clipmap_colour, staged->clipmap_colour_srgb);
            if (rec.base_map == 0) { error = (m.colour_map_file.empty() ? std::string() : m.colour_map_file + ": ") + "the terrain's colour map texture was not made"; return nullptr; }
            rec.sampler = rnd.sampler_index(true, false);
            s.world_inverse_x = 1.0f / static_cast<float>(m.colour_quads_x != 0 ? m.colour_quads_x : g.count_x * (t.samples - 1));
            s.world_inverse_z = 1.0f / static_cast<float>(m.colour_quads_z != 0 ? m.colour_quads_z : g.count_z * (t.samples - 1));
        }
    } else if (m.image_width != 0 && m.image_rgba.size() == static_cast<std::size_t>(m.image_width) * m.image_height * 4u) {
        s.albedo = rnd.textures().add_rgba8(s.key_name + "-image", m.image_width, m.image_height, m.image_rgba, true);
        rec.base_map = s.albedo;
        rec.sampler = rnd.sampler_index(true, true);
    }
    Impl::MaterialSource& src = s.source;
    src.record = rec;
    src.layers = la.records;
    if (staged->has_graph) {
        const std::string& assets_dir = staged->surface_assets_dir;
        src.graph = std::move(staged->surface);
        src.graphs = staged->graphs;
        src.has_graph = true;
        src.assets_dir = assets_dir;
        src.load = m.surface_texture_load
            ? m.surface_texture_load
            : rn::MaterialTextureLoader([assets_dir](const std::string& reference, assets::Image& out) -> bool {
                  const std::string full = platform::is_absolute(reference) ? reference : platform::join(assets_dir, reference);
                  std::vector<std::uint8_t> bytes;
                  std::string derr;
                  return platform::read_file(full, bytes) && assets::decode_image(bytes, out, derr);
              });
        src.load_import = m.surface_texture_import_load;
    }
    if (!s.make_materials(src, error)) return nullptr;
    s.tiles.resize(s.slots);
    s.sample_stale.assign(s.slots, 0);
    s.slot_by_chunk.assign(static_cast<std::size_t>(g.count_x) * g.count_z, 0xFFFFFFFFu);
    s.drawn.assign(static_cast<std::size_t>(g.count_x) * g.count_z, 0);
    s.free_after.assign(s.slots, 0);
    s.view.assign(s.slots, nullptr);
    s.stats.slots = s.slots;
    rnd.add_clipmap_provider(s.clipmap.get());
    rnd.add_procedural_source(impl.get());
    rnd.add_terrain_sample_source(impl.get());
    return std::unique_ptr<TerrainRenderer>(new TerrainRenderer(std::move(impl)));
}

std::shared_ptr<RenderTile> TerrainRenderer::Impl::retire_slot(std::uint32_t slot) noexcept {
    view[slot] = nullptr;
    free_after[slot] = rnd.frame_index() + detail::kFramesInFlight;
    --stats.resident;
    return std::move(tiles[slot]);
}

bool TerrainRenderer::add(RenderTile tile, std::string& error) {
    Impl& s = *impl_;
    if (tile.samples != s.samples || tile.codes.size() != static_cast<std::size_t>(s.samples + 2) * (s.samples + 2)) { error = "a tile of " + std::to_string(tile.samples) + " samples in a pool of " + std::to_string(s.samples); return false; }
    if (tile.cx >= s.grid.count_x || tile.cz >= s.grid.count_z) { error = "a tile at " + std::to_string(tile.cx) + "_" + std::to_string(tile.cz) + " outside the grid"; return false; }
    // a replacement goes into a free slot; the resident tile leaves only once it is in
    std::uint32_t slot = s.slots;
    for (std::uint32_t k = 0; k < s.slots && slot == s.slots; ++k) if (s.tiles[k] == nullptr && s.free_after[k] <= s.rnd.frame_index()) slot = k;
    if (slot == s.slots) { error = "every one of the " + std::to_string(s.slots) + " terrain slots is taken or still read by a frame in flight"; return false; }
    if (!s.upload(slot, tile, error)) return false;
    const std::size_t cell = static_cast<std::size_t>(tile.cz) * s.grid.count_x + tile.cx;
    auto next = std::make_shared<RenderTile>(std::move(tile));
    std::shared_ptr<RenderTile> retired;
    {
        const std::lock_guard lock(s.contact_mutex);
        const auto old = s.slot_by_chunk[cell];
        if (old != 0xFFFFFFFFu) retired = s.retire_slot(old);
        next->ground_revision = ++s.tile_revision;
        s.tiles[slot] = std::move(next);
        s.view[slot] = s.tiles[slot].get();
        s.slot_by_chunk[cell] = slot;
        s.drawn[cell] = 1;
        s.clipmap->set(cell, s.tiles[slot]);
        ++s.stats.resident;
    }
    s.relief_chunk(s.tiles[slot]->cx, s.tiles[slot]->cz);
    return true;
}

bool TerrainRenderer::update(std::uint32_t cx, std::uint32_t cz, const TileRect& rect, std::span<const std::uint16_t> codes, std::uint32_t apron, std::string& error) {
    Impl& s = *impl_;
    const std::uint32_t slot = slot_of(cx, cz);
    if (slot == 0xFFFFFFFFu) { error = "the tile " + std::to_string(cx) + "_" + std::to_string(cz) + " is not resident"; return false; }
    // only this thread writes the tiles: the copy needs no lock
    auto tile = std::make_shared<RenderTile>(*s.tiles[slot]);
    update_tile_codes(s.terrain, rect, codes, apron, *tile);
    tile->ground_revision = ++s.tile_revision;
    {
        const std::lock_guard lock(s.contact_mutex);
        s.tiles[slot] = tile;
        s.view[slot] = tile.get();
        s.clipmap->edit(static_cast<std::size_t>(cz) * s.grid.count_x + cx, std::move(tile), rect);
    }
    if (s.slot_edits.size() != s.slots) s.slot_edits.assign(s.slots, 0);
    ++s.slot_edits[slot];
    s.relief_heights_changed();
    return s.upload_heights(slot, *s.tiles[slot], rect, error);
}

bool TerrainRenderer::update_surface(std::uint32_t cx, std::uint32_t cz, const TileRect& rect, std::span<const std::uint8_t> quads, std::string& error, std::span<const std::uint16_t> blend) {
    Impl& s = *impl_;
    const std::uint32_t slot = slot_of(cx, cz);
    if (slot == 0xFFFFFFFFu) { error = "the tile " + std::to_string(cx) + "_" + std::to_string(cz) + " is not resident"; return false; }
    if (quads.size() != static_cast<std::size_t>(s.samples + 1) * (s.samples + 1)) { error = "a tile's surface map of " + std::to_string(quads.size()) + " quads, not " + std::to_string(s.samples + 1) + "^2"; return false; }
    auto tile = std::make_shared<RenderTile>(*s.tiles[slot]);
    update_tile_surface(rect, quads, *tile, blend);
    if ((tile->cut_quads || s.tiles[slot]->cut_quads) &&
        !std::equal(tile->surface.begin(),tile->surface.end(),s.tiles[slot]->surface.begin(),s.tiles[slot]->surface.end(),
                    [](auto a,auto b) { return (a == kCutQuad) == (b == kCutQuad); })) tile->ground_revision = ++s.tile_revision;
    {
        const std::lock_guard lock(s.contact_mutex);
        s.tiles[slot] = tile;
        s.view[slot] = tile.get();
        s.clipmap->edit(static_cast<std::size_t>(cz) * s.grid.count_x + cx, std::move(tile), {rect.x0, rect.z0, rect.x1 + 1, rect.z1 + 1});
    }
    if (s.slot_edits.size() != s.slots) s.slot_edits.assign(s.slots, 0);
    ++s.slot_edits[slot];
    const std::int32_t x = static_cast<std::int32_t>(cx * (s.samples - 1)), z = static_cast<std::int32_t>(cz * (s.samples - 1));
    s.relief_dirty({x + rect.x0 - 1, z + rect.z0 - 1, x + rect.x1 + 2, z + rect.z1 + 2});
    return s.upload_surface(slot, *s.tiles[slot], rect, error);
}

void TerrainRenderer::remove(std::uint32_t cx, std::uint32_t cz) {
    Impl& s = *impl_;
    const std::uint32_t slot = slot_of(cx, cz);
    if (slot == 0xFFFFFFFFu) return;
    const std::size_t cell = static_cast<std::size_t>(cz) * s.grid.count_x + cx;
    std::shared_ptr<RenderTile> retired;
    {
        const std::lock_guard lock(s.contact_mutex);
        ++s.tile_revision;
        s.slot_by_chunk[cell] = 0xFFFFFFFFu;
        s.drawn[cell] = 0;
        s.clipmap->set(cell, nullptr);
        retired = s.retire_slot(slot);
    }
    s.relief_chunk(cx, cz);
}

std::uint32_t TerrainRenderer::slot_edits(std::uint32_t slot) const noexcept { return slot < impl_->slot_edits.size() ? impl_->slot_edits[slot] : 0u; }

std::uint32_t TerrainRenderer::slot_of(std::uint32_t cx, std::uint32_t cz) const noexcept {
    if (cx >= impl_->grid.count_x || cz >= impl_->grid.count_z) return 0xFFFFFFFFu;
    return impl_->slot_by_chunk[static_cast<std::size_t>(cz) * impl_->grid.count_x + cx];
}

bool TerrainRenderer::set_far(const TerrainRenderer& near, std::string& error) {
    Impl& s = *impl_;
    Impl& n = *near.impl_;
    if (&s == &n || &s.rnd != &n.rnd) {
        error = "a far terrain pairs with a different near terrain on the same renderer";
        return false;
    }
    if (s.near_of != nullptr || s.far_of != nullptr || s.orphaned || n.near_of != nullptr || n.far_of != nullptr || n.orphaned) {
        error = "set_far requires two unpaired, live terrains";
        return false;
    }
    if (s.stats.resident != 0) {
        error = "set_far must be called before adding far terrain tiles";
        return false;
    }
    const std::uint32_t stride = (n.samples - 1) * (s.samples - 1) == 0 ? 0 : jage::core::saturate_cast<std::uint32_t>(std::round(s.grid.cell / (n.grid.cell / static_cast<double>(n.samples - 1)) / (s.samples - 1)));
    if (stride < 2 || !std::has_single_bit(stride) || (n.samples - 1) % stride != 0 || s.terrain.quantum != n.terrain.quantum || s.terrain.base != n.terrain.base) {
        error = "a far terrain's samples are a power of two of the near one's apart on the same grid of codes";
        return false;
    }
    if ((n.samples - 1) / stride < kPatchQuads) {
        error = "a far terrain's finest node lies in one near chunk: near tiles of " + std::to_string(kPatchQuads * stride + 1) + " samples or more";
        return false;
    }
    // near's material: its colour map at near's extent, plus remap and specular-off flags for mixed layers
    if (s.dev.capabilities().binding == r::BindingModel::TextureSlots) {
        // a pair of its own from what near's was made of: the far draws need the far arrays in their window
        if (!s.make_materials(n.source_now(), error)) return false;
    } else {
        s.material = n.material;
        s.holes_material = n.holes_material;
        s.plain_material = n.plain_material;
        s.plain_holes_material = n.plain_holes_material;
    }
    s.clipmap->set_far(n.clipmap);
    s.near_of = &n;
    n.far_of = &s;
    s.rnd.remove_terrain_sample_source(&s);
    s.cover = FarCover{&n.drawn, n.grid.count_x, n.grid.count_z, (n.samples - 1) / stride, 0};
    s.range_scale = static_cast<float>(stride);
    s.remap = n.remap;
    s.layer_present = n.layer_present;
    s.all_specular_off = n.all_specular_off;
    s.heights_only = n.heights_only;
    s.mixed_specular_off = n.mixed_specular_off;
    s.stochastic_cells = n.stochastic_cells;
    s.world_inverse_x = n.world_inverse_x * static_cast<float>(stride);
    s.world_inverse_z = n.world_inverse_z * static_cast<float>(stride);
    return true;
}

void TerrainRenderer::set_morph_top(bool on) noexcept { impl_->morph_top = on; }
void TerrainRenderer::set_rendering_layers(std::uint32_t mask) noexcept { impl_->rendering_layers = mask; }
std::uint32_t TerrainRenderer::rendering_layers() const noexcept { return impl_->layers(); }

bool TerrainRenderer::slot_free() const noexcept {
    const Impl& s = *impl_;
    for (std::uint32_t k = 0; k < s.slots; ++k) if (s.tiles[k] == nullptr && s.free_after[k] <= s.rnd.frame_index()) return true;
    return false;
}
bool TerrainRenderer::resident(std::uint32_t cx, std::uint32_t cz) const noexcept { return slot_of(cx, cz) != 0xFFFFFFFFu; }
TerrainGround TerrainRenderer::ground() const {
    const Impl& m = *impl_;
    TerrainGround g;
    g.codes = m.array;
    g.surface = m.surface;
    g.quads = m.samples > 0 ? m.samples - 1 : 0;
    g.base = m.terrain.base;
    g.quantum = m.terrain.quantum;
    g.spacing = g.quads > 0 ? m.grid.cell / g.quads : 0.0;
    // as the slot upload maps the surface map: no remap keeps the world layer
    for (std::size_t i = 0; i < g.remap.size(); ++i) g.remap[i] = i == kCutQuad ? kCutQuad : m.remap.empty() ? static_cast<std::uint8_t>(i) : i < m.remap.size() ? m.remap[i] : std::uint8_t{0};
    g.codes_index = m.array_index;
    g.surface_index = m.surface_index;
    for (const renderer::GpuTerrainLayer& l : m.source.layers) g.means.push_back({l.diffuse_remap_scale[0], l.diffuse_remap_scale[1], l.diffuse_remap_scale[2]});
    if (g.means.empty()) {
        const renderer::GpuMaterial* rec = m.rnd.materials().record(m.material);
        const float c[3] = {rec != nullptr ? rec->base_color[0] : 0.42f, rec != nullptr ? rec->base_color[1] : 0.46f, rec != nullptr ? rec->base_color[2] : 0.34f};
        g.means.push_back({c[0], c[1], c[2]});
    }
    return g;
}

const RenderTile* TerrainRenderer::tile(std::uint32_t cx, std::uint32_t cz) const noexcept { const std::uint32_t k = slot_of(cx, cz); return k == 0xFFFFFFFFu ? nullptr : impl_->tiles[k].get(); }
void TerrainRenderer::set_level_tint(bool on) noexcept { impl_->tint = on; }
void TerrainRenderer::set_morph(bool on) noexcept { impl_->morph = on; }
void TerrainRenderer::set_uniform_level(int level) noexcept { impl_->uniform = level; }
void TerrainRenderer::set_hole_casters(bool on) noexcept { impl_->hole_casters = on; }
void TerrainRenderer::set_upload_prologue(std::function<void(r::CommandList&)> prologue) { impl_->upload_prologue = std::move(prologue); }
const TerrainStats& TerrainRenderer::stats() const noexcept { return impl_->stats; }
std::uint64_t TerrainRenderer::clipmap_colour_bytes() const noexcept { return impl_->clipmap->colour_bytes(); }
const SampleFrame& TerrainRenderer::last_frame() const noexcept { return impl_->frame; }
const std::vector<TerrainNode>& TerrainRenderer::last_nodes() const noexcept { return impl_->nodes; }
std::span<const std::uint32_t> TerrainRenderer::last_draw_order() const noexcept { return impl_->draw_order; }
std::span<const RenderTile* const> TerrainRenderer::slots() const noexcept { return impl_->view; }

namespace {
using detail::Probe;
bool probe_compute_supported(r::Device& dev, Probe& p, const char* entry, std::string_view fallback, std::string& error) {
    if (p.tried) return p.supported;
    p.tried = true;
    const r::Capabilities& caps = dev.capabilities();
    if (!caps.compute) {
        if (caps.backend != r::Backend::Null) (void)r::compute_family_supported(caps, "terrain_cdlod", {}, fallback, "terrain");
        return false;
    }
    shaders::CompileRequest req;
    req.source_path = shader_path();
    req.search_paths.push_back(platform::join(shaders::engine_library_path(), "rhi"));
    req.search_paths.push_back(platform::join(shaders::engine_library_path(), "renderer"));
    req.entry = entry;
    req.stage = shaders::Stage::Compute;
    req.target = r::shader_target(dev);
    if (std::string_view(entry) == "csTerrainSurface" || std::string_view(entry) == "csTerrainSampleAt")
        req.defines.emplace_back("JAGE_TERRAIN_SAMPLE_CELLS=1");
    req.site = "terrain/render.cpp";
    p.result = shaders::compile(req);
    if (!p.result.ok) { error = std::string("terrain_cdlod.slang ") + entry + ": " + p.result.diagnostics; return false; }
    std::uint32_t tg[3] = {1, 1, 1};
    if (p.result.threadgroup.size() == 3) for (int i = 0; i < 3; ++i) tg[i] = p.result.threadgroup[static_cast<std::size_t>(i)];
    const r::ComputeEntryNeeds needs = r::compute_entry_needs(entry, p.result.compute_storage_buffers, p.result.compute_storage_images, tg, p.result.shared_memory_bytes);
    if (!r::compute_family_supported(caps, "terrain_cdlod", {&needs, 1}, fallback, "terrain")) {
        p.result = {};
        return false;
    }
    p.supported = true;
    return true;
}
}  // namespace

namespace detail {
// One of the shader's probe entries over `in` (32-bit words) into `count * floats` floats, synchronously: the tests' GPU halves
bool run_probe(r::Device& dev, Probe& p, const char* entry, std::vector<std::uint32_t> in, std::uint32_t count, std::uint32_t floats, r::BufferHandle layers, r::TextureHandle heights, std::uint64_t slot_copy, std::vector<float>& out, std::string& error) {
    if (!p.pipeline.valid()) {
        if (!p.result.ok) {
            shaders::CompileRequest req;
            req.source_path = shader_path();
            req.search_paths.push_back(platform::join(shaders::engine_library_path(), "rhi"));
            req.search_paths.push_back(platform::join(shaders::engine_library_path(), "renderer"));
            req.entry = entry;
            req.stage = shaders::Stage::Compute;
            req.target = r::shader_target(dev);
            if (std::string_view(entry) == "csTerrainSurface" || std::string_view(entry) == "csTerrainSampleAt")
                req.defines.emplace_back("JAGE_TERRAIN_SAMPLE_CELLS=1");
            req.site = "terrain/render.cpp";
            p.result = shaders::compile(req);
            if (!p.result.ok) { error = std::string("terrain_cdlod.slang ") + entry + ": " + p.result.diagnostics; return false; }
        }
        p.bindings.clear();
        for (const shaders::Binding& b : p.result.bindings) p.bindings.push_back(r::ShaderBinding{b.name, binding_kind(b.kind), b.set, b.slot, b.size, b.writable, b.texture});
        r::ShaderDesc sd;
        sd.stage = r::ShaderStage::Compute;
        sd.code = p.result.code;
        sd.entry = shaders::entry_function_name(entry);
        sd.bindings = p.bindings;
        if (p.result.threadgroup.size() == 3) for (int i = 0; i < 3; ++i) sd.threadgroup[i] = p.result.threadgroup[static_cast<std::size_t>(i)];
        sd.code_hash = p.result.key;
        sd.name = entry;
        p.shader = dev.create_shader(sd);
        if (p.shader == nullptr) { error = std::string("create_shader failed for ") + entry; return false; }
        r::ComputePipelineDesc cd;
        cd.compute = p.shader.get();
        cd.name = entry;
        p.pipeline = dev.create_compute_pipeline(cd);
        if (!p.pipeline.valid()) { error = std::string(entry) + ": no pipeline"; return false; }
    }
    r::BufferDesc ib;
    ib.size = std::max<std::uint64_t>(in.size() * 4, 256);
    ib.usage = r::BufferUsage::Storage;
    ib.memory = r::MemoryKind::Upload;
    ib.name = "terrain-probe-in";
    in.resize(static_cast<std::size_t>(ib.size / 4), 0);
    const r::BufferHandle input = dev.create_buffer(ib, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(in.data()), in.size() * 4));
    r::BufferDesc ob;
    ob.size = std::max<std::uint64_t>(static_cast<std::uint64_t>(count) * floats * 4, 256);
    ob.usage = r::BufferUsage::Storage | r::BufferUsage::CopySource;
    ob.name = "terrain-probe-out";
    const r::BufferHandle output = dev.create_buffer(ob);
    r::BufferDesc rb;
    rb.size = ob.size;
    rb.usage = r::BufferUsage::CopyDest;
    rb.memory = r::MemoryKind::Readback;
    rb.name = "terrain-probe-readback";
    const r::BufferHandle readback = dev.create_buffer(rb);
    r::CommandList* cl = dev.create_command_list(r::QueueType::Graphics, "terrain-probe");
    cl->begin();
    cl->begin_compute_pass(r::ComputePassDesc{});
    cl->set_pipeline(p.pipeline);
    for (const r::ShaderBinding& b : p.bindings) {
        if (b.name == "gNormalsOut") cl->set_parameter_buffer(r::BindingKind::StorageBuffer, b.slot, output, 0);
        else if (b.name == "gTerrainLayers") { if (layers.valid()) cl->set_parameter_buffer(r::BindingKind::StorageBuffer, b.slot, layers, 0); }
        else if (b.name == "gDrawBuffer") cl->set_parameter_buffer(r::BindingKind::StorageBuffer, b.slot, input, 0);
        else if (b.name == "gTerrainHeights") { if (heights.valid()) cl->set_parameter_texture(r::BindingKind::Texture, b.slot, heights, r::TextureRange{}); }
    }
    cl->dispatch((count + 63) / 64, 1, 1);
    cl->end_compute_pass();
    const r::BufferBarrier to_copy[] = {{output, r::ResourceState::ShaderWrite, r::ResourceState::CopySource}};
    cl->barrier({}, to_copy);
    cl->copy_buffer(output, 0, readback, 0, ob.size);
    cl->end();
    r::CommandList* lists[] = {cl};
    // the dispatch reads the slots through the bindless table: on the GPU after the newest slot copy
    if (slot_copy != 0) dev.queue_wait(r::QueueType::Graphics, r::QueueType::Graphics, slot_copy);
    const std::uint64_t fence = dev.submit(r::QueueType::Graphics, lists);
    dev.wait(r::QueueType::Graphics, fence);
    const void* mapped = dev.map(readback);
    out.assign(static_cast<std::size_t>(count) * floats, 0.0f);
    if (mapped != nullptr) std::memcpy(out.data(), mapped, out.size() * 4);
    dev.unmap(readback);
    dev.destroy_command_list(cl);
    for (const r::BufferHandle b : {input, output, readback}) dev.destroy(b);
    if (mapped == nullptr) { error = "the probe did not read back"; return false; }
    if (const std::string gpu = r::gpu_error_text(dev); !gpu.empty()) { error = gpu; return false; }
    return true;
}
}  // namespace detail

namespace {
bool compile_stage(r::Device& dev, const char* file, const char* entry, shaders::Stage stage, shaders::CompileResult& result, std::vector<r::ShaderBinding>& bindings, std::unique_ptr<r::ShaderObject>& object, std::string& error, std::span<const std::string_view> defines = {}) {
    shaders::CompileRequest req;
    req.source_path = platform::join(platform::join(shaders::engine_library_path(), "renderer"), file);
    req.search_paths.push_back(platform::join(shaders::engine_library_path(), "rhi"));
    req.search_paths.push_back(platform::join(shaders::engine_library_path(), "renderer"));
    req.entry = entry;
    req.stage = stage;
    req.target = r::shader_target(dev);
    for (const std::string_view d : defines) req.defines.emplace_back(d);
    req.site = "terrain/render.cpp";
    const shaders::UncheckedAnswers for_a_frame;
    result = shaders::compile(req);
    if (!result.ok) { error = std::string(file) + " " + entry + ": " + result.diagnostics; return false; }
    bindings.clear();
    for (const shaders::Binding& b : result.bindings) bindings.push_back(r::ShaderBinding{b.name, binding_kind(b.kind), b.set, b.slot, b.size, b.writable, b.texture});
    r::ShaderDesc sd;
    sd.stage = stage == shaders::Stage::Vertex ? r::ShaderStage::Vertex : r::ShaderStage::Fragment;
    sd.code = result.code;
    sd.entry = shaders::entry_function_name(entry);
    sd.bindings = bindings;
    sd.code_hash = result.key;
    sd.name = entry;
    object = dev.create_shader(sd);
    if (object == nullptr) { error = std::string("create_shader failed for ") + entry; return false; }
    return true;
}

// csTerrainNormals's fragment form (fsTerrainNormals): the entries into an RGBA32Uint target 64 texels wide, read back as floats
bool run_normals_fragment(r::Device& dev, Probe& p, std::vector<std::uint32_t> in, std::uint32_t count, r::TextureHandle heights, std::uint32_t window, std::uint64_t slot_copy, std::vector<float>& out, std::string& error) {
    if (!p.pipeline.valid()) {
        if (!compile_stage(dev, "terrain_cdlod.slang", "vsTerrainProbe", shaders::Stage::Vertex, p.vertex_result, p.vertex_bindings, p.vertex, error) ||
            !compile_stage(dev, "terrain_cdlod.slang", "fsTerrainNormals", shaders::Stage::Fragment, p.result, p.bindings, p.shader, error))
            return false;
        r::GraphicsPipelineDesc pd;
        pd.vertex = p.vertex.get();
        pd.fragment = p.shader.get();
        pd.raster.cull = r::CullMode::None;
        pd.samples = 1;
        pd.color_count = 1;
        pd.color_formats[0] = r::Format::RGBA32Uint;
        pd.name = "terrain-normals-probe";
        p.pipeline = dev.create_graphics_pipeline(pd);
        if (!p.pipeline.valid()) { error = "fsTerrainNormals: no pipeline"; return false; }
    }
    constexpr std::uint32_t kWidth = 64;
    const std::uint32_t rows = std::max(1u, (count + kWidth - 1) / kWidth);
    r::BufferDesc ib;
    ib.size = std::max<std::uint64_t>(in.size() * 4, 256);
    ib.usage = r::BufferUsage::Storage;
    ib.memory = r::MemoryKind::Upload;
    ib.name = "terrain-probe-in";
    in.resize(static_cast<std::size_t>(ib.size / 4), 0);
    const r::BufferHandle input = dev.create_buffer(ib, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(in.data()), in.size() * 4));
    r::TextureDesc td;
    td.format = r::Format::RGBA32Uint;
    td.width = kWidth;
    td.height = rows;
    td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::CopySource;
    td.name = "terrain-probe-target";
    const r::TextureHandle target = dev.create_texture(td);
    const std::uint32_t pitch = r::texture_copy_pitch(kWidth * 16);
    r::BufferDesc rb;
    rb.size = std::uint64_t{pitch} * rows;
    rb.usage = r::BufferUsage::CopyDest;
    rb.memory = r::MemoryKind::Readback;
    rb.name = "terrain-probe-readback";
    const r::BufferHandle readback = dev.create_buffer(rb);
    r::CommandList* cl = dev.create_command_list(r::QueueType::Graphics, "terrain-probe");
    cl->begin();
    const r::TextureBarrier to_target{target, r::ResourceState::Undefined, r::ResourceState::RenderTarget};
    cl->barrier(std::span<const r::TextureBarrier>(&to_target, 1), {});
    r::RenderPassDesc rp;
    rp.name = "terrain-normals-probe";
    rp.color_count = 1;
    rp.colors[0].texture = target;
    rp.colors[0].load = r::LoadOp::Clear;
    std::fill(std::begin(rp.colors[0].clear), std::end(rp.colors[0].clear), 0.0f);
    cl->begin_render_pass(rp);
    cl->set_pipeline(p.pipeline);
    cl->set_viewport(r::Viewport{0, 0, static_cast<float>(kWidth), static_cast<float>(rows), 0, 1});
    cl->set_scissor(r::Rect{0, 0, kWidth, rows});
    if (window != r::kInvalidBindless) cl->set_bindless_window(window, 0);
    if (heights.valid()) cl->use_resources(std::span<const r::TextureHandle>(&heights, 1), {});
    for (const r::ShaderBinding& b : p.bindings) if (b.name == "gDrawBuffer") cl->set_parameter_buffer(r::BindingKind::StorageBuffer, b.slot, input, 0);
    cl->draw(3, 1, 0, 0);
    cl->end_render_pass();
    const r::TextureBarrier to_copy{target, r::ResourceState::RenderTarget, r::ResourceState::CopySource};
    cl->barrier(std::span<const r::TextureBarrier>(&to_copy, 1), {});
    r::TextureRegion region;
    region.width = kWidth;
    region.height = rows;
    cl->copy_texture_to_buffer(target, region, readback, 0, pitch);
    cl->end();
    r::CommandList* lists[] = {cl};
    if (slot_copy != 0) dev.queue_wait(r::QueueType::Graphics, r::QueueType::Graphics, slot_copy);
    dev.wait(r::QueueType::Graphics, dev.submit(r::QueueType::Graphics, lists));
    const auto* mapped = static_cast<const std::uint8_t*>(dev.map(readback));
    out.assign(static_cast<std::size_t>(count) * 3, 0.0f);
    if (mapped != nullptr)
        for (std::uint32_t e = 0; e < count; ++e) std::memcpy(&out[std::size_t{e} * 3], mapped + std::uint64_t{pitch} * (e / kWidth) + (e % kWidth) * 16, 12);
    dev.unmap(readback);
    dev.destroy_command_list(cl);
    dev.destroy(input);
    dev.destroy(readback);
    dev.destroy(target);
    if (mapped == nullptr) { error = "the probe did not read back"; return false; }
    if (const std::string gpu = r::gpu_error_text(dev); !gpu.empty()) { error = gpu; return false; }
    return true;
}
}  // namespace

// csTerrainSampleAt's fragment form (fsTerrainSampleAt): a block of 4 x 2 texels a point in an RGBA32Uint target, three of a row read back as floats
bool detail::run_sample_fragment(r::Device& dev, Probe& p, std::vector<std::uint32_t> in, std::uint32_t count, std::span<const std::uint32_t> records,
                                 std::uint32_t window, std::uint64_t slot_copy, std::vector<float>& out, std::string& error) {
    if (!p.pipeline.valid()) {
        constexpr std::string_view kSampleDefines[] = {"JAGE_TERRAIN_SAMPLE_CELLS=1"};
        if (!compile_stage(dev, "terrain_sample_probe.slang", "vsTerrainSampleProbe", shaders::Stage::Vertex, p.vertex_result, p.vertex_bindings, p.vertex, error) ||
            !compile_stage(dev, "terrain_sample_probe.slang", "fsTerrainSampleAt", shaders::Stage::Fragment, p.result, p.bindings, p.shader, error, kSampleDefines))
            return false;
        r::GraphicsPipelineDesc pd;
        pd.vertex = p.vertex.get();
        pd.fragment = p.shader.get();
        pd.raster.cull = r::CullMode::None;
        pd.samples = 1;
        pd.color_count = 1;
        pd.color_formats[0] = r::Format::RGBA32Uint;
        pd.name = "terrain-sample-probe";
        p.pipeline = dev.create_graphics_pipeline(pd);
        if (!p.pipeline.valid()) { error = "fsTerrainSampleAt: no pipeline"; return false; }
    }
    constexpr std::uint32_t kPoints = 32, kWidth = kPoints * 4;
    const std::uint32_t rows = std::max(1u, (count + kPoints - 1) / kPoints) * 2;
    const auto storage = [&](std::span<const std::uint32_t> words, const char* name) {
        std::vector<std::uint32_t> padded(words.begin(), words.end());
        padded.resize(std::max<std::size_t>((padded.size() + 3u) & ~std::size_t{3u}, 64u), 0u);
        r::BufferDesc bd;
        bd.size = padded.size() * 4u;
        bd.usage = r::BufferUsage::Storage;
        bd.memory = r::MemoryKind::Upload;
        bd.name = name;
        return dev.create_buffer(bd, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(padded.data()), padded.size() * 4u));
    };
    const r::BufferHandle input = storage(in, "terrain-probe-in");
    const r::BufferHandle block = storage(records, "terrain-probe-records");
    r::TextureDesc td;
    td.format = r::Format::RGBA32Uint;
    td.width = kWidth;
    td.height = rows;
    td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::CopySource;
    td.name = "terrain-probe-target";
    const r::TextureHandle target = dev.create_texture(td);
    const std::uint32_t pitch = r::texture_copy_pitch(kWidth * 16);
    r::BufferDesc rb;
    rb.size = std::uint64_t{pitch} * rows;
    rb.usage = r::BufferUsage::CopyDest;
    rb.memory = r::MemoryKind::Readback;
    rb.name = "terrain-probe-readback";
    const r::BufferHandle readback = dev.create_buffer(rb);
    r::CommandList* cl = dev.create_command_list(r::QueueType::Graphics, "terrain-probe");
    cl->begin();
    const r::TextureBarrier to_target{target, r::ResourceState::Undefined, r::ResourceState::RenderTarget};
    cl->barrier(std::span<const r::TextureBarrier>(&to_target, 1), {});
    r::RenderPassDesc rp;
    rp.name = "terrain-sample-probe";
    rp.color_count = 1;
    rp.colors[0].texture = target;
    rp.colors[0].load = r::LoadOp::Clear;
    std::fill(std::begin(rp.colors[0].clear), std::end(rp.colors[0].clear), 0.0f);
    cl->begin_render_pass(rp);
    cl->set_pipeline(p.pipeline);
    cl->set_viewport(r::Viewport{0, 0, static_cast<float>(kWidth), static_cast<float>(rows), 0, 1});
    cl->set_scissor(r::Rect{0, 0, kWidth, rows});
    cl->set_bindless_window(window, 0);
    for (const r::ShaderBinding& b : p.bindings) {
        if (b.name == "gSampleProbe") cl->set_parameter_buffer(r::BindingKind::StorageBuffer, b.slot, input, 0);
        else if (b.name == "gTerrainSample") cl->set_parameter_buffer(r::BindingKind::StorageBuffer, b.slot, block, 0);
    }
    cl->draw(3, 1, 0, 0);
    cl->end_render_pass();
    const r::TextureBarrier to_copy{target, r::ResourceState::RenderTarget, r::ResourceState::CopySource};
    cl->barrier(std::span<const r::TextureBarrier>(&to_copy, 1), {});
    r::TextureRegion region;
    region.width = kWidth;
    region.height = rows;
    cl->copy_texture_to_buffer(target, region, readback, 0, pitch);
    cl->end();
    r::CommandList* lists[] = {cl};
    if (slot_copy != 0) dev.queue_wait(r::QueueType::Graphics, r::QueueType::Graphics, slot_copy);
    dev.wait(r::QueueType::Graphics, dev.submit(r::QueueType::Graphics, lists));
    const auto* mapped = static_cast<const std::uint8_t*>(dev.map(readback));
    out.assign(static_cast<std::size_t>(count) * 10, 0.0f);
    if (mapped != nullptr)
        for (std::uint32_t e = 0; e < count; ++e) std::memcpy(&out[std::size_t{e} * 10], mapped + std::uint64_t{pitch} * (e / kPoints) * 2 + (e % kPoints) * 64, 40);
    dev.unmap(readback);
    dev.destroy_command_list(cl);
    dev.destroy(input);
    dev.destroy(block);
    dev.destroy(readback);
    dev.destroy(target);
    if (mapped == nullptr) { error = "the probe did not read back"; return false; }
    if (const std::string gpu = r::gpu_error_text(dev); !gpu.empty()) { error = gpu; return false; }
    return true;
}

bool TerrainRenderer::read_sample_normals(std::span<const std::uint32_t> xz_slot, std::vector<float>& out, std::string& error) {
    Impl& s = *impl_;
    const std::uint32_t count = static_cast<std::uint32_t>(xz_slot.size() / 3);
    const float spacing = static_cast<float>(s.grid.cell) / static_cast<float>(s.samples - 1), quantum = static_cast<float>(s.terrain.quantum);
    std::vector<std::uint32_t> in = {s.array_index, s.samples + 2, s.samples - 1, bits(spacing), bits(quantum), bits(spacing + spacing), count, 0};
    in.insert(in.end(), xz_slot.begin(), xz_slot.begin() + static_cast<std::ptrdiff_t>(count) * 3);
    error.clear();
    if (!probe_compute_supported(s.dev, *s.normals_probe, "csTerrainNormals", "fragment terrain normals", error)) {
        if (!error.empty()) return false;
        const std::uint32_t window = s.dev.capabilities().binding == r::BindingModel::TextureSlots ? s.rnd.materials().window(s.material) : r::kInvalidBindless;
        return run_normals_fragment(s.dev, *s.normals_probe, std::move(in), count, s.array, window, s.stats.upload_value, out, error);
    }
    return detail::run_probe(s.dev, *s.normals_probe, "csTerrainNormals", std::move(in), count, 3, {}, s.array, s.stats.upload_value, out, error);
}

bool TerrainRenderer::read_surface(std::span<const std::uint32_t> xz_slot, std::uint32_t mip, std::vector<float>& out, std::string& error) {
    Impl& s = *impl_;
    if (s.orphaned) { error = "the terrain is orphaned"; return false; }
    const auto rec = s.record();
    if (rec.record == nullptr || !s.layered) { error = "the terrain's material has no layers"; return false; }
    if (!(s.dev.capabilities().compute && s.dev.capabilities().compute_buffers)) { error = "csTerrainSurface is a probe of devices whose compute writes buffers"; return false; }
    const std::uint32_t count = static_cast<std::uint32_t>(xz_slot.size() / 4);
    s.frame = sample_frame_world(s.terrain, s.grid, s.rnd.world_origin_double());
    std::vector<std::uint32_t> in = s.header();
    in[3] &= ~detail::kFlagNoNormalMaps;
    // the position gradient that makes the first layer's repeat take mip `mip` of the arrays
    const float repeat = 1.0f / std::fabs(s.first_inverse_tile);
    const float g = static_cast<float>(1u << mip) * repeat / static_cast<float>(std::max(s.stats.layer_size, 1u));
    in.resize(52, 0);
    in[40] = rec.record->splat_array; in[41] = rec.record->normal_array; in[42] = rec.record->splat_sampler; in[43] = rec.record->terrain_layer_first; in[44] = rec.record->terrain_layer_count;
    in[45] = bits(g);
    if (s.stochastic_on) {
        in[46] = bits(rec.record->stochastic[0]);
        in[47] = bits(rec.record->stochastic[1]);
    }
    in[48] = (rec.record->flags & rn::kMaskMap) != 0u ? rec.record->mask_array : 0u;
    in[49] = (rec.record->flags & rn::kHeightBlend) != 0u ? bits(rec.record->height_transition) : 0u;
    in[51] = count;
    in.insert(in.end(), xz_slot.begin(), xz_slot.begin() + static_cast<std::ptrdiff_t>(count) * 4);
    const std::vector<r::TextureBarrier> fresh = s.rnd.textures().pending_barriers();
    if (!fresh.empty()) {
        r::CommandList* cl = s.dev.create_command_list(r::QueueType::Graphics, "terrain-surface-uploads");
        cl->begin();
        cl->barrier(fresh, {});
        cl->end();
        r::CommandList* lists[] = {cl};
        const std::uint64_t f = s.dev.submit(r::QueueType::Graphics, lists);
        s.dev.wait(r::QueueType::Graphics, f);
        s.dev.destroy_command_list(cl);
    }
    return detail::run_probe(s.dev, *s.surface_probe, "csTerrainSurface", std::move(in), count, 6, s.rnd.materials().terrain_layer_buffer(), {}, s.stats.upload_value, out, error);
}

namespace {
bool terrain_shader(std::string_view s) { return s == rn::kTerrainShader || s == rn::kTerrainHolesShader || s.starts_with("TerrainGraph:") || s.starts_with("TerrainGraphHoles:"); }
bool takes_relief(rn::Renderer& r) { return detail::relief_capable(r.device().capabilities()) && !r.low_profile(); }
// content with ground patches draws every terrain material in the relief's form too (manual 42, "Relief")
void patch_census(rn::Renderer& r) {
    if (!takes_relief(r)) return;
    struct Form { std::string key, shader; rn::GpuMaterial record; };
    std::vector<Form> forms;
    rn::MaterialStore& store = r.materials();
    for (std::uint32_t slot = 0; slot < store.count(); ++slot) {
        const std::uint32_t m = store.handle_at(slot);
        const rn::GpuMaterial* rec = store.record(m);
        if (rec == nullptr || !terrain_shader(store.shader_of(m)) || (rec->variant & rn::kLitTerrainRelief) != 0) continue;
        for (const bool flat : {false, true}) {
            Form& f = forms.emplace_back(Form{std::string(store.key_of(m)) + (flat ? "-relief-flat" : "-relief"), std::string(store.shader_of(m)), *rec});
            f.record.variant |= rn::kLitTerrainRelief;
            if (flat) f.record.variant |= rn::kLitTerrainReliefFlat;
        }
    }
    for (const Form& f : forms) if (store.find(f.key) == 0xFFFFFFFFu) (void)store.add(f.key, f.record, f.shader, false, true);
}
// the shader census: the terrain material's stages (manual 28, "Precompiled shaders")
void census(rn::Renderer& r) {
    std::array<bool, 2> kernels{};
    for (std::uint32_t slot = 0; takes_relief(r) && slot < r.materials().count(); ++slot) {
        const std::uint32_t m = r.materials().handle_at(slot);
        const rn::GpuMaterial* rec = r.materials().record(m);
        if (rec != nullptr && terrain_shader(r.materials().shader_of(m)) && (rec->variant & rn::kLitTerrainRelief) != 0 && (rec->variant & rn::kLitTerrainReliefFlat) == 0) kernels[(rec->variant & rn::kLitStochastic) != 0 ? 1 : 0] = true;
    }
    for (std::size_t cells = 0; cells < 2; ++cells) if (kernels[cells]) r.queue_census_shader(detail::relief_request(r.device(), "csCompose", cells == 1)), r.queue_census_shader(detail::relief_request(r.device(), "csDetail", cells == 1));
    if (kernels[0] || kernels[1]) r.queue_census_shader(detail::relief_request(r.device(), "csFinish", false));
    for (const std::string_view shader : {rn::kTerrainShader, rn::kTerrainHolesShader}) {
        (void)r.ask_material(shader, 0);
        (void)r.ask_material(shader, 0, true);
        if (r.census_asks_prepass_plane()) for (const bool layers : {false, true}) (void)r.ask_material(shader, 0, layers, false, false, false, false, true);
    }
}
[[maybe_unused]] const bool g_census = (rn::register_form_census(&patch_census, {"GroundPatch"}), rn::register_shader_census(&census), true);
}  // namespace

}  // namespace jage::terrain
