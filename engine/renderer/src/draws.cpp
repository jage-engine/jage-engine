// source: own, manual 15 "Draws without entities"

// Draws without entities, draw buffers and the vertex input of packed meshes (manual chapter 15, "Draws without entities").
#include <algorithm>
#include <bit>
#include <cstring>

#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/renderer/renderer.hpp"
#include "shader_internal.hpp"

namespace jage::renderer {
namespace r = rhi;

void Renderer::draw_mesh(const DrawParams& params, const Mat4& world, std::uint32_t user_value) {
    draw_mesh_instanced(params, std::span<const Mat4>(&world, 1), std::span<const std::uint32_t>(&user_value, 1));
}

void Renderer::draw_mesh_instanced(const DrawParams& params, std::span<const Mat4> worlds, std::span<const std::uint32_t> user_values) {
    if (params.mesh == 0 || params.material == 0 || worlds.empty()) return;
    note_drawn(params.mesh, params.material);
    if (!user_values.empty() && user_values.size() != worlds.size()) {
        core::emit(core::Severity::Error, "renderer", "draw_mesh_instanced: " + std::to_string(user_values.size()) + " user values for " + std::to_string(worlds.size()) + " instances");
        return;
    }
    QueuedDraw d;
    d.params = params;
    d.first = static_cast<std::uint32_t>(draw_worlds_.size());
    d.count = static_cast<std::uint32_t>(worlds.size());
    draw_worlds_.insert(draw_worlds_.end(), worlds.begin(), worlds.end());
    draw_values_.resize(draw_worlds_.size(), 0);
    if (!user_values.empty()) std::copy(user_values.begin(), user_values.end(), draw_values_.begin() + static_cast<std::ptrdiff_t>(d.first));
    draws_.push_back(d);
}

bool Renderer::draw_mesh_indirect(const DrawParams& params, std::uint64_t buffer, std::span<const IndirectCommand> commands, const Mat4& world, std::span<const DrawBounds> command_bounds) {
    if (params.mesh == 0 || params.material == 0 || commands.empty()) return false;
    note_drawn(params.mesh, params.material);
    if (!command_bounds.empty() && command_bounds.size() != commands.size()) {
        core::emit(core::Severity::Error, "renderer", "draw_mesh_indirect: " + std::to_string(command_bounds.size()) + " bounds for " + std::to_string(commands.size()) + " commands");
        return false;
    }
    if (!draw_buffers_.contains(buffer)) {
        core::emit(core::Severity::Error, "renderer", "draw_mesh_indirect: no draw buffer " + std::to_string(buffer));
        return false;
    }
    recycle_indirect_queue();
    QueuedIndirect d;
    d.params = params;
    d.buffer = buffer;
    d.world = world;
    d.first = static_cast<std::uint32_t>(indirect_commands_.size());
    d.count = static_cast<std::uint32_t>(commands.size());
    d.bounds = !command_bounds.empty();
    indirect_commands_.insert(indirect_commands_.end(), commands.begin(), commands.end());
    indirect_bounds_.resize(indirect_commands_.size());
    if (d.bounds) std::copy(command_bounds.begin(), command_bounds.end(), indirect_bounds_.begin() + static_cast<std::ptrdiff_t>(d.first));
    indirect_draws_.push_back(d);
    return true;
}

void Renderer::exchange_indirect_queue() {
    presented_indirect_.swap(indirect_draws_);
    presented_commands_.swap(indirect_commands_);
    presented_bounds_.swap(indirect_bounds_);
}

void Renderer::recycle_indirect_queue() {
    if (presented_commands_.empty()) return;
    exchange_indirect_queue();
    indirect_draws_.clear();
    indirect_commands_.clear();
    indirect_bounds_.clear();
}

void Renderer::clear_draws() {
    draws_.clear(); draw_worlds_.clear(); draw_values_.clear();
    if (!keep_indirect_queue_) {
        indirect_draws_.clear(); indirect_commands_.clear(); indirect_bounds_.clear();
    }
    frame_indirect_draws_.clear(); frame_indirect_slots_.clear(); frame_indirect_bounds_.clear();
}

std::uint64_t Renderer::create_draw_buffer(std::string_view name, std::uint32_t count, std::uint32_t stride) {
    const std::uint64_t bytes = static_cast<std::uint64_t>(count) * stride;
    if (count == 0 || stride == 0 || stride % 4 != 0 || bytes > kMaxDrawBufferBytes) {
        core::emit(core::Severity::Error, "renderer", "draw buffer " + std::string(name) + ": " + std::to_string(count) + " elements of " + std::to_string(stride) + " bytes (a count, a stride of a multiple of four, at most " + std::to_string(kMaxDrawBufferBytes >> 20) + " MiB)");
        return 0;
    }
    r::BufferDesc bd;
    bd.size = bytes;
    bd.usage = r::BufferUsage::Storage | r::BufferUsage::CopySource;
    bd.memory = r::MemoryKind::Upload;
    bd.name = "draw-buffer";
    DrawBufferSlot slot;
    slot.name = std::string(name);
    slot.count = count;
    slot.stride = stride;
    slot.buffer = device_.create_buffer(bd);
    if (!slot.buffer.valid()) return 0;
    void* zero = device_.map(slot.buffer);
    if (zero == nullptr) { device_.destroy(slot.buffer); return 0; }
    std::memset(zero, 0, static_cast<std::size_t>(bytes));
    device_.unmap(slot.buffer);
    const std::uint64_t id = runtime_id("draw-buffer", name);
    draw_buffers_[id] = std::move(slot);
    return id;
}

void Renderer::DrawBufferSlot::stage(std::size_t offset, std::span<const std::uint8_t> bytes) {
    // Keep disjoint spans so a frame never issues overlapping GPU copies.
    const std::size_t end = offset + bytes.size();
    auto first = std::lower_bound(writes.begin(), writes.end(), offset, [](const DrawWrite& w, std::size_t at) { return w.offset + w.bytes.size() < at; });
    if (first == writes.end() || first->offset > end) {
        writes.insert(first, DrawWrite{offset, {bytes.begin(), bytes.end()}});
        return;
    }
    auto last = first;
    while (last + 1 != writes.end() && (last + 1)->offset <= end) ++last;
    const auto start = std::min(first->offset, offset);
    const auto limit = std::max(last->offset + last->bytes.size(), end);
    const auto old_size = first->bytes.size();
    first->bytes.resize(limit - start);
    auto* out = first->bytes.data();
    if (start < first->offset) std::memmove(out + (first->offset - start), out, old_size);
    if (last != first && limit > end) std::memcpy(out + (end - start), last->bytes.data() + (end - last->offset), limit - end);
    std::memcpy(out + (offset - start), bytes.data(), bytes.size());
    first->offset = start;
    writes.erase(first + 1, last + 1);
}

bool Renderer::set_draw_buffer_data(std::uint64_t id, std::uint32_t first, std::span<const std::uint8_t> bytes, bool stage) {
    const auto it = draw_buffers_.find(id);
    if (it == draw_buffers_.end()) return false;
    DrawBufferSlot& s = it->second;
    if (bytes.size() % s.stride != 0 || first > s.count || bytes.size() > static_cast<std::uint64_t>(s.count - first) * s.stride) {
        core::emit(core::Severity::Error, "renderer", "draw buffer " + s.name + ": " + std::to_string(bytes.size()) + " bytes at element " + std::to_string(first) + " do not fit " + std::to_string(s.count) + " elements of " + std::to_string(s.stride) + " bytes");
        return false;
    }
    if (bytes.empty()) return true;
    const bool pending = !s.writes.empty();
    if (stage || pending || s.device_local || !device_.capabilities().unified_memory) {  // the first write moves the buffer into the device's memory
        if (!pending) pending_draw_buffers_.push_back(&s);
        s.stage(static_cast<std::size_t>(first) * s.stride, bytes);
        if (stage || apply_staged_draw_buffers()) return true;
        core::emit(core::Severity::Error, "renderer", "draw buffer upload failed for " + s.name);
        return false;
    }
    void* p = device_.map(s.buffer);
    if (p == nullptr) return false;
    std::memcpy(static_cast<std::uint8_t*>(p) + static_cast<std::size_t>(first) * s.stride, bytes.data(), bytes.size());
    device_.unmap(s.buffer);
    return true;
}

Renderer::DrawUpload* Renderer::draw_upload(std::uint64_t bytes) {
    constexpr auto queue = r::QueueType::Graphics;
    const auto done = device_.completed_value(queue);
    const auto frame = device_.frame_index();
    const std::size_t limit = device_.frames_in_flight() + 4u;
    ++draw_upload_serial_;
    auto it = draw_uploads_.end();
    for (auto u = draw_uploads_.begin(); u != draw_uploads_.end(); ++u) {
        if (u->fence > done) continue;
        if (u->size > 65536 && (frame - u->frame > limit || draw_upload_serial_ - u->last_full > 2 * limit)) {
            device_.destroy(u->source);
            u->source = {};
            u->size = 0;
        }
        if (it == draw_uploads_.end() || (it->size < bytes && u->size >= bytes)) it = u;
    }
    if (it == draw_uploads_.end()) {
        if (draw_uploads_.size() < limit) {
            draw_uploads_.emplace_back();
            it = draw_uploads_.end() - 1;
        } else {
            it = std::min_element(draw_uploads_.begin(), draw_uploads_.end(), [](const DrawUpload& a, const DrawUpload& b) { return a.fence < b.fence; });
            device_.wait(queue, it->fence);
        }
    }
    if (it->list == nullptr) it->list = device_.create_command_list(queue, "draw-buffer-upload");
    if (it->list == nullptr) return nullptr;
    if (it->size < bytes) {
        const auto size = std::bit_ceil(std::max<std::uint64_t>(bytes, 256));
        const auto source = device_.create_buffer({size, r::BufferUsage::CopySource, r::MemoryKind::Upload, "draw-buffer-upload"});
        if (!source.valid()) return nullptr;
        if (it->source.valid()) device_.destroy(it->source);
        it->source = source;
        it->size = size;
    }
    if (bytes >= it->size / 4) it->last_full = draw_upload_serial_;
    it->frame = frame;
    return &*it;
}

Renderer::DrawUploadMemory Renderer::draw_upload_memory() const noexcept {
    DrawUploadMemory memory;
    for (const auto& entry : draw_buffers_)
        for (const DrawWrite& w : entry.second.writes) memory.queued_capacity += w.bytes.capacity();
    for (const auto& u : draw_uploads_) memory.upload_capacity += u.size;
    return memory;
}

bool Renderer::submit_draw_upload(std::span<const DrawCopy> copies, std::size_t bytes) {
    DrawUpload* upload = draw_upload(bytes);
    if (upload == nullptr) return false;
    auto* mapped = static_cast<std::uint8_t*>(device_.map(upload->source));
    if (mapped == nullptr) return false;
    std::size_t at = 0;
    for (const auto& copy : copies) {
        std::memcpy(mapped + at, copy.bytes.data(), copy.bytes.size());
        at += copy.bytes.size();
    }
    device_.unmap(upload->source);
    std::vector<r::BufferHandle> replaced;
    bool ok = true;
    auto& list = *upload->list;
    list.begin();
    at = 0;
    while (!copies.empty()) {
        auto& s = *copies.front().slot;
        const auto size = std::uint64_t{s.count} * s.stride;
        auto target = s.buffer;
        if (!s.device_local) {
            target = device_.create_buffer({size, r::BufferUsage::Storage | r::BufferUsage::CopyDest, r::MemoryKind::Device, "draw-buffer"});
            if (!target.valid()) {
                ok = false;
                do {
                    at += copies.front().bytes.size();
                    copies = copies.subspan(1);
                } while (!copies.empty() && copies.front().slot == &s);
                continue;
            }
        }
        const r::BufferBarrier before[] = {{target, r::ResourceState::Common, r::ResourceState::CopyDest}};
        list.barrier({}, before);
        std::size_t prev = 0;
        do {
            const auto& copy = copies.front();
            if (!s.device_local && copy.offset > prev) list.copy_buffer(s.buffer, prev, target, prev, copy.offset - prev);
            list.copy_buffer(upload->source, at, target, copy.offset, copy.bytes.size());
            at += copy.bytes.size();
            prev = copy.offset + copy.bytes.size();
            copies = copies.subspan(1);
        } while (!copies.empty() && copies.front().slot == &s);
        // Keep untouched elements when moving the host allocation to device memory.
        if (!s.device_local) {
            if (size > prev) list.copy_buffer(s.buffer, prev, target, prev, size - prev);
            replaced.push_back(s.buffer);
            s.buffer = target;
            s.device_local = true;
        }
        const r::BufferBarrier after[] = {{target, r::ResourceState::CopyDest, r::ResourceState::Common}};
        list.barrier({}, after);
    }
    list.end();
    r::CommandList* lists[] = {&list};
    upload->fence = device_.submit(r::QueueType::Graphics, lists);
    for (const auto h : replaced) device_.destroy(h);
    return ok;
}

bool Renderer::apply_staged_draw_buffers() {
    if (pending_draw_buffers_.empty()) return true;
    JAGE_PROFILE_ZONE("draw-buffer-upload", "renderer");
    constexpr std::size_t kChunk = 4u << 20;
    std::vector<DrawCopy> copies;
    std::size_t used = 0;
    std::int64_t total = 0;
    bool ok = true;
    const auto flush = [&] {
        if (copies.empty()) return true;
        const bool sent = submit_draw_upload(copies, used);
        if (!sent) ok = false;
        total += static_cast<std::int64_t>(used);
        copies.clear();
        used = 0;
        return sent;
    };
    for (auto* slot : pending_draw_buffers_) {
        std::size_t size = 0;
        for (const DrawWrite& w : slot->writes) size += w.bytes.size();
        if (size > kChunk - used) flush();
        bool sent = true;
        for (const DrawWrite& w : slot->writes) {
            for (std::size_t pos = 0; pos < w.bytes.size();) {
                const auto n = std::min(w.bytes.size() - pos, kChunk - used);
                copies.push_back({slot, w.offset + pos, {w.bytes.data() + pos, n}});
                used += n;
                pos += n;
                if (used == kChunk && !flush()) { sent = false; break; }
            }
            if (!sent) break;
        }
    }
    flush();
    for (auto* slot : pending_draw_buffers_) {
        slot->writes.clear();
        if (slot->writes.capacity() > 16) std::vector<DrawWrite>().swap(slot->writes);
    }
    pending_draw_buffers_.clear();
    core::counter("draw-buffer-bytes", "renderer", total);
    return ok;
}

bool Renderer::destroy_draw_buffer(std::uint64_t id) {
    const auto it = draw_buffers_.find(id);
    if (it == draw_buffers_.end()) return false;
    device_.destroy(it->second.buffer);  // deferred: frames in flight still read it
    std::erase(pending_draw_buffers_, &it->second);
    draw_buffers_.erase(it);
    std::erase_if(indirect_draws_, [&](const QueuedIndirect& d) { return d.buffer == id; });
    std::erase_if(presented_indirect_, [&](const QueuedIndirect& d) { return d.buffer == id; });
    std::size_t kept = 0;
    for (std::size_t i = 0; i < frame_indirect_draws_.size(); ++i) {
        if (frame_indirect_draws_[i].buffer == id) continue;
        frame_indirect_draws_[kept] = frame_indirect_draws_[i];
        if (i < frame_indirect_slots_.size() && kept < frame_indirect_slots_.size()) frame_indirect_slots_[kept] = frame_indirect_slots_[i];
        ++kept;
    }
    frame_indirect_draws_.resize(kept);
    frame_indirect_slots_.resize(std::min(frame_indirect_slots_.size(), kept));
    return true;
}

std::array<std::uint32_t, 2> Renderer::draw_buffer_size(std::uint64_t id) const noexcept {
    const auto it = draw_buffers_.find(id);
    return it == draw_buffers_.end() ? std::array<std::uint32_t, 2>{0, 0} : std::array<std::uint32_t, 2>{it->second.count, it->second.stride};
}

bool Renderer::draw_waits(const DrawParams& params, const Mat4& at) {
    const bool mesh = await_settled(params.mesh, true, &at, true), material = await_settled(params.material, false, &at, true);
    return !mesh || !material;
}

void Renderer::append_draws() {
    std::uint32_t sequence = 0;
    const bool awaiting = awaits_now();
    for (const QueuedDraw& d : draws_) {
        // a draw waits for its assets as a row does
        if (awaiting && draw_waits(d.params, draw_worlds_[d.first])) { sequence += d.count; continue; }
        ExtractedInstance x;
        x.mesh_key = submesh_id(d.params.mesh, d.params.submesh);
        x.renderer_mesh = d.params.mesh;
        x.material_key = d.params.material;
        x.layers = d.params.layers;
        x.sorting_layer = d.params.sorting_layer;
        x.order_in_layer = d.params.order_in_layer;
        x.shadow_casting_mode = d.params.shadow_casting_mode;
        x.override_block = d.params.property_block;
        x.drawn = true;
        x.has_bounds = d.params.has_bounds;
        x.bounds_min = d.params.bounds_min; x.bounds_max = d.params.bounds_max;
        for (std::uint32_t i = 0; i < d.count; ++i) {
            x.entity = ecs::Entity{sequence++, 0xFFFFFFFEu};  // generation 0xFFFFFFFE: a draw, no entity of a world
            x.world = draw_worlds_[d.first + i];
            x.user_value = draw_values_[d.first + i];
            extracted_.push_back(x);
        }
    }
}

bool Renderer::resolve_indirect(const QueuedIndirect& d, IndirectTarget& out) {
    auto refuse = [&](std::uint32_t bit, const char* why) {
        if ((indirect_warned_ & bit) == 0) core::emit(core::Severity::Error, "renderer", std::string("draw_mesh_indirect: ") + why);
        indirect_warned_ |= bit;
        return false;
    };
    const auto mb = mesh_binding_.find(submesh_id(d.params.mesh, d.params.submesh));
    const GpuMesh* mesh = mb != mesh_binding_.end() ? meshes_->mesh(mb->second) : nullptr;
    if (mesh == nullptr || mesh->lods.empty()) return refuse(1, "the mesh or its submesh has nothing uploaded");
    const auto mat = material_binding_.find(d.params.material);
    if (mat == material_binding_.end()) return refuse(2, "the material is not bound");
    out.graph_override = 0;
    out.material = d.params.property_block != 0 ? resolve_material_override(mat->second, d.params.property_block, out.graph_override) : mat->second;
    out.record = materials_->record(out.material);
    if (out.record == nullptr) return refuse(2, "the material has no record");
    out.program = material_program(materials_->shader_of(out.material));
    if (out.program < kMaterialPrograms) return refuse(4, "the material is no shader graph; only a graph reads the draw's buffer (sg_draw_*)");
    const auto buf = draw_buffers_.find(d.buffer);
    if (buf == draw_buffers_.end()) return refuse(8, "the draw buffer was destroyed");
    out.mesh = mb->second;
    out.buffer = buf->second.buffer;
    out.stride_words = buf->second.stride / 4;
    out.elements = buf->second.count;
    return true;
}

void Renderer::emit_indirect(const QueuedIndirect& d, const IndirectTarget& t, const Bucket& proto, std::vector<Bucket>& out, bool args, const std::function<bool(const DrawBounds&)>& visible) {
    const GpuMesh& mesh = *meshes_->mesh(t.mesh);
    const GpuLod& lod = mesh.lods[0];
    // one transient record per queued draw and frame, shared by the camera and the shadow views, made when a command draws
    auto record_slot = [&]() {
        const auto at = static_cast<std::size_t>(&d - frame_indirect_draws_.data());
        if (at < frame_indirect_slots_.size() && frame_indirect_slots_[at] != 0xFFFFFFFFu) return frame_indirect_slots_[at];
        GpuInstance gi{};
        std::memcpy(gi.world, d.world.m, 64);
        std::memcpy(gi.prev_world, d.world.m, 64);
        const Mat4 nit = d.world.inverse().transposed();
        std::memcpy(gi.world_inverse_transpose, nit.m, 64);
        gi.material = MaterialStore::gpu_index(t.material); gi.layers = d.params.layers;
        if (mat4_det3x3(d.world) < 0.0f) gi.flags |= kInstanceNegativeDet;
        if (d.params.has_bounds) {
            gi.bounds_min[0] = d.params.bounds_min.x; gi.bounds_min[1] = d.params.bounds_min.y; gi.bounds_min[2] = d.params.bounds_min.z;
            gi.bounds_max[0] = d.params.bounds_max.x; gi.bounds_max[1] = d.params.bounds_max.y; gi.bounds_max[2] = d.params.bounds_max.z;
        } else {
            world_bounds(d.world, mesh, gi.bounds_min, gi.bounds_max);
        }
        std::memcpy(&gi.bounds_min[3], &t.graph_override, 4);
        const std::uint32_t slot = store_transient(gi);
        if (at < frame_indirect_slots_.size()) frame_indirect_slots_[at] = slot;
        return slot;
    };
    std::uint32_t record = 0xFFFFFFFFu;
    for (std::uint32_t c = 0; c < d.count; ++c) {
        const IndirectCommand& cmd = indirect_commands_[d.first + c];
        const std::uint32_t indices = cmd.index_count != 0 ? cmd.index_count : lod.index_count;
        // a command outside the buffer or the index buffer draws nothing
        if (cmd.instance_count == 0 || static_cast<std::uint64_t>(cmd.first_instance) + cmd.instance_count > t.elements || static_cast<std::uint64_t>(cmd.first_index) + indices > lod.index_count) continue;
        // a base vertex may only move the indices where the store knows the highest one and it stays inside the vertices
        if (cmd.base_vertex != 0 && (lod.highest_index == 0xFFFFFFFFu || static_cast<std::uint64_t>(cmd.base_vertex) + lod.highest_index >= lod.vertex_count)) continue;
        if (d.bounds && !visible(frame_indirect_bounds_[d.first + c])) continue;
        if (record == 0xFFFFFFFFu) { record = static_cast<std::uint32_t>(visible_.size()); visible_.push_back({record_slot(), 0u}); }
        Bucket b = proto;
        b.mesh = t.mesh; b.lod = 0; b.material = t.material;
        b.first_instance = record;
        b.instance_count = cmd.instance_count;
        b.index_count = indices;
        b.first_index = cmd.first_index; b.base_vertex = cmd.base_vertex;
        b.draw_buffer = t.buffer; b.draw_base = cmd.first_instance; b.draw_stride = t.stride_words;
        b.layout = mesh.layout;
        if (args) { indirect_args_.push_back(indices); indirect_args_.push_back(b.instance_count); indirect_args_.push_back(b.first_index); indirect_args_.push_back(b.base_vertex); indirect_args_.push_back(0); }
        out.push_back(std::move(b));
    }
}

void Renderer::add_indirect_buckets(const RenderSettings& settings, const Frustum& frustum, const Mat4& view, std::uint32_t lit_frame) {
    for (const QueuedIndirect& d : frame_indirect_draws_) {
        if ((d.params.layers & camera_.camera.layers) == 0 || d.params.shadow_casting_mode == ShadowCastingMode::ShadowsOnly) continue;
        if (settings.frustum_culling && d.params.has_bounds && !frustum.intersects_box(d.params.bounds_min, d.params.bounds_max)) continue;
        IndirectTarget t;
        if (!resolve_indirect(d, t)) continue;
        Bucket b;
        b.shader = std::string(materials_->shader_of(t.material));
        b.transparent = materials_->transparent(t.material); b.double_sided = materials_->double_sided(t.material);
        b.flipped = effective_bucket_flipped(t.material, mat4_det3x3(d.world) < 0.0f);
        b.window = materials_->window(t.material);
        b.program = t.program;
        b.render_state = make_render_state(material_render_state(*t.record));
        apply_bucket_stencil(b, t.material);
        b.queue = t.record->queue != 0 ? t.record->queue : (t.record->flags & kTransparent) != 0 ? 3000u : 2000u;
        b.record = t.record->extension;
        b.variant = bucket_variant(t.program, *t.record, lit_frame, settings, false);
        b.debug_group = stage_group(b.program, b.variant, b.transparent, settings, forward_samples(settings, camera_.camera));
        const GpuMesh& mesh = *meshes_->mesh(t.mesh);
        const schema::Vec3 centre = d.params.has_bounds ? schema::Vec3{(d.params.bounds_min.x + d.params.bounds_max.x) / 2, (d.params.bounds_min.y + d.params.bounds_max.y) / 2, (d.params.bounds_min.z + d.params.bounds_max.z) / 2}
                                                        : d.world.transform_point(mesh.bounds_center);
        b.depth = sort_metric(centre, view);
        b.sorting_layer = d.params.sorting_layer; b.order_in_layer = d.params.order_in_layer;
        b.sort_class = 2;
        const std::size_t before = buckets_.size();
        emit_indirect(d, t, b, buckets_, false, [&](const DrawBounds& box) { return !settings.frustum_culling || frustum.intersects_box(box.min, box.max); });
        stats_.indirect_draws += static_cast<std::uint32_t>(buckets_.size() - before);
    }
}

Renderer::VertexInput Renderer::vertex_input(std::span<const r::VertexAttribute> attributes, std::uint32_t extra_stride, std::uint32_t layout) const {
    VertexInput in;
    in.attributes.assign(attributes.begin(), attributes.end());
    const GpuVertexLayout* l = meshes_->layout(layout);
    const bool packed_uv23 = l != nullptr && extra_stride == sizeof(GpuUv23) && std::any_of(attributes.begin(), attributes.end(), [](const r::VertexAttribute& a) { return a.buffer == 1 && a.semantic == "TEXCOORD" && a.semantic_index == 2; });
    in.buffers.push_back(r::VertexBufferLayout{l != nullptr ? l->stride : static_cast<std::uint32_t>(sizeof(GpuVertex)), false, false});
    if (extra_stride != 0 && !packed_uv23) in.buffers.push_back(r::VertexBufferLayout{extra_stride, false, false});
    if (l == nullptr) return in;
    in.default_slot = static_cast<std::uint32_t>(in.buffers.size());
    in.buffers.push_back(r::VertexBufferLayout{static_cast<std::uint32_t>(sizeof(GpuVertex)), false, true});
    for (r::VertexAttribute& a : in.attributes) {
        if (a.buffer == 0) {
            const GpuVertexAttribute* g = a.semantic == "POSITION" ? &l->position : a.semantic == "NORMAL" ? &l->normal : a.semantic == "TANGENT" ? &l->tangent : a.semantic == "COLOR" ? &l->color
                                        : a.semantic == "TEXCOORD" && a.semantic_index == 0 ? &l->uv0 : a.semantic == "TEXCOORD" && a.semantic_index == 1 ? &l->uv1 : nullptr;
            if (g != nullptr && g->present) { a.format = g->format; a.offset = g->offset; }
            else a.buffer = in.default_slot;  // JAGE's vertex's offset and format: the default vertex
        } else if (packed_uv23 && a.buffer == 1 && a.semantic == "TEXCOORD" && (a.semantic_index == 2 || a.semantic_index == 3)) {
            const GpuVertexAttribute* g = a.semantic_index == 2 ? &l->uv2 : &l->uv3;
            if (g->present) { a.buffer = 0; a.format = g->format; a.offset = g->offset; }
            else { a.buffer = in.default_slot; a.format = r::VertexFormat::Float2; a.offset = static_cast<std::uint32_t>(offsetof(GpuVertex, u0)); }
        }
    }
    return in;
}

void Renderer::bind_mesh_streams(r::CommandList& list, const Bucket& b, const GpuLod& lod) const {
    list.set_vertex_buffer(0, lod.vertices, lod.vertex_offset);
    const std::uint32_t extra_stride = program_extra_stride_of(b.program);
    const ExtraStreamKind want = extra_stride != 0 ? program_extra_kind_of(b.program) : ExtraStreamKind::None;
    const bool extra = extra_stride != 0 && !(b.layout != 0 && want == ExtraStreamKind::Uv23);
    if (extra) {
        const bool ok = lod.extra.valid() && lod.extra_stride == extra_stride && (lod.extra_kind == want || lod.extra_kind == ExtraStreamKind::Custom);
        list.set_vertex_buffer(1, ok ? lod.extra : zero_stream_, 0);
    }
    if (b.layout != 0) list.set_vertex_buffer(extra ? 2u : 1u, default_vertex_, 0);
    list.set_index_buffer(lod.indices, lod.index_type, lod.index_offset);
}

}  // namespace jage::renderer
