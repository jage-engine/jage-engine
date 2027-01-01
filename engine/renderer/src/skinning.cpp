// source: own, manual 15 "Skinned meshes"

// GPU skinning (manual chapter 15, "Skinned meshes"): bind poses skinned per instance into a vertex buffer the frame draws.
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <tuple>
#include <unordered_map>

#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/profiler.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/cloth.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/scene/transform.hpp"
#include "cull_stage.hpp"
#include "shader_internal.hpp"
#include "shape_palette.hpp"

namespace jage::renderer {
namespace r = rhi;
namespace rg = rendergraph;

namespace {
constexpr int kGroundRays = 9, kClothRays = 512;  // a cloth's rays for its ground, and those of all cloths in a frame
constexpr std::uint64_t kSkinKeyBit = 0xA5C0000000000000ull;  // the per-instance mesh key: entity id with these high bits
constexpr std::uint32_t kSkinWords = 12;                       // four joint pairs, eight weights
struct VelocityRecord { float world[16]; float prev_world[16]; };

std::span<const std::uint8_t> bytes_of(const auto& v) { return {reinterpret_cast<const std::uint8_t*>(v.data()), v.size() * sizeof(v[0])}; }

void grow(schema::Vec3& lo, schema::Vec3& hi, const schema::Vec3& p) {
    lo.x = std::min(lo.x, p.x); lo.y = std::min(lo.y, p.y); lo.z = std::min(lo.z, p.z);
    hi.x = std::max(hi.x, p.x); hi.y = std::max(hi.y, p.y); hi.z = std::max(hi.z, p.z);
}

// The skinning program of a device: csSkin where compute writes buffers that draws read, else vsSkin through vertex capture.
struct SkinForm {
    std::unique_ptr<Renderer::Shader> shader;
    r::PipelineHandle pipeline;
    r::LazyPipeline described;  // the capture pipeline a GL pack's census lists unmade
    bool capture = false;
    std::uint32_t slot_source = 0, slot_weights = 0, slot_palette = 0, slot_out = 0;
};
struct SkinDispatch { r::BufferHandle source, weights, out; std::uint32_t count = 0, influences = 4, base = 0, morph = 0; };

// the capture's outputs: skinning.slang's SkinCapture, one GpuVertex interleaved
constexpr std::string_view kSkinCapture[] = {"jage_var_0", "jage_var_1", "jage_var_2", "jage_var_3"};

bool build_skin_form(r::Device& dev, SkinForm& f, std::string& error) {
    const r::Capabilities& caps = dev.capabilities();
    f.capture = !(caps.compute && caps.compute_buffers);
    const bool described = f.capture && !caps.vertex_capture && caps.vertex_capture_described;
    if (f.capture && !caps.vertex_capture && !described) { error = "the device neither writes buffers by compute nor captures vertices"; return false; }
    f.shader = std::make_unique<Renderer::Shader>();
    if (!build_shader(dev, "skinning.slang", f.capture ? "vsSkin" : "csSkin", f.capture ? r::ShaderStage::Vertex : r::ShaderStage::Compute, *f.shader, error)) return false;
    f.slot_source = f.shader->slot("gSkinSource"); f.slot_weights = f.shader->slot("gSkinWeights"); f.slot_palette = f.shader->slot("gSkinPalette"); f.slot_out = f.shader->slot("gSkinOut");
    if (f.capture) {
        r::GraphicsPipelineDesc pd;
        pd.vertex = f.shader->object.get();
        pd.capture_outputs = kSkinCapture;
        pd.name = "renderer-skinning-capture";
        if (described) {
            // the census of a GL pack: the pipeline enters its list unmade, and the census draws skinned meshes in their bind pose
            f.described.describe(dev, pd);
            return true;
        }
        f.pipeline = dev.create_graphics_pipeline(pd);
    } else {
        r::ComputePipelineDesc cd;
        cd.compute = f.shader->object.get();
        cd.name = "renderer-skinning";
        f.pipeline = dev.create_compute_pipeline(cd);
    }
    if (!f.pipeline.valid()) { error = "the skinning pipeline did not build"; return false; }
    return true;
}

// The dispatches into their outputs, in or outside a compute pass by the form; a timing pool takes its pair around them.
void record_skin(r::CommandList& cl, const SkinForm& f, r::BufferHandle palette, std::span<const SkinDispatch> dispatches, r::QueryPoolHandle timing) {
    if (!f.pipeline.valid()) return;
    std::vector<r::BufferBarrier> to_write, to_read;
    for (const SkinDispatch& d : dispatches) { to_write.push_back({d.out, r::ResourceState::Common, r::ResourceState::ShaderWrite}); to_read.push_back({d.out, r::ResourceState::ShaderWrite, r::ResourceState::Common}); }
    cl.push_marker("skinning");
    cl.barrier({}, to_write);
    if (f.capture) {
        if (timing.valid()) cl.write_timestamp(timing, 0);
        cl.set_parameter_buffer(r::BindingKind::StorageBuffer, f.slot_palette, palette, 0);
        for (const SkinDispatch& d : dispatches) {
            cl.set_parameter_buffer(r::BindingKind::StorageBuffer, f.slot_source, d.source, 0);
            cl.set_parameter_buffer(r::BindingKind::StorageBuffer, f.slot_weights, d.weights, 0);
            const std::uint32_t push[4] = {d.count, d.influences, d.base, d.morph};
            cl.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(push), sizeof push));
            (void)cl.capture_vertices(f.pipeline, {}, d.out, 0, 0, d.count);
        }
        if (timing.valid()) cl.write_timestamp(timing, 1);
    } else {
        r::ComputePassDesc cp;
        cp.name = "skinning";
        if (timing.valid()) { cp.timestamps = timing; cp.timestamp_begin = 0; cp.timestamp_end = 1; }
        cl.begin_compute_pass(cp);
        cl.set_pipeline(f.pipeline);
        cl.set_parameter_buffer(r::BindingKind::StorageBuffer, f.slot_palette, palette, 0);
        for (const SkinDispatch& d : dispatches) {
            cl.set_parameter_buffer(r::BindingKind::StorageBuffer, f.slot_source, d.source, 0);
            cl.set_parameter_buffer(r::BindingKind::StorageBuffer, f.slot_weights, d.weights, 0);
            cl.set_parameter_buffer(r::BindingKind::StorageBuffer, f.slot_out, d.out, 0);
            const std::uint32_t push[4] = {d.count, d.influences, d.base, d.morph};
            cl.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(push), sizeof push));
            cl.dispatch((d.count + 63) / 64, 1, 1);
        }
        cl.end_compute_pass();
    }
    cl.barrier({}, to_read);
    cl.pop_marker();
}
}  // namespace

std::uint32_t append_shape_palette(std::span<const ShapeFrameRow> frames, std::span<const std::size_t> ends,
                                   std::span<const float> weights, std::vector<float>& palette, float& extent) {
    const auto begin = palette.size();
    std::uint32_t morph = 0;
    auto append = [&](const ShapeFrameRow& f, float coefficient) {
        if (coefficient == 0 || !f.count) return;
        if (!morph) {
            morph = static_cast<std::uint32_t>(begin / 4 + 1);
            palette.resize(begin + 4);
        }
        ++palette[begin];
        palette.insert(palette.end(), {static_cast<float>(f.offset & 65535u), static_cast<float>(f.count), coefficient, static_cast<float>(f.offset >> 16)});
        extent += std::abs(coefficient) * f.extent;
    };
    each_shape_frame(ends, weights, [&](std::size_t k) { return frames[k].threshold; }, [&](std::size_t k, float c) { append(frames[k], c); });
    if (morph) palette.resize((palette.size() + 11) / 12 * 12);
    return morph;
}

struct Renderer::Skinning {
    struct View {
        Mat4 view;
        Frustum frustum;
        cull::MeshProjection projection;
        std::uint32_t layers;
        std::uint32_t drawn;  // those this pass draws: a camera rendered on request leaves the other cameras out
    };
    std::vector<View> views;
    struct SourceLod {
        std::vector<ShapeFrameRow> shapes;
        std::vector<schema::StringId> channels;
        std::vector<float> defaults;
        std::vector<std::size_t> ends;
        r::BufferHandle vertices, weights, uv23;
        std::uint32_t vertex_count = 0;
        std::vector<std::uint32_t> indices;
        float screen_fraction = 1;
    };
    struct Source {
        std::vector<SourceLod> lods;
        std::vector<Mat4> inverse_bind;
        std::vector<std::uint8_t> used;  // joints any vertex weights
        schema::Vec3 lo{}, hi{};
        GpuMesh lod_proxy;               // bounds and switch fractions for the LOD pick
        std::uint32_t influences = 4;
    };
    std::unordered_map<std::uint64_t, PreparedCloth> cloth_sources;
    std::set<std::uint64_t> cloth_warned;
    std::size_t cloth_from = 0;          // the instance whose cloth the next frame asks for first
    std::vector<ClothBone> shapes;
    std::vector<std::size_t> parents;
    std::vector<std::uint8_t> authored;
    struct Instance {
        std::unique_ptr<ClothSurface> cloth;
        std::vector<ClothCapsule> capsules;
        std::vector<ClothGround> ground;
        std::array<float, kGroundRays> heights{};  // where each ray hit, in the world
        std::vector<Mat4> matrices;
        Mat4 world;  // the cloth's last mesh frame, against origin
        schema::Vec3 origin{};
        bool placed = false;
        std::vector<float> weights;
        std::uint64_t scheduled = 0, asset = 0;
        bool solved = false;
        std::uint64_t uploaded = 0, cloth_hash = 0;
        r::BufferHandle out[2];
        std::uint32_t capacity = 0, mesh = 0, lod = 0xFFFFFFFFu, parity = 0;
        bool morphed = false;
        bool written[2] = {false, false};
        bool aside = false;  // its newest vertices were made for a camera rendered on request: the next pass writes over them
        std::uint64_t source = 0, frame = 0, shown = 0;  // its last pass, and the last one of a whole frame
        std::uint64_t group = 0;             // the crowd group that has it
    };
    using Dispatch = SkinDispatch;
    struct VelocityDraw { std::uint32_t mesh = 0; r::BufferHandle previous; bool has_previous = false; VelocityRecord record{}; };
    std::unordered_map<std::uint64_t, Source> sources;
    std::unordered_map<std::uint64_t, Instance> instances;
    struct Rest { std::uint64_t frame = 0; std::uint32_t lod = 0; };
    std::unordered_map<std::uint64_t, Rest> rested;  // shaped meshes drawn static this frame
    SkinForm form;
    std::unique_ptr<Shader> vs, fs, fs_wide;
    r::PipelineHandle velocity_pipeline;
    r::PipelineHandle velocity_pipeline_wide;  // into the one-sample motion target: rg alone
    std::uint32_t slot_previous = 0, slot_draws = 0, slot_camera = 0;
    bool previous_stream = false;  // the velocity pass reads last frame's vertices as a second stream (records profile)
    std::vector<std::pair<r::CommandList*, std::uint64_t>> lists;
    struct Timing { r::QueryPoolHandle pool; std::uint32_t vertices = 0; bool pending = false; };
    std::vector<Timing> timing;  // per list: the pass's timestamp pair, read when the list comes round again
    std::vector<VelocityDraw> velocity;
    std::vector<float> palette, weights;
    std::vector<Dispatch> dispatches;
    std::vector<Mat4> bones;
    struct Shared { std::uint64_t key = 0; schema::Vec3 lo{}, hi{}; std::uint32_t mesh = 0; r::BufferHandle vertices; };
    std::unordered_map<std::uint64_t, Shared> shared;  // this frame's crowd groups by share key and mesh
    std::unordered_map<std::uint64_t, std::uint64_t> groups;             // the instance each crowd group has
    struct Idle { std::uint64_t frame = 0, name = 0; };
    std::unordered_map<std::uint64_t, std::vector<Idle>> idle;           // of each mesh, the crowd instances no group draws in this frame, the last used at the back
    std::vector<std::size_t> late;                                       // the frame's rows whose crowd group has no instance yet
    std::uint64_t named = 0;                                             // the crowd instances made so far
    void find_idle();
    std::uint64_t crowd_instance(std::uint64_t group, std::uint64_t mesh);
    // The vertices a part drew in a frame, its own or its crowd group's; neither writes them again in the next one.
    struct Drawn { r::BufferHandle vertices; std::uint64_t source = 0, frame = 0; std::uint32_t lod = 0; };
    std::unordered_map<std::uint64_t, Drawn> drawn;
    std::vector<VelocityDraw> crowd_velocity;
    SkinStats stats;
    bool failed = false;
    std::uint64_t frame = 0, shown = 0;  // the passes, and those of a whole frame
    r::OffFrameBuild build;
};

void Renderer::Skinning::find_idle() {
    idle.clear();
    for (const auto& [name, inst] : instances) if (inst.group != 0 && inst.frame != frame) idle[inst.source].push_back({inst.frame, name});
    for (auto& row : idle) std::sort(row.second.begin(), row.second.end(), [](const Idle& a, const Idle& b) { return a.frame != b.frame ? a.frame < b.frame : a.name < b.name; });
}

// The instance of a crowd group: its own, else one of the same mesh that another group left, else a new one. Its name, mesh and buffers stay with it.
std::uint64_t Renderer::Skinning::crowd_instance(std::uint64_t group, std::uint64_t mesh) {
    const auto [has, first] = groups.try_emplace(group, 0u);
    if (!first) return has->second;
    std::vector<Idle>& left = idle[mesh];
    if (left.empty()) {
        // every number once, scattered over the 51 bits below the crowd's
        has->second = ((++named * 0x9E3779B97F4A7C15ull) & 0x0007FFFFFFFFFFFFull) | 0x0008000000000000ull;
    } else {
        has->second = left.back().name;
        left.pop_back();
        groups.erase(instances[has->second].group);
    }
    instances[has->second].group = group;
    return has->second;
}

void Renderer::bind_cloth(PreparedCloth asset) {
    if (!skinning_) skinning_.reset(new Skinning());
    const auto part = mesh_part_key(asset.mesh, asset.settings.primitive);
    for (auto& [k, inst] : skinning_->instances) if (inst.source == part && inst.cloth) {
        inst.cloth.reset();
        inst.capacity = 0;
        inst.lod = 0xFFFFFFFFu;
    }
    asset.joint_ids.clear();
    for (const auto& name : asset.joints) asset.joint_ids.push_back(schema::intern(name));
    skinning_->cloth_sources[asset.id] = std::move(asset);
}

bool Renderer::cloth_bound(std::uint64_t asset_id) const noexcept { return skinning_ && skinning_->cloth_sources.contains(asset_id); }

bool Renderer::posed_skin(const ecs::World& world, ecs::Entity entity, const assets::MeshPrimitive& part, std::span<const assets::Mat4> inverse_bind, PosedSkin& out) const {
    out = {};
    const auto* sm = world.get_read<SkinnedMesh>(entity);
    const auto* mr = world.get_read<MeshRenderer>(entity);
    if (sm == nullptr || mr == nullptr) return false;
    bool formed = false;
    if (!part.shapes.empty()) {
        std::vector<schema::StringId> channels;
        std::vector<float> made;
        for (const assets::ShapeFrame& shape : part.shapes) {
            const schema::StringId channel{core::fnv1a64(shape.name)};
            if (channels.empty() || channels.back() != channel) { channels.push_back(channel); made.push_back(shape.initial); }
        }
        if (shape_source_) shape_source_(world, entity, channels, made);
        formed = std::any_of(made.begin(), made.end(), [](float w) { return w != 0; });
        if (formed) out.shapes = std::move(made);
    }
    if (part.joints.empty() || inverse_bind.empty()) return formed;
    const auto shown = [&](ecs::Entity e) {
        if (presented_.worlds != nullptr) if (const auto it = presented_.worlds->find(e.id()); it != presented_.worlds->end()) return it->second;
        return world.alive(e) ? scene::world_of(world, e) : Mat4{};
    };
    std::vector<Mat4> bones(inverse_bind.size());
    if (sm->bones.size() > 0) {
        const auto near_origin = [this](Mat4 m) { m.m[12] -= render_origin_.x; m.m[13] -= render_origin_.y; m.m[14] -= render_origin_.z; return m; };
        const Mat4 to_local = near_origin(shown(entity)).inverse();
        for (std::size_t j = 0; j < bones.size(); ++j)
            bones[j] = to_local * near_origin(shown(j < sm->bones.size() ? ecs::Entity::from_id(sm->bones[j].id) : ecs::Entity{}));
    } else if (!pose_source_ || !pose_source_(world, entity, mr->mesh.id, bones)) return formed;
    const Mat4 turn = Mat4::rotation(sm->bone_frame);
    out.joints.resize(bones.size());
    for (std::size_t j = 0; j < bones.size(); ++j) {
        Mat4 inverse;
        std::copy(std::begin(inverse_bind[j].m), std::end(inverse_bind[j].m), std::begin(inverse.m));
        out.joints[j] = bones[j] * turn * inverse;
    }
    if (sm->quality != SkinQuality::Auto) out.influences = static_cast<std::uint32_t>(sm->quality);
    return true;
}

void Renderer::PosedSkin::apply(const assets::MeshPrimitive& part, std::vector<schema::Vec3>& positions) const {
    const auto add = [](schema::Vec3& to, const schema::Vec3& v, float by) { to.x += v.x * by; to.y += v.y * by; to.z += v.z * by; };
    positions.resize(part.positions.size());
    for (std::size_t v = 0; v < positions.size(); ++v) positions[v] = {part.positions[v].x, part.positions[v].y, part.positions[v].z};
    if (!shapes.empty()) {
        std::vector<std::size_t> ends;
        for (std::size_t k = 0; k < part.shapes.size(); ++k) {
            if (k == 0 || part.shapes[k].name != part.shapes[k - 1].name) ends.push_back(k);
            ++ends.back();
        }
        each_shape_frame(ends, shapes, [&](std::size_t k) { return part.shapes[k].threshold; }, [&](std::size_t k, float weight) {
            if (weight != 0) for (const assets::ShapeDelta& d : part.shapes[k].deltas)
                if (d.vertex < positions.size()) add(positions[d.vertex], {d.position.x, d.position.y, d.position.z}, weight);
        });
    }
    if (joints.empty()) return;
    for (std::size_t v = 0; v < positions.size(); ++v) {
        schema::Vec3 to{};
        float sum = 0;
        for (std::size_t k = 0; k < std::min<std::size_t>(influences, 8); ++k) {
            const std::vector<std::uint16_t>& of = k < 4 ? part.joints : part.joints1;
            const std::vector<float>& by = k < 4 ? part.weights : part.weights1;
            const std::size_t at = v * 4 + k % 4;
            if (at >= of.size() || at >= by.size() || !(by[at] > 0) || of[at] >= joints.size()) continue;
            add(to, joints[of[at]].transform_point(positions[v]), by[at]);
            sum += by[at];
        }
        if (sum > 0) positions[v] = {to.x / sum, to.y / sum, to.z / sum};
    }
}

bool Renderer::bind_skin(std::uint64_t mesh_asset, const assets::MeshBlob& blob, std::span<const assets::Mat4> inverse_bind) {
    return hand_over_skin(mesh_asset, load_skin(nullptr, blob, inverse_bind));
}

Renderer::LoadedSkin Renderer::load_skin(LoadUploads::Batch* batch, const assets::MeshBlob& blob, std::span<const assets::Mat4> inverse_bind, LoadUploads::Wait wait) const {
    if (blob.lods.empty()) return {};
    const auto& first_mesh = blob.lods.front().mesh;
    if (first_mesh.joints.empty() && first_mesh.shapes.empty()) return {};
    for (const auto& level : blob.lods) {
        const auto& p = level.mesh;
        if (p.shapes.empty()) continue;
        if (!assets::primitive_consistent(p)) return {};
        std::size_t words = p.positions.size() * kSkinWords;
        for (const auto& frame : p.shapes) words += 10 * frame.deltas.size();
        if (words > UINT32_MAX / 4 || (device_.capabilities().backend == r::Backend::Gles &&
            std::max(words, p.positions.size() * 16) > 2048u * 2048u * 4)) {
            core::emit(core::Severity::Error, "renderer", "shape data exceeds the device storage buffer limit");
            return {};
        }
    }
    const auto made = std::make_shared<Skinning::Source>();
    Skinning::Source& src = *made;
    LoadedSkin out;
    // What a level's buffers hold, sent with one room of the ring once all are made.
    struct Write { r::BufferHandle to; std::vector<std::uint8_t> bytes; };
    std::vector<Write> writes;
    const auto filled = [&](r::BufferDesc desc, std::span<const std::uint8_t> bytes, bool drawn) {
        if (batch == nullptr) return drawn ? r::create_drawn_buffer(device_, desc, bytes) : device_.create_buffer(desc, bytes);
        desc.usage = desc.usage | r::BufferUsage::CopyDest;
        desc.may_fail = true;
        const r::BufferHandle b = device_.create_buffer(desc);
        out.failed = out.failed || !b.valid();
        if (b.valid() && !bytes.empty()) writes.push_back({b, {bytes.begin(), bytes.end()}});
        return b;
    };
    src.influences = first_mesh.joints.empty() || inverse_bind.empty() ? 0u : (first_mesh.joints1.empty() ? 4u : 8u);
    for (const assets::Mat4& m : inverse_bind) { Mat4 v; std::memcpy(v.m, m.m, sizeof v.m); src.inverse_bind.push_back(v); }
    src.used.assign(inverse_bind.size(), 0);
    bool first = true;
    for (const assets::LodLevel& level : blob.lods) {
        const assets::MeshPrimitive& p = level.mesh;
        const std::size_t n = p.positions.size();
        if (src.influences && (p.joints.size() != n * 4 || p.weights.size() != n * 4)) break;
        Skinning::SourceLod lod;
        const std::vector<GpuVertex> verts = MeshStore::interleave(p);
        std::vector<std::uint32_t> skin(n * kSkinWords, 0);
        for (std::size_t v = 0; src.influences && v < n; ++v) {
            std::uint16_t j[8] = {};
            float w[8] = {};
            for (std::size_t k = 0; k < 4; ++k) { j[k] = p.joints[v * 4 + k]; w[k] = p.weights[v * 4 + k]; }
            if (p.joints1.size() == n * 4 && p.weights1.size() == n * 4) for (std::size_t k = 0; k < 4; ++k) { j[4 + k] = p.joints1[v * 4 + k]; w[4 + k] = p.weights1[v * 4 + k]; }
            for (std::size_t k = 0; k < 4; ++k) skin[v * kSkinWords + k] = static_cast<std::uint32_t>(j[2 * k]) | (static_cast<std::uint32_t>(j[2 * k + 1]) << 16);
            for (std::size_t k = 0; k < 8; ++k) {
                std::memcpy(&skin[v * kSkinWords + 4 + k], &w[k], 4);
                if (w[k] > 0 && j[k] < src.used.size()) src.used[j[k]] = 1;
            }
        }
        for (const auto& shape : p.shapes) {
            const schema::StringId channel{core::fnv1a64(shape.name)};
            if (lod.channels.empty() || lod.channels.back() != channel) {
                lod.channels.push_back(channel);
                lod.defaults.push_back(shape.initial);
                lod.ends.push_back(lod.shapes.size());
            }
            ++lod.ends.back();
            ShapeFrameRow f{shape.threshold, 0, static_cast<std::uint32_t>(skin.size()), static_cast<std::uint32_t>(shape.deltas.size())};
            for (const auto& d : shape.deltas) {
                skin.push_back(d.vertex);
                for (auto v : {d.position, d.normal, d.tangent}) {
                    for (float x : {v.x, v.y, v.z}) skin.push_back(std::bit_cast<std::uint32_t>(x));
                }
                f.extent = std::max({f.extent, std::abs(d.position.x), std::abs(d.position.y), std::abs(d.position.z)});
            }
            lod.shapes.push_back(std::move(f));
        }
        // the rest pose and the weights never change after load: device memory, which a GL device packs once and not every submit
        r::BufferDesc bd;
        bd.usage = r::BufferUsage::Storage;
        bd.size = std::max<std::uint64_t>(verts.size() * sizeof(GpuVertex), 16);
        if (!p.shapes.empty()) bd.usage = bd.usage | r::BufferUsage::Vertex;
        bd.name = "skin-source";
        lod.vertices = filled(bd, bytes_of(verts), false);
        bd.size = std::max<std::uint64_t>(skin.size() * 4, 16);
        bd.name = "skin-weights";
        lod.weights = filled(bd, bytes_of(skin), false);
        if (const std::vector<GpuUv23> uv23 = MeshStore::interleave_uv23(p); !uv23.empty()) {
            r::BufferDesc ud;
            ud.usage = r::BufferUsage::Vertex;
            ud.size = std::max<std::uint64_t>(uv23.size() * sizeof(GpuUv23), 16);
            ud.name = "skin-uv23";
            lod.uv23 = filled(ud, bytes_of(uv23), true);
        }
        lod.vertex_count = static_cast<std::uint32_t>(n);
        lod.indices = p.indices;
        lod.screen_fraction = level.screen_fraction;
        GpuLod proxy;
        proxy.screen_fraction = level.screen_fraction;
        src.lod_proxy.lods.push_back(proxy);
        if (first) { src.lo = {p.bounds_min.x, p.bounds_min.y, p.bounds_min.z}; src.hi = {p.bounds_max.x, p.bounds_max.y, p.bounds_max.z}; first = false; }
        src.lods.push_back(std::move(lod));
    }
    if (src.lods.empty()) return {};
    src.lod_proxy.bounds_min = src.lo; src.lod_proxy.bounds_max = src.hi;
    src.lod_proxy.bounds_center = {(src.lo.x + src.hi.x) / 2, (src.lo.y + src.hi.y) / 2, (src.lo.z + src.hi.z) / 2};
    const float dx = src.hi.x - src.lo.x, dy = src.hi.y - src.lo.y, dz = src.hi.z - src.lo.z;
    src.lod_proxy.bounds_radius = std::sqrt(dx * dx + dy * dy + dz * dz) / 2;
    out.source = made;
    const auto room_of = [](const Write& w) { return (w.bytes.size() + LoadUploads::kAlign - 1) & ~(LoadUploads::kAlign - 1); };
    std::uint64_t total = 0, at = 0;
    for (const Write& w : writes) total += room_of(w);
    if (total == 0 || out.failed) return out;
    const LoadUploads::Room room = batch->reserve(total, wait);
    out.failed = !room.valid();
    for (const Write& w : writes) {
        if (out.failed) break;
        std::memcpy(room.to + at, w.bytes.data(), w.bytes.size());
        batch->copy(room.part(at, w.bytes.size()), w.to, 0);
        at += room_of(w);
    }
    if (!out.failed) out.ticket = batch->ticket();
    return out;
}

void Renderer::give_up_skin(LoadedSkin&& skin) const {
    const LoadedSkin gone = std::exchange(skin, {});
    if (gone.source == nullptr) return;
    for (const Skinning::SourceLod& l : static_cast<const Skinning::Source*>(gone.source.get())->lods)
        for (const r::BufferHandle b : {l.vertices, l.weights, l.uv23}) if (b.valid()) meshes_->drop(b, gone.ticket);
}

bool Renderer::hand_over_skin(std::uint64_t mesh_asset, LoadedSkin&& skin) {
    if (!skinning_) skinning_.reset(new Skinning());
    if (!skin.valid()) return false;
    if (skin.failed || skin.ticket.state() != UploadState::Done) { give_up_skin(std::move(skin)); return false; }
    const LoadedSkin taken = std::exchange(skin, {});
    if (const auto old = skinning_->sources.find(mesh_asset); old != skinning_->sources.end()) {
        std::erase_if(skinning_->drawn, [mesh_asset](const auto& row) { return row.second.source == mesh_asset; });
        for (auto& [k, inst] : skinning_->instances) {
            if (inst.source == mesh_asset) {
                inst.lod = 0xFFFFFFFFu;
                if (inst.mesh != 0) meshes_->set_runtime_extra(inst.mesh, {}, 0, ExtraStreamKind::None);
            }
        }
        for (const Skinning::SourceLod& l : old->second.lods) { device_.destroy(l.vertices); device_.destroy(l.weights); if (l.uv23.valid()) device_.destroy(l.uv23); }
    }
    skinning_->sources[mesh_asset] = std::move(*static_cast<Skinning::Source*>(taken.source.get()));
    return true;
}

bool Renderer::has_skin(std::uint64_t mesh_asset) const noexcept {
    if (!skinning_) return false;
    const auto it = skinning_->sources.find(mesh_asset);
    return it != skinning_->sources.end() && !it->second.inverse_bind.empty();
}

std::size_t Renderer::skin_levels(std::uint64_t mesh_asset) const noexcept {
    if (!skinning_) return 0;
    const auto it = skinning_->sources.find(mesh_asset);
    return it != skinning_->sources.end() ? it->second.lods.size() : 0;
}

void Renderer::release_skin(std::uint64_t part_key) {
    if (!skinning_) return;
    const auto removed = std::erase_if(skinning_->cloth_sources, [part_key](const auto& pair) {
        return mesh_part_key(pair.second.mesh, pair.second.settings.primitive) == part_key;
    });
    const auto it = skinning_->sources.find(part_key);
    if (!removed && it == skinning_->sources.end()) return;
    skinning_->drawn.clear();
    for (auto& [k, inst] : skinning_->instances) {
        if (inst.source == part_key) {
            inst.cloth.reset();
            inst.capacity = 0;
            inst.lod = 0xFFFFFFFFu;
            if (inst.mesh != 0) meshes_->set_runtime_extra(inst.mesh, {}, 0, ExtraStreamKind::None);
        }
    }
    if (it == skinning_->sources.end()) return;
    for (const Skinning::SourceLod& l : it->second.lods) { device_.destroy(l.vertices); device_.destroy(l.weights); if (l.uv23.valid()) device_.destroy(l.uv23); }
    skinning_->sources.erase(it);
}

void Renderer::SkinningDeleter::operator()(Skinning* s) const noexcept { delete s; }

Renderer::SkinStats Renderer::skin_stats() const noexcept { return skinning_ ? skinning_->stats : SkinStats{}; }

void Renderer::ensure_skinning_pipelines() {
    if (!skinning_) skinning_.reset(new Skinning);
    Skinning& sk = *skinning_;
    if (sk.build.done()) return;
    const bool ok = sk.build.ready(device_, [this] {
        Skinning& s = *skinning_;
        if (s.form.shader || s.failed) return;
        std::string error;
        if (!build_skin_form(device_, s.form, error)) { core::emit(core::Severity::Error, "renderer", "skinning: " + error + "; skinned meshes draw their bind pose"); s.failed = true; }
        s.vs = std::make_unique<Shader>(); s.fs = std::make_unique<Shader>(); s.fs_wide = std::make_unique<Shader>();
        s.previous_stream = !device_.capabilities().storage_buffers_graphics;
        if (!s.failed && build_shader(device_, "skinned_velocity.slang", "vsVelocity", r::ShaderStage::Vertex, *s.vs, error) && build_shader(device_, "skinned_velocity.slang", "fsVelocity", r::ShaderStage::Fragment, *s.fs, error)) {
            s.slot_previous = s.vs->slot("gSkinPrevious"); s.slot_draws = s.vs->slot("gVelocityDraws"); s.slot_camera = s.vs->slot("gCamera");
            static const r::VertexAttribute attrs[] = {{0, r::VertexFormat::Float3, 0, 0, "POSITION", 0}, {1, r::VertexFormat::Float3, 0, 1, "TEXCOORD", 5}};
            static const r::VertexBufferLayout layouts[] = {{sizeof(GpuVertex), false}, {sizeof(GpuVertex), false}};
            r::GraphicsPipelineDesc pd;
            pd.vertex = s.vs->object.get();
            pd.fragment = s.fs->object.get();
            pd.attributes = std::span<const r::VertexAttribute>(attrs, s.previous_stream ? 2u : 1u);
            pd.vertex_buffers = std::span<const r::VertexBufferLayout>(layouts, s.previous_stream ? 2u : 1u);
            pd.raster.cull = r::CullMode::None;
            pd.color_count = 1;
            pd.color_formats[0] = r::Format::RG16Float;
            pd.depth.test = false;
            pd.depth.write = false;
            pd.name = "renderer-skinned-velocity";
            s.velocity_pipeline = device_.create_graphics_pipeline(pd);
            if (build_shader(device_, "skinned_velocity.slang", "fsVelocityWide", r::ShaderStage::Fragment, *s.fs_wide, error)) {
                pd.fragment = s.fs_wide->object.get();
                pd.color_formats[0] = motion_format(1);
                pd.blend[0].write_mask = 3;
                pd.name = "renderer-skinned-velocity-wide";
                s.velocity_pipeline_wide = device_.create_graphics_pipeline(pd);
            } else core::emit(core::Severity::Warning, "renderer", "skinned velocity shader: " + error + "; in a one-sample frame skinned meshes move with their entity's velocity only");
        } else if (!s.failed) core::emit(core::Severity::Warning, "renderer", "skinned velocity shader: " + error + "; skinned meshes move with their entity's velocity only");
    });
    if (!ok && (capture_waits() || census_running_)) sk.build.wait();
}

void Renderer::reset_skin_history() noexcept {
    if (!skinning_) return;
    skinning_->drawn.clear();
    for (auto& [owner, inst] : skinning_->instances) { inst.written[0] = inst.written[1] = false; inst.parity = 0; }
}

namespace {
schema::Vec3 direction(const Mat4& m, schema::Vec3 v) {
    const auto d = m.transform({v.x, v.y, v.z, 0});
    return {d.x, d.y, d.z};
}

void cloth_capsules(const ecs::World& world, ecs::Entity entity, const SkinnedMesh& skin, const PreparedCloth& asset,
                    const auto& src, auto& sk, Renderer::ClothSource source, std::vector<ClothCapsule>& out) {
    out.clear();
    const auto& bones = sk.bones;
    if (bones.empty()) return;
    const auto& cloth = asset.settings;
    sk.shapes.assign(cloth.capsules.begin(), cloth.capsules.end());
    if (source) source(world, entity, skin, asset.joint_ids, sk.shapes);
    sk.authored.assign(bones.size(), 0);
    for (const auto& cap : sk.shapes) {
        if (cap.joint >= bones.size()) continue;
        sk.authored[cap.joint] = 1;
        const auto& m = bones[cap.joint];
        out.push_back({m.transform_point(cap.a), m.transform_point(cap.b), cap.radius * max_scale(m)});
    }
    if (cloth.bone_radius <= 0) return;
    sk.parents.assign(bones.size(), bones.size());
    for (std::size_t j = 0; j < bones.size(); ++j) {
        if (j < asset.parents.size() && asset.parents[j] >= 0) sk.parents[j] = static_cast<std::size_t>(asset.parents[j]);
        if (j >= skin.bones.size()) continue;
        const auto bone = ecs::Entity::from_id(skin.bones[j].id);
        const auto* link = world.alive(bone) ? world.get_read<ecs::Parent>(bone) : nullptr;
        if (!link) continue;
        for (std::size_t i = 0; i < skin.bones.size(); ++i)
            if (skin.bones[i].id == link->entity.id) { sk.parents[j] = i; break; }
    }
    for (std::size_t j = 0; j < bones.size(); ++j) {
        if (sk.authored[j] || sk.parents[j] >= bones.size()) continue;
        std::size_t ancestor = j;
        for (std::size_t depth = 0; depth < bones.size() && ancestor < bones.size() && !src.used[ancestor]; ++depth)
            ancestor = sk.parents[ancestor];
        if (ancestor < bones.size()) continue;
        const auto a = bones[sk.parents[j]].transform_point({}), b = bones[j].transform_point({});
        const float span = length({b.x - a.x, b.y - a.y, b.z - a.z});
        if (span > 0) out.push_back({a, b, std::min(cloth.bone_radius, 2 * span)});
    }
}
// Three by three rays through the box of the cloth, each hit as a patch in mesh space; with `one` that ray alone: whether it hits as high as `heights` says.
bool ground_under(const ecs::World& world, ClothGroundRay ray, const ClothSurface& cloth, const Mat4& to_world, const Mat4& to_local, schema::Vec3 origin,
                  std::span<float, kGroundRays> heights, std::vector<ClothGround>& out, int one = -1) {
    constexpr float kBelow = 0.1f, kSame = 0.002f, kNone = -1e30f;
    if (one < 0) out.clear();
    const auto [lo, hi] = cloth.box();
    schema::Vec3 a{}, b{};
    for (int k = 0; k < 8; ++k) {
        const auto p = to_world.transform_point({k & 1 ? hi.x : lo.x, k & 2 ? hi.y : lo.y, k & 4 ? hi.z : lo.z});
        a = k == 0 ? p : schema::Vec3{std::min(a.x, p.x), std::min(a.y, p.y), std::min(a.z, p.z)};
        b = k == 0 ? p : schema::Vec3{std::max(b.x, p.x), std::max(b.y, p.y), std::max(b.z, p.z)};
    }
    for (int k = std::max(one, 0); k < (one < 0 ? kGroundRays : one + 1); ++k) {
        const float x = origin.x + a.x + (b.x - a.x) * (static_cast<float>(k % 3) * 2 + 1) / 6, z = origin.z + a.z + (b.z - a.z) * (static_cast<float>(k / 3) * 2 + 1) / 6;
        schema::Vec3 hit{}, normal{};
        // a ray that starts inside a collider hits it where it starts and knows no ground
        const float top = origin.y + b.y;
        const bool found = ray(world, {x, top, z}, {x, origin.y + a.y - kBelow, z}, hit, normal) && hit.y < top;
        float& height = heights[static_cast<std::size_t>(k)];
        if (one >= 0) return found ? std::abs(hit.y - height) <= kSame : height == kNone;
        height = found ? hit.y : kNone;
        if (!found) continue;
        auto n = direction(to_local, normal);
        const float size = length(n);
        if (size <= 0) continue;
        out.push_back({to_local.transform_point({hit.x - origin.x, hit.y - origin.y, hit.z - origin.z}), {n.x / size, n.y / size, n.z / size}});
    }
    return true;
}
}  // namespace

void Renderer::prepare_skinning(ecs::World& world, const RenderSettings& settings, PixelRect frame_rect, std::uint64_t only_target) {
    skin_pose_hash_ = 0;
    if (cull_) { cull_->cloth_rows.clear(); cull_->skin_rows.clear(); }
    for (const ExtractedInstance& e : extracted_) {
        if (!e.skinned || !world.has<SkinnedMesh>(e.entity) || e.primitive != 0 || e.drawn || !mesh_binding_.contains(e.mesh_key) || has_skin(e.mesh_key)) continue;
        if (const auto it = await_.find(e.mesh_key); it != await_.end() && it->second.state == Await::Awaited) continue;  // its skin is being read
        if (!skin_unbound_warned_.insert(e.entity.id()).second) continue;
        char hex[17];
        std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(e.renderer_mesh));
        core::emit(core::Severity::Warning, "renderer", "entity " + std::to_string(e.entity.id()) + " has a SkinnedMesh but its mesh " + hex + " has no bound skin, so it draws in its bind pose (the mesh must be a model with a skin)");
    }
    if (!skinning_ || (skinning_->sources.empty() && skinning_->cloth_sources.empty() && skinning_->instances.empty())) return;
    Skinning& sk = *skinning_;
    JAGE_PROFILE_ZONE("skinning-prepare", "renderer");
    const core::Nanoseconds start = core::now();
    ++sk.frame;
    if (only_target == 0) ++sk.shown;
    const bool moves = only_target == 0 && history();
    const SkinStats timed = sk.stats;
    sk.stats = SkinStats{};
    sk.stats.gpu_ns = timed.gpu_ns;
    sk.stats.gpu_measured = timed.gpu_measured;
    sk.stats.timed_frames = timed.timed_frames;
    sk.stats.timed_vertices = timed.timed_vertices;
    sk.stats.timed_gpu_ns = timed.timed_gpu_ns;
    sk.dispatches.clear();
    sk.velocity.clear();
    sk.crowd_velocity.clear();
    sk.palette.clear();
    sk.shared.clear();
    ensure_skinning_pipelines();
    const auto draw_as = [this](ExtractedInstance& e, std::uint64_t key, std::uint32_t mesh) {
        e.mesh_key = key;
        if (cull_) cull_->skin_rows.push_back({static_cast<std::uint32_t>(&e - extracted_.data()), mesh});
    };
    if (!sk.build.done()) {
        for (ExtractedInstance& e : extracted_) if (e.skinned && sk.sources.contains(e.mesh_key)) draw_as(e, 0, 0);
        return;
    }
    if (sk.failed && sk.cloth_sources.empty()) return;
    const bool jittered = temporal_method(settings) || settings.reference_offset;
    const auto make_frustum = [](const Camera& camera, const Mat4& view, std::uint32_t w, std::uint32_t h, bool pad, float aspect) {
        const Mat4 projection = camera_projection(camera, aspect);
        return Frustum::from((pad ? padded_projection(projection, w, h, 1.0f) : projection) * view);
    };
    sk.views.clear();
    const auto add_view = [&](ExtractedCamera camera, PixelRect rect, bool drawn) {
        if (!rect.width || !rect.height) return;
        (void)pose_secondary(world, camera, rect.width, rect.height, false);
        const Mat4 view = camera.world.inverse_rigid();
        const bool pad = camera.camera.target_texture.id == 0 && temporal_method(settings);
        const float aspect = camera.camera.aspect > 0 ? camera.camera.aspect : static_cast<float>(rect.width) / static_cast<float>(rect.height);
        sk.views.push_back({view, make_frustum(camera.camera, view, rect.width, rect.height, pad, aspect),
                            {camera.camera, camera.world.transform_point({}), mesh_lod_scale(settings, rect.height)}, camera.camera.layers, drawn ? camera.camera.layers : 0u});
    };
    for (const auto& camera : extractor_.cameras) {
        if (!camera.camera.target_texture.id) break;  // targets precede the screen cameras
        const auto slot = render_textures_.find(camera.camera.target_texture.id);
        if (slot != render_textures_.end()) add_view(camera, camera_pixel_rect(camera.camera, slot->second.width, slot->second.height), only_target == 0 || camera.entity == only_target);
    }
    for (const LowerCamera& lower : lower_) add_view(lower.camera, lower.rect, only_target == 0);
    const Mat4 view = camera_.world.inverse_rigid();
    const bool split = !sk.views.empty() && frame_rect != PixelRect{0, 0, settings.width, settings.height};
    const auto width = split ? frame_rect.width : unscaled_width(settings);
    const auto height = split ? frame_rect.height : unscaled_height(settings);
    const float aspect = camera_.camera.aspect > 0 ? camera_.camera.aspect : static_cast<float>(width) / static_cast<float>(std::max(1u, height));
    const Frustum frustum = make_frustum(camera_.camera, view, split ? frame_rect.width : settings.width, split ? frame_rect.height : settings.height, jittered, aspect);
    // a mirror shows the frame camera what its own layers leave out
    std::uint32_t mirrored = 0;
    if (settings.planar_probes != 0 && settings.reflection_probe_blending)
        for (const ExtractedPlanarProbe& mirror : extractor_.planar_probes) if (mirror.probe.intensity > 0) mirrored |= mirror.probe.culling_mask;
    // so does a probe's capture, which also runs in the pass of a camera rendered on request
    std::uint32_t captured = 0;
    if (!settings.neutral_light)
        for (const ExtractedReflectionProbe& p : extractor_.reflection_probes) if (p.probe.type == ReflectionProbeType::Realtime) captured |= p.probe.culling_mask;
    const std::uint32_t seen = camera_.camera.layers | mirrored | captured;
    if (!sk.views.empty() && screen_camera_)
        sk.views.push_back({view, frustum, {camera_.camera, level_eye(camera_.world.transform_point({})), mesh_lod_scale(settings, height)}, seen, only_target == 0 ? seen : captured});
    const auto in_view = [&](const ExtractedInstance& e, schema::Vec3 lo, schema::Vec3 hi) {
        const schema::Vec3 c = e.world.transform_point({(lo.x + hi.x) / 2, (lo.y + hi.y) / 2, (lo.z + hi.z) / 2});
        const float dx = hi.x - lo.x, dy = hi.y - lo.y, dz = hi.z - lo.z;
        const float radius = std::sqrt(dx * dx + dy * dy + dz * dz) / 2 * max_scale(e.world);
        if (sk.views.empty()) return frustum.contains_sphere(c, radius);
        return std::ranges::any_of(sk.views, [&](const auto& v) { return (v.drawn & e.layers) && v.frustum.contains_sphere(c, radius); });
    };
    const auto velocity_draw = [&](const ExtractedInstance& e, std::uint32_t mesh, r::BufferHandle previous, bool has_previous) {
        const auto at = static_cast<std::size_t>(&e - extracted_.data());
        Skinning::VelocityDraw d;
        d.mesh = mesh;
        d.previous = previous;
        d.has_previous = has_previous;
        std::memcpy(d.record.world, e.world.m, 64);
        std::memcpy(d.record.prev_world, at < slot_of_.size() ? store_[slot_of_[at]].prev_world : e.world.m, 64);
        return d;
    };
    // whether an instance's motion is written: the store has its record
    const auto writes_motion = [&](const ExtractedInstance& e) {
        const auto at = static_cast<std::size_t>(&e - extracted_.data());
        return sk.velocity_pipeline.valid() && !(at < slot_of_.size() && store_waits(slot_of_[at]));
    };
    // what the part drew in the last frame, invalid when that was nothing, another mesh or another level; `now` becomes its last
    const auto last_drawn = [&](std::uint64_t part, std::uint64_t source, std::uint32_t lod, r::BufferHandle now) {
        Skinning::Drawn& last = sk.drawn[part];
        const r::BufferHandle previous = last.frame + 1 == sk.shown && last.source == source && last.lod == lod ? last.vertices : r::BufferHandle{};
        last = Skinning::Drawn{now, source, sk.shown, lod};
        return previous;
    };
    const auto crowd_motion = [&](const ExtractedInstance& e, std::uint64_t part, const Skinning::Shared& group) {
        if (!moves) return;
        if (const auto it = sk.drawn.find(part); it != sk.drawn.end() && it->second.frame == sk.shown) return;  // an extra material's pass
        const r::BufferHandle previous = last_drawn(part, e.mesh_key, 0, group.vertices);  // a group skins its first LOD
        if (writes_motion(e) && (!settings.frustum_culling || in_view(e, group.lo, group.hi)))
            sk.crowd_velocity.push_back(velocity_draw(e, group.mesh, previous.valid() ? previous : group.vertices, previous.valid()));
    };
    const SkinnedMesh rigid;
    const Skinning::Source unweighted;
    const auto pose = [&](const ExtractedInstance& e, const SkinnedMesh& skin, std::size_t joints, const Mat4& to_local) {
        const auto* sm = &skin;
        sk.bones.assign(joints, Mat4{});
        bool posed = joints == 0;
        if (sm->bones.size() > 0) {
            for (std::size_t j = 0; j < joints; ++j) {
                const ecs::Entity bone = j < sm->bones.size() ? ecs::Entity::from_id(sm->bones[j].id) : ecs::Entity{};
                // a posed bone's presented world, else its transform's
                Mat4 bone_world;
                bool shown = false;
                if (presented_.worlds != nullptr) if (const auto it = presented_.worlds->find(bone.id()); it != presented_.worlds->end()) { bone_world = it->second; shown = true; }
                if (!shown && world.alive(bone)) bone_world = scene::world_of(world, bone);
                bone_world.m[12] -= render_origin_.x; bone_world.m[13] -= render_origin_.y; bone_world.m[14] -= render_origin_.z;  // the entity's world is relative to the render origin
                sk.bones[j] = to_local * bone_world;
            }
            posed = true;
        } else if (joints && pose_source_) posed = pose_source_(world, e.entity, e.renderer_mesh != 0 ? e.renderer_mesh : e.mesh_key, sk.bones);
        return posed;
    };
    const auto quality = [](const SkinnedMesh& sm, const Skinning::Source& src) {
        return sm.quality == SkinQuality::Auto ? src.influences : std::min(static_cast<std::uint32_t>(sm.quality), src.influences);
    };
    const auto warn = [&](const ExtractedInstance& e, const char* action) {
        if (sk.cloth_warned.insert(e.entity.id()).second)
            core::emit(core::Severity::Warning, "renderer", "Cloth on entity " + std::to_string(e.entity.id()) +
                       " failed to " + action + ". Drawing the ordinary mesh");
    };
    int rays_left = kClothRays;
    bool starved = false;
    const auto schedule = [&](const ExtractedInstance& e, const PreparedCloth& asset, const Cloth& component, jobs::Counter& done) {
        const auto& cloth = asset.settings;
        const schema::Vec3 position{e.world.m[12], e.world.m[13], e.world.m[14]};
        float distance = std::numeric_limits<float>::infinity();
        for (const auto& v : sk.views) if (v.layers & e.layers) distance = std::min(distance, length(v.view.transform_point(position)));
        if (!std::isfinite(distance)) distance = length(view.transform_point(position));
        if (distance >= cloth.sleep_distance) return;
        const auto* sm = world.get_read<SkinnedMesh>(e.entity);
        const auto src_it = sk.sources.find(e.mesh_key);
        if (sm && src_it == sk.sources.end()) return;
        const Skinning::Source& src = src_it != sk.sources.end() ? src_it->second : unweighted;
        if (!sm) sm = &rigid;
        auto& inst = sk.instances[mesh_part_key(e.entity.id(), e.primitive)];
        if (inst.scheduled == sk.frame) return;
        inst.scheduled = sk.frame;
        inst.solved = false;
        if (!inst.cloth || inst.source != e.mesh_key || inst.asset != asset.id) {
            inst.cloth = std::make_unique<ClothSurface>();
            inst.uploaded = 0;
            inst.placed = false;
            inst.ground.clear();
            if (!inst.cloth->bind(asset.region, cloth)) {
                inst.cloth.reset();
                return;
            }
            inst.asset = asset.id;
            inst.source = e.mesh_key;
            inst.lod = 0xFFFFFFFFu;
            inst.written[0] = inst.written[1] = false;
        }
        if (!history() && inst.written[inst.parity]) { inst.solved = true; return; }
        const Mat4 to_local = e.world.inverse();
        const auto from = inst.origin, at = render_origin_;
        const bool still = !inst.placed || (from.x == at.x && from.y == at.y && from.z == at.z && std::equal(std::begin(inst.world.m), std::end(inst.world.m), std::begin(e.world.m)));
        const Mat4 moved = still ? Mat4{} : to_local * Mat4::translation(from.x - at.x, from.y - at.y, from.z - at.z) * inst.world;
        inst.world = e.world;
        inst.origin = at;
        inst.placed = true;
        if (sm == &rigid || !pose(e, *sm, src.inverse_bind.size(), to_local)) sk.bones.clear();
        const Mat4 frame = Mat4::rotation(sm->bone_frame);
        inst.matrices.resize(sk.bones.size());
        for (std::size_t j = 0; j < sk.bones.size(); ++j) inst.matrices[j] = sk.bones[j] * frame * src.inverse_bind[j];
        cloth_capsules(world, e.entity, *sm, asset, src, sk, cloth_source_, inst.capsules);
        inst.weights.clear();
        if (!src.lods.empty() && !src.lods.front().channels.empty()) {
            inst.weights = src.lods.front().defaults;
            if (shape_source_) shape_source_(world, e.entity, src.lods.front().channels, inst.weights);
        }
        const auto air = scene_wind_at(static_cast<double>(e.world.m[12]) + static_cast<double>(at.x), static_cast<double>(e.world.m[14]) + static_cast<double>(at.z));
        const auto wind = direction(to_local, {air.velocity[0] * component.wind_scale, 0, air.velocity[2] * component.wind_scale});
        const auto gravity = direction(to_local, {0, -9.81f, 0});
        const auto ray = component.ground && distance < cloth.lod_distance ? cloth_ground() : nullptr;
        const int wanted = ray == nullptr ? 0 : still && inst.cloth->sleeping() ? 1 : kGroundRays;
        const int rays = wanted <= rays_left ? wanted : 0;
        if (rays < wanted) starved = true;
        rays_left -= rays;
        const auto solve = [&inst, &cloth, &world, ray, rays, one = static_cast<int>(sk.frame % kGroundRays), metres = max_scale(e.world), to_world = e.world, to_local, at, wind, gravity, distance, moved, time = settings.time_seconds, influences = quality(*sm, src)] {
            const schema::Vec3 origin{at.x, at.y, at.z};
            if (ray == nullptr) inst.ground.clear();
            else if (rays == 0) {
                // no ray left in this frame: the last ground stays where it is while the mesh goes on
                for (ClothGround& g : inst.ground) { g.point = moved.transform_point(g.point); g.normal = direction(moved, g.normal); }
            } else if (!ground_under(world, ray, *inst.cloth, to_world, to_local, origin, inst.heights, inst.ground, rays == 1 ? one : -1)) inst.cloth->wake();
            inst.cloth->shape(inst.weights);
            inst.solved = inst.cloth->update(cloth, inst.matrices, inst.capsules, wind, gravity, time, distance, influences, moved, inst.ground, metres);
        };
        if (jobs::started()) jobs::run({"cloth.present", "renderer", solve, &done});
        else solve();
    };
    if (!sk.cloth_sources.empty()) {
        jobs::Counter done;
        // the cloth the last frame had no rays left for goes first
        const std::size_t count = extracted_.size(), from = count != 0 ? sk.cloth_from % count : 0;
        sk.cloth_from = 0;
        for (std::size_t k = 0; k < count; ++k) {
            const auto& e = extracted_[(from + k) % count];
            if (!e.cloth) continue;
            const auto* component = world.get_read<Cloth>(e.entity);
            if (!component || !component->enabled) continue;
            const auto it = sk.cloth_sources.find(component->asset.id);
            if (it != sk.cloth_sources.end() && mesh_part_key(it->second.mesh, it->second.settings.primitive) == e.mesh_key)
                schedule(e, it->second, *component, done);
            if (starved && sk.cloth_from == 0) sk.cloth_from = (from + k) % count;
        }
        if (jobs::started()) jobs::wait(done);
    }
    std::uint64_t cloth_hash = 0, poses = 0;
    const bool shapes = std::ranges::any_of(sk.sources, [](const auto& row) { return !row.second.lods.front().shapes.empty(); });
    sk.late.clear();
    const std::size_t rows = extracted_.size();
    for (std::size_t n = 0; n < rows + sk.late.size(); ++n) {
        // the crowd groups without an instance come last: they take those the others left
        const bool late = n >= rows;
        if (n == rows) sk.find_idle();
        ExtractedInstance& e = extracted_[late ? sk.late[n - rows] : n];
        if (!e.skinned && !e.cloth && !shapes) continue;
        const auto src_it = sk.sources.find(e.mesh_key);
        const bool shaped = src_it != sk.sources.end() && !src_it->second.lods.front().shapes.empty();
        if (!e.skinned && !e.cloth && !shaped) continue;
        const auto* sm = world.get_read<SkinnedMesh>(e.entity);
        const auto part = mesh_part_key(e.entity.id(), e.primitive);
        const auto request = sk.instances.find(part);
        const bool scheduled = request != sk.instances.end() && request->second.scheduled == sk.frame;
        const bool cloth = scheduled && request->second.solved;
        if (scheduled && !cloth) warn(e, request->second.cloth ? "update" : "bind");
        if (!cloth && ((!sm && !shaped) || sk.failed)) continue;
        if (sm && src_it == sk.sources.end()) continue;
        const Skinning::Source& src = sm || shaped ? src_it->second : unweighted;
        const bool rigged = sm && !src.inverse_bind.empty();
        if (!cloth && !rigged && !shaped) continue;
        if (!sm) sm = &rigid;
        // an extra material's pass draws the vertices its primitive has this frame
        if (request != sk.instances.end() && request->second.frame == sk.frame && request->second.mesh != 0) {
            if (!cloth) e.skinned = true;
            draw_as(e, kSkinKeyBit | (part & ~0xFFF0000000000000ull), request->second.mesh);
            continue;
        }
        auto influences = quality(*sm, src);
        if (!cloth && presented_.skin_limits && !presented_.skin_limits->empty()) {
            auto owner = e.entity;
            for (int depth = 0; owner.valid() && depth < 64; ++depth, owner = ecs::parent_of(world, owner)) {
                if (const auto it = presented_.skin_limits->find(owner.id()); it != presented_.skin_limits->end()) {
                    if (it->second != 0) influences = std::min(influences, it->second);
                    break;
                }
            }
        }
        const auto begin = sk.palette.size();
        const auto pick = [&] {
            if (src.lods.size() <= 1) return 0u;
            // The largest projected sphere has the smallest denominator. Test the level table once.
            const auto center = e.world.transform_point(src.lod_proxy.bounds_center);
            float span2 = std::numeric_limits<float>::infinity();
            for (const auto& v : sk.views) if (v.layers & e.layers) span2 = std::min(span2, v.projection.span2(center));
            // the frame camera decides for what no camera's layers show
            if (!std::isfinite(span2)) return select_lod(src.lod_proxy, e.world, settings, e.lod_bias);
            return cull::mesh_level(src.lod_proxy, e.world, e.lod_bias, span2, settings.triangle_budget ? triangle_frame_.step : 0u);
        };
        std::uint32_t lod = shaped && !cloth ? pick() : 0;
        std::uint32_t morph = 0;
        float extent = 0;
        bool faced = false;  // weights of its own, other than the mesh's defaults
        if (shaped && !cloth) {
            JAGE_PROFILE_ZONE("renderer.shapes", "renderer");
            const auto& level = src.lods[lod];
            sk.weights = level.defaults;
            if (shape_source_) shape_source_(world, e.entity, level.channels, sk.weights);
            faced = sk.weights != level.defaults;
            morph = append_shape_palette(level.shapes, level.ends, sk.weights, sk.palette, extent);
        }
        // a crowd member whose group is skinned this frame draws the group's vertices, unless its own shapes are on
        std::uint64_t share = 0;
        if (!cloth && rigged && !faced && sm->bones.size() == 0 && presented_.shares != nullptr) if (const auto it = presented_.shares->find(e.entity.id()); it != presented_.shares->end()) share = it->second;
        const std::uint64_t group = share != 0 ? ((share * 0x9E3779B97F4A7C15ull) ^ e.mesh_key ^ (influences * 0x165667B19E3779F9ull)) & 0x0007FFFFFFFFFFFFull : 0;
        if (group != 0) {
            if (const auto it = sk.shared.find(group); it != sk.shared.end()) {
                crowd_motion(e, part, it->second);
                draw_as(e, it->second.key, it->second.mesh);
                ++sk.stats.shared;
                sk.palette.resize(begin);
                continue;
            }
            if (!late && !sk.groups.contains(group)) {
                sk.late.push_back(n);
                sk.palette.resize(begin);
                continue;
            }
            if (morph != 0 && lod != 0) {
                const auto& level = src.lods.front();
                sk.palette.resize(begin);
                sk.weights = level.defaults;
                morph = append_shape_palette(level.shapes, level.ends, sk.weights, sk.palette, extent);
            }
            lod = 0;  // a group skins its first LOD everywhere: its members stand at many distances
        } else if (!shaped && !cloth) lod = pick();
        const std::size_t joints = rigged ? src.inverse_bind.size() : 0;
        if (!rigged) sk.bones.clear();
        const bool posed = !cloth && rigged && pose(e, *sm, joints, e.world.inverse());
        if (!cloth && !posed && morph == 0) {
            if (!shaped) continue;
            // back at rest, one last pass keeps the motion of the return; then the static mesh draws
            const bool drew = request != sk.instances.end() && (request->second.frame + 1 == sk.frame || request->second.shown + 1 == sk.shown);
            if (!drew || !(request->second.morphed || request->second.aside)) {
                if (moves) sk.rested[part] = {sk.shown, lod};
                continue;
            }
            sk.palette.resize(begin + 12);
        }
        const schema::Vec3 low{src.lo.x - extent, src.lo.y - extent, src.lo.z - extent}, high{src.hi.x + extent, src.hi.y + extent, src.hi.z + extent};
        // the skinned bounds: the bind bounds through every weighted joint
        schema::Vec3 lo{1e30f, 1e30f, 1e30f}, hi{-1e30f, -1e30f, -1e30f};
        const std::size_t base = sk.palette.size() / 12;
        const bool turned = sm->bone_frame.x != 0 || sm->bone_frame.y != 0 || sm->bone_frame.z != 0 || sm->bone_frame.w != 1;
        const Mat4 frame = Mat4::rotation(sm->bone_frame);
        for (std::size_t j = 0; posed && j < sk.bones.size(); ++j) {
            const Mat4 m = turned ? sk.bones[j] * frame * src.inverse_bind[j] : sk.bones[j] * src.inverse_bind[j];
            for (int row = 0; row < 3; ++row) for (int col = 0; col < 4; ++col) sk.palette.push_back(m.at(row, col));
            if (!src.used[j]) continue;
            for (int c = 0; c < 8; ++c) grow(lo, hi, m.transform_point({(c & 1) != 0 ? high.x : low.x, (c & 2) != 0 ? high.y : low.y, (c & 4) != 0 ? high.z : low.z}));
        }
        if (lo.x > hi.x) { lo = low; hi = high; }
        if (!cloth && !sm->update_when_offscreen && settings.frustum_culling) {
            const bool shadows = settings.shadows && e.shadow_casting_mode != ShadowCastingMode::Off;
            if (!shadows && !in_view(e, lo, hi)) { sk.palette.resize(begin); ++sk.stats.offscreen; continue; }
        }
        // a primitive's owner key shares the 52 bits with the crowd instances' (bit 51 set): a collision is a 2^-52 chance
        const std::uint64_t owner = group != 0 ? sk.crowd_instance(group, e.mesh_key) : part;
        const std::uint64_t key = kSkinKeyBit | (owner & ~0xFFF0000000000000ull);
        Skinning::Instance& inst = sk.instances[owner];
        r::BufferHandle out;
        bool unchanged = false;
        std::uint32_t count = 0;
        if (cloth) {
            const auto& mesh = inst.cloth->mesh();
            unchanged = inst.lod == 0 && inst.written[inst.parity] && inst.uploaded == inst.cloth->revision();
            e.skinned = !unchanged;
            if (cull_) cull_->cloth_rows.push_back(static_cast<std::uint32_t>(&e - extracted_.data()));
            if (unchanged) {
                out = inst.out[inst.parity];
                count = static_cast<std::uint32_t>(mesh.positions.size());
            } else {
                const auto vertices = MeshStore::interleave(mesh);
                inst.cloth_hash = core::xxh64(vertices.data(), vertices.size() * sizeof(GpuVertex), owner);
                count = static_cast<std::uint32_t>(vertices.size());
                lo = {mesh.bounds_min.x, mesh.bounds_min.y, mesh.bounds_min.z};
                hi = {mesh.bounds_max.x, mesh.bounds_max.y, mesh.bounds_max.z};
                r::BufferDesc bd;
                bd.usage = r::BufferUsage::Vertex | r::BufferUsage::Storage;
                bd.memory = r::MemoryKind::Upload;
                bd.size = vertices.size() * sizeof(GpuVertex);
                bd.name = "cloth-vertices";
                out = device_.create_buffer(bd, bytes_of(vertices));
                if (!out.valid()) { warn(e, "upload"); continue; }
                if (!inst.aside) inst.parity ^= 1u;
                inst.aside = true;
                if (inst.out[inst.parity].valid()) device_.destroy(inst.out[inst.parity]);
                inst.out[inst.parity] = out;
                if (inst.lod != 0) {
                    inst.mesh = meshes_->set_runtime(inst.mesh, "cloth/" + std::to_string(owner), out, count, mesh.indices, lo, hi);
                    if (const auto it = mesh_binding_.find(e.mesh_key); it != mesh_binding_.end()) {
                        if (const auto* original = meshes_->mesh(it->second); original && !original->lods.empty()) {
                            const auto& level = original->lods.front();
                            meshes_->set_runtime_extra(inst.mesh, level.extra, level.extra_stride, level.extra_kind);
                        }
                    }
                    inst.lod = 0;
                } else meshes_->set_runtime_vertices(inst.mesh, out, count, lo, hi);
                inst.uploaded = inst.cloth->revision();
                meshes_->set_runtime_pose(inst.mesh, inst.cloth_hash);
            }
            cloth_hash ^= inst.cloth_hash;
        } else {
            if (inst.cloth) { inst.cloth.reset(); inst.capacity = 0; }
            e.skinned = true;
            const Skinning::SourceLod& sl = src.lods[lod];
            if (inst.source != e.mesh_key || inst.capacity < sl.vertex_count) {
                const auto last = sk.drawn.find(part);  // a group's vertices stay the part's last ones
                if (last != sk.drawn.end() && (last->second.vertices == inst.out[0] || last->second.vertices == inst.out[1])) sk.drawn.erase(last);
                for (r::BufferHandle& b : inst.out) if (b.valid()) device_.destroy(b);
                r::BufferDesc bd;
                bd.usage = r::BufferUsage::Vertex | r::BufferUsage::Storage;
                bd.memory = r::MemoryKind::Device;
                bd.size = std::max<std::uint64_t>(std::uint64_t{src.lods[0].vertex_count} * sizeof(GpuVertex), 16);
                bd.name = "skinned-vertices";
                inst.out[0] = device_.create_buffer(bd);
                inst.out[1] = device_.create_buffer(bd);
                ++sk.stats.made;
                inst.capacity = src.lods[0].vertex_count;
                inst.written[0] = inst.written[1] = false;
                inst.lod = 0xFFFFFFFFu;
                inst.source = e.mesh_key;
            }
            if (!inst.aside) inst.parity ^= 1u;
            inst.aside = true;
            out = inst.out[inst.parity];
            count = sl.vertex_count;
            if (inst.lod != lod) {
                inst.mesh = meshes_->set_runtime(inst.mesh, "skinned/" + std::to_string(owner), out, sl.vertex_count, sl.indices, lo, hi);
                meshes_->set_runtime_extra(inst.mesh, sl.uv23, sl.uv23.valid() ? static_cast<std::uint32_t>(sizeof(GpuUv23)) : 0u, sl.uv23.valid() ? ExtraStreamKind::Uv23 : ExtraStreamKind::None);
                inst.written[0] = inst.written[1] = false;  // another LOD: last frame's vertices are other vertices
                inst.lod = lod;
            } else meshes_->set_runtime_vertices(inst.mesh, out, sl.vertex_count, lo, hi);
            sk.dispatches.push_back(Skinning::Dispatch{sl.vertices, sl.weights, out, sl.vertex_count, posed ? influences : 0u, static_cast<std::uint32_t>(base), morph});
            // all the dispatch reads, but for the place of its rows in the palette
            std::uint64_t from = core::hash_combine((static_cast<std::uint64_t>(sl.vertices.index) << 32) | sl.vertices.generation, (static_cast<std::uint64_t>(lod) << 32) | (morph != 0 ? 1u : 0u));
            from = core::xxh64(sk.palette.data() + begin, (sk.palette.size() - begin) * sizeof(float), core::hash_combine(from, posed ? influences : 0u));
            meshes_->set_runtime_pose(inst.mesh, from);
            poses = core::hash_combine(poses, from);
        }
        inst.frame = sk.frame;
        if (only_target == 0) { inst.aside = false; inst.shown = sk.shown; }
        inst.morphed = morph != 0;
        if (auto [it, made] = mesh_binding_.try_emplace(key, inst.mesh); made || it->second != inst.mesh) {
            it->second = inst.mesh;
            ++binding_serial_;
            ++indexed_bindings_;  // the row names its mesh itself
        }
        if (group != 0) {
            const auto& made = sk.shared[group] = Skinning::Shared{key, lo, hi, inst.mesh, out};
            crowd_motion(e, part, made);
        } else if (const r::BufferHandle previous = moves ? last_drawn(part, e.mesh_key, lod, out) : r::BufferHandle{}; moves) {
            sk.stats.moving += previous.valid() ? 1u : 0u;
            if (writes_motion(e)) {
                auto d = velocity_draw(e, inst.mesh, previous.valid() ? previous : out, previous.valid());
                // the first shaped frame after rest moves from the static vertices
                if (const auto rest = sk.rested.find(part); !d.has_previous && morph != 0 && rest != sk.rested.end() && rest->second.frame + 1 == sk.shown && rest->second.lod == lod) {
                    d.previous = src.lods[lod].vertices;
                    d.has_previous = true;
                }
                sk.velocity.push_back(d);
            }
        }
        inst.written[inst.parity] = true;
        draw_as(e, key, inst.mesh);
        ++sk.stats.instances;
        sk.stats.vertices += count;
        sk.stats.joints += static_cast<std::uint32_t>(joints);
    }
    if (only_target == 0) std::erase_if(sk.rested, [&](const auto& row) { return row.second.frame != sk.shown; });
    if (moves) std::erase_if(sk.drawn, [&](const auto& row) { return row.second.frame != sk.shown; });
    // what nothing draws gives its buffers back: by whole frames if one drew it, since the next frame's motion reads them, else by passes
    for (auto it = sk.instances.begin(); it != sk.instances.end();) {
        const auto& instance = it->second;
        const std::uint64_t kept = instance.cloth || instance.group != 0 ? 120u : 3u;
        if (instance.frame + kept >= sk.frame || (instance.shown != 0 && instance.shown + kept >= sk.shown)) { ++it; continue; }
        if (instance.group != 0) sk.groups.erase(instance.group);
        for (r::BufferHandle& b : it->second.out) if (b.valid()) device_.destroy(b);
        if (it->second.mesh != 0) meshes_->release(it->second.mesh);
        const std::size_t unbound = mesh_binding_.erase(kSkinKeyBit | (it->first & ~0xFFF0000000000000ull));
        binding_serial_ += unbound;
        indexed_bindings_ += unbound;
        it = sk.instances.erase(it);
    }
    // timestamps only while a profiler consumer or time_skinning reads them; untimed, no slot holds a pool and no time is kept
    const bool read = device_.capabilities().timestamps && (skin_timing_ || core::profiler_consumers() != 0);
    bool measured = false;
    if (!read) {
        for (Skinning::Timing& t : sk.timing)
            if (t.pool.valid()) { device_.destroy(t.pool); t = Skinning::Timing{}; }
        sk.stats.gpu_ns = 0;
        sk.stats.gpu_measured = false;
    }
    if (!sk.dispatches.empty()) {
        const r::BufferHandle palette = frame_buffer(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(sk.palette.data()), sk.palette.size() * 4), r::BufferUsage::Storage, "skin-palette");
        std::size_t slot = sk.lists.size();
        const std::uint64_t done = device_.completed_value(r::QueueType::Graphics);
        for (std::size_t i = 0; i < sk.lists.size(); ++i) if (sk.lists[i].second <= done) { slot = i; break; }
        if (slot == sk.lists.size()) {
            r::CommandList* l = device_.create_command_list(r::QueueType::Graphics, "skinning");
            if (l == nullptr) return;
            sk.lists.emplace_back(l, 0);
            sk.timing.emplace_back();
        }
        // the slot's last pass completed: its GPU time
        Skinning::Timing& timing = sk.timing[slot];
        if (timing.pending && timing.pool.valid()) {
            std::uint64_t ns[2] = {0, 0};
            if (device_.resolve_timestamps(timing.pool, ns) && ns[1] >= ns[0]) {
                sk.stats.gpu_ns = static_cast<std::int64_t>(ns[1] - ns[0]);
                sk.stats.gpu_measured = true;
                measured = true;
                ++sk.stats.timed_frames;
                sk.stats.timed_vertices += timing.vertices;
                sk.stats.timed_gpu_ns += ns[1] - ns[0];
            }
            timing.pending = false;
        }
        if (read && !timing.pool.valid()) timing.pool = device_.create_query_pool(2);
        r::CommandList* cl = sk.lists[slot].first;
        if (timing.pool.valid()) { timing.pending = true; timing.vertices = sk.stats.vertices; }
        cl->begin();
        record_skin(*cl, sk.form, palette, sk.dispatches, timing.pool);
        sk.stats.dispatches += static_cast<std::uint32_t>(sk.dispatches.size());
        cl->end();
        r::CommandList* submit[] = {cl};
        const std::uint64_t value = device_.submit(r::QueueType::Graphics, submit);
        sk.lists[slot].second = value;
        camera_submitted_[static_cast<int>(r::QueueType::Graphics)] = std::max(camera_submitted_[static_cast<int>(r::QueueType::Graphics)], value);
    }
    skin_pose_hash_ = poses ^ cloth_hash;
    sk.stats.cpu_ns = core::now() - start;
    if (measured) core::counter("skin-gpu-ns", "renderer", sk.stats.gpu_ns);
    core::counter("skinned-instances", "renderer", sk.stats.instances);
    core::counter("skinned-vertices", "renderer", sk.stats.vertices);
}

void Renderer::add_skinned_velocity(rg::Graph& graph, rg::TextureId velocity, rg::TextureId linear_depth, const RenderSettings& settings) {
    if (!skinning_ || (skinning_->velocity.empty() && skinning_->crowd_velocity.empty()) || !skinning_->velocity_pipeline.valid() || !velocity.valid() || !linear_depth.valid()) return;
    Skinning& sk = *skinning_;
    // members of one group that shared the last one too are one instanced draw
    struct Run { std::uint32_t mesh = 0; r::BufferHandle previous; bool has_previous = false; std::uint32_t first = 0, count = 0; };
    std::vector<VelocityRecord> records;
    std::vector<Run> list;
    std::ranges::stable_sort(sk.crowd_velocity, {}, [](const Skinning::VelocityDraw& d) { return std::tuple(d.mesh, d.previous.index, d.has_previous); });
    for (const auto* draws_of : {&sk.velocity, &sk.crowd_velocity})
        for (const Skinning::VelocityDraw& d : *draws_of) {
            if (list.empty() || list.back().mesh != d.mesh || list.back().previous != d.previous || list.back().has_previous != d.has_previous)
                list.push_back(Run{d.mesh, d.previous, d.has_previous, static_cast<std::uint32_t>(records.size()), 0});
            ++list.back().count;
            records.push_back(d.record);
        }
    const r::BufferHandle draws = frame_buffer(bytes_of(records), r::BufferUsage::Storage, "skinned-velocity-draws");
    rg::PassDesc p;
    p.name = "skinned-velocity";
    rg::PassAttachment a;
    a.texture = velocity;
    a.load = r::LoadOp::Load;
    a.store = r::StoreOp::Store;
    p.colors = {a};
    p.reads = {rg::ResourceUse{linear_depth, rg::Access::ShaderRead}};
    const bool wide = graph.texture_desc(velocity).format == motion_format(1);
    if (wide && !sk.velocity_pipeline_wide.valid()) return;
    p.execute = [this, list, draws, linear_depth, settings, wide](rg::PassContext& ctx) {
        Skinning& s = *skinning_;
        ctx.list.set_viewport(r::Viewport{0, 0, static_cast<float>(settings.width), static_cast<float>(settings.height), 0, 1});
        ctx.list.set_scissor(r::Rect{0, 0, settings.width, settings.height});
        ctx.list.set_pipeline(wide ? s.velocity_pipeline_wide : s.velocity_pipeline);
        ctx.list.set_parameter_buffer(r::BindingKind::ConstantBuffer, s.slot_camera, camera_buffer_, 0);
        ctx.list.set_parameter_buffer(r::BindingKind::StorageBuffer, s.slot_draws, draws, 0);
        const std::uint32_t depth_index = device_.bindless_index(ctx.texture(linear_depth));
        constexpr float tolerance = 0.002f;
        std::uint32_t tolerance_bits;
        std::memcpy(&tolerance_bits, &tolerance, 4);
        for (std::size_t i = 0; i < list.size(); ++i) {
            const GpuMesh* m = meshes_->mesh(list[i].mesh);
            if (m == nullptr || m->lods.empty()) continue;
            const GpuLod& lod = m->lods[0];
            if (s.previous_stream) ctx.list.set_vertex_buffer(1, list[i].previous, lod.vertex_offset);
            else ctx.list.set_parameter_buffer(r::BindingKind::StorageBuffer, s.slot_previous, list[i].previous, 0);
            ctx.list.set_vertex_buffer(0, lod.vertices, lod.vertex_offset);
            ctx.list.set_index_buffer(lod.indices, lod.index_type, lod.index_offset);
            const std::uint32_t push[4] = {list[i].first, depth_index, tolerance_bits, list[i].has_previous ? 1u : 0u};
            ctx.list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(push), sizeof push));
            ctx.list.draw_indexed(lod.index_count, list[i].count, 0, 0, 0);
        }
    };
    (void)graph.add_pass(std::move(p));
}

void Renderer::ask_skinning() {
    const r::Capabilities& caps = device_.capabilities();
    if (caps.compute && caps.compute_buffers) (void)ask_shader("skinning.slang", "csSkin", r::ShaderStage::Compute);
    else (void)ask_shader("skinning.slang", "vsSkin", r::ShaderStage::Vertex);
    (void)ask_shader("skinned_velocity.slang", "vsVelocity", r::ShaderStage::Vertex);
    (void)ask_shader("skinned_velocity.slang", "fsVelocity", r::ShaderStage::Fragment);
    (void)ask_shader("skinned_velocity.slang", "fsVelocityWide", r::ShaderStage::Fragment);
}

void Renderer::release_skinning() {
    if (!skinning_) return;
    skinning_->build.reset();
    // the run's measured skinning cost, for the manual's figures and the log
    if (const SkinStats& st = skinning_->stats; st.timed_frames > 0 && st.timed_vertices > 0) {
        char line[200];
        std::snprintf(line, sizeof line, "skinning: %llu timed frames, %.0f vertices a frame, %.3f ms GPU a frame, %.4f ms per 10 000 vertices",
                      static_cast<unsigned long long>(st.timed_frames), static_cast<double>(st.timed_vertices) / static_cast<double>(st.timed_frames),
                      static_cast<double>(st.timed_gpu_ns) / static_cast<double>(st.timed_frames) / 1e6, static_cast<double>(st.timed_gpu_ns) / static_cast<double>(st.timed_vertices) * 1e4 / 1e6);
        core::emit(core::Severity::Info, "renderer", line);
    }
    for (const Skinning::Timing& t : skinning_->timing) if (t.pool.valid()) device_.destroy(t.pool);
    for (auto& [k, inst] : skinning_->instances) for (r::BufferHandle& b : inst.out) if (b.valid()) device_.destroy(b);
    for (auto& [k, src] : skinning_->sources) for (const Skinning::SourceLod& l : src.lods) { device_.destroy(l.vertices); device_.destroy(l.weights); if (l.uv23.valid()) device_.destroy(l.uv23); }
    for (const auto& [l, v] : skinning_->lists) device_.destroy_command_list(l);
    if (skinning_->form.pipeline.valid()) device_.destroy(skinning_->form.pipeline);
    skinning_->form.described.release();
    if (skinning_->velocity_pipeline.valid()) device_.destroy(skinning_->velocity_pipeline);
    if (skinning_->velocity_pipeline_wide.valid()) device_.destroy(skinning_->velocity_pipeline_wide);
    skinning_.reset();
}

bool run_skin_probe(r::Device& device, const SkinProbe& probe, std::vector<GpuVertex>& out, bool& captured, std::string& error) {
    out.clear();
    const std::size_t n = probe.source.size();
    if (n == 0 || probe.weights.size() < n * kSkinWords || probe.palette.size() % 12 != 0) { error = "the probe's vertices, weights and palette do not match"; return false; }
    SkinForm form;
    if (!build_skin_form(device, form, error)) return false;
    captured = form.capture;
    const auto bytes = [](const auto& v) { return std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(v.data()), v.size() * sizeof(v[0])); };
    r::BufferDesc bd;
    bd.usage = r::BufferUsage::Storage;
    bd.memory = r::MemoryKind::Upload;
    bd.size = n * sizeof(GpuVertex);
    bd.name = "skin-probe-source";
    const r::BufferHandle source = device.create_buffer(bd, bytes(probe.source));
    bd.size = probe.weights.size() * 4;
    bd.name = "skin-probe-weights";
    const r::BufferHandle weights = device.create_buffer(bd, bytes(probe.weights));
    bd.size = std::max<std::uint64_t>(probe.palette.size() * 4, 16);
    bd.name = "skin-probe-palette";
    const r::BufferHandle palette = device.create_buffer(bd, bytes(probe.palette));
    r::BufferDesc od;
    od.usage = r::BufferUsage::Vertex | r::BufferUsage::Storage | r::BufferUsage::CopySource;
    od.size = n * sizeof(GpuVertex);
    od.name = "skin-probe-out";
    const r::BufferHandle skinned = device.create_buffer(od);
    r::BufferDesc rd;
    rd.usage = r::BufferUsage::CopyDest;
    rd.memory = r::MemoryKind::Readback;
    rd.size = od.size;
    rd.name = "skin-probe-readback";
    const r::BufferHandle readback = device.create_buffer(rd);
    r::CommandList* cl = device.create_command_list(r::QueueType::Graphics, "skin-probe");
    cl->begin();
    const SkinDispatch d{source, weights, skinned, static_cast<std::uint32_t>(n), probe.influences, 0, probe.morph};
    record_skin(*cl, form, palette, std::span<const SkinDispatch>(&d, 1), {});
    const r::BufferBarrier to_copy{skinned, r::ResourceState::Common, r::ResourceState::CopySource};
    cl->barrier({}, std::span<const r::BufferBarrier>(&to_copy, 1));
    cl->copy_buffer(skinned, 0, readback, 0, od.size);
    cl->end();
    r::CommandList* lists[] = {cl};
    device.wait(r::QueueType::Graphics, device.submit(r::QueueType::Graphics, lists));
    const void* mapped = device.map(readback);
    if (mapped != nullptr) { out.resize(n); std::memcpy(out.data(), mapped, static_cast<std::size_t>(od.size)); }
    device.unmap(readback);
    device.destroy_command_list(cl);
    for (const r::BufferHandle b : {source, weights, palette, skinned, readback}) device.destroy(b);
    device.destroy(form.pipeline);
    if (mapped == nullptr) { error = "the skinned vertices did not read back"; return false; }
    if (const std::string gpu = r::gpu_error_text(device); !gpu.empty()) { error = gpu; return false; }
    return true;
}

}  // namespace jage::renderer
