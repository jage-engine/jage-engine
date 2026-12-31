// The GL device's command list: records plain command records on any thread; jage-gl replays them at submit (manual 08, "OpenGL ES device").
#include <algorithm>
#include <cstring>
#include <string>

#include "gles_internal.hpp"

namespace jage::rhi::gles {
namespace {
constexpr std::string_view kTypeNames[kSlotTypes] = {"2D", "cube", "array", "3D"};
std::uint32_t type_of(const TextureDesc& d) noexcept {
    switch (d.type) {
        case TextureType::Texture2D: return kSlots2D; case TextureType::TextureCube: return kSlotsCube;
        case TextureType::Texture2DArray: return kSlotsArray; case TextureType::Texture3D: return kSlots3D;
    }
    return kSlots2D;
}
std::string label(const GlTexture& t) { return t.desc.name.empty() ? std::string("a texture") : "the texture " + std::string(t.desc.name); }
}  // namespace

Cmd& GlesCommandList::add(Op op) {
    cmds.emplace_back();
    cmds.back().op = op;
    return cmds.back();
}

void GlesCommandList::begin() {
    cmds.clear();
    bytes.clear();
    passes.clear();
    texture_barriers.clear();
    buffer_barriers.clear();
    textures.clear();
    buffers.clear();
    draws = dispatches = render_encoders = compute_encoders = blit_encoders = 0;
    recording_ = true;
    in_render_ = in_compute_ = blit_open_ = false;
    markers_ = 0;
    pipeline_ = nullptr;
    param_buffers_.reset();
    push_bytes_ = 0;
    pending_uses_.clear();
    pass_uses_.clear();
    window_ = 0;
    param_textures_.clear();
    reads_.clear();
}
void GlesCommandList::end() {
    (void)device_.chk(recording_, "end: list is not recording");
    (void)device_.chk(!in_render_ && !in_compute_, "end: a pass is still open");
    (void)device_.chk(markers_ == 0, "end: unbalanced markers");
    recording_ = false;
    list_name = name_;
    recorded_ = std::make_shared<const GlesRecording>(std::move(static_cast<GlesRecording&>(*this)));
    static_cast<GlesRecording&>(*this) = GlesRecording{};
}
void GlesCommandList::push_marker(std::string_view name) {
    ++markers_;
    Cmd& c = add(Op::PushMarker);
    c.first = static_cast<std::uint32_t>(bytes.size());
    c.count = static_cast<std::uint32_t>(name.size());
    bytes.insert(bytes.end(), name.begin(), name.end());
}
void GlesCommandList::pop_marker() {
    if (!device_.chk(markers_ > 0, "pop_marker without push")) return;
    --markers_;
    add(Op::PopMarker);
}

void GlesCommandList::barrier(std::span<const TextureBarrier> tbs, std::span<const BufferBarrier> bbs) {
    Cmd& c = add(Op::Barrier);
    c.first = static_cast<std::uint32_t>(texture_barriers.size());
    c.count = static_cast<std::uint32_t>(tbs.size());
    c.b = static_cast<std::uint32_t>(buffer_barriers.size());
    c.a = static_cast<std::uint32_t>(bbs.size());
    texture_barriers.insert(texture_barriers.end(), tbs.begin(), tbs.end());
    buffer_barriers.insert(buffer_barriers.end(), bbs.begin(), bbs.end());
    for (const TextureBarrier& b : tbs) {
        const GlTexture* t = device_.textures_.get(b.texture);
        TextureRange r;
        if (t == nullptr) continue;
        if (!resolve_range(t->desc, b.range, r)) { (void)device_.chk(false, "barrier: the range leaves " + label(*t)); continue; }
        const auto overlaps = [&](const TextureRange& k) { return k.mip < r.mip + r.mips && r.mip < k.mip + k.mips && k.layer < r.layer + r.layers && r.layer < k.layer + k.layers; };
        std::erase_if(reads_, [&](const KnownRead& k) { return k.texture == b.texture && overlaps(k.range); });
        if (b.after == ResourceState::ShaderRead || b.after == ResourceState::DepthRead) reads_.push_back(KnownRead{b.texture, r});
    }
}

void GlesCommandList::use_resources(std::span<const TextureHandle> ts, std::span<const BufferHandle>) {
    // a texture declared twice is one read
    const bool open = in_render_ || in_compute_;
    std::vector<TextureHandle>& uses = open ? pass_uses_ : pending_uses_;
    const std::size_t before = uses.size();
    for (const TextureHandle t : ts)
        if (std::find(uses.begin(), uses.end(), t) == uses.end()) uses.push_back(t);
    if (!open || uses.size() == before) return;
    Cmd& c = add(Op::Uses);
    c.first = static_cast<std::uint32_t>(textures.size());
    c.count = static_cast<std::uint32_t>(uses.size() - before);
    textures.insert(textures.end(), uses.begin() + static_cast<std::ptrdiff_t>(before), uses.end());
}

void GlesCommandList::begin_render_pass(const RenderPassDesc& desc) {
    if (!device_.chk(recording_ && !in_render_ && !in_compute_, "begin_render_pass: not recording or a pass is open")) return;
    if (!device_.chk(desc.color_count <= kMaxColorTargets, "begin_render_pass: too many color targets")) return;
    for (std::uint32_t i = 0; i < desc.color_count; ++i)
        if (const GlTexture* t = device_.textures_.get(desc.colors[i].texture); t != nullptr && !device_.chk(transient_attachment_valid(t->desc.usage, desc.colors[i].load, desc.colors[i].store), "begin_render_pass: a Transient attachment is neither loaded nor stored")) return;
    if (const GlTexture* t = device_.textures_.get(desc.depth.texture); t != nullptr && !device_.chk(transient_attachment_valid(t->desc.usage, desc.depth.load, desc.depth.store), "begin_render_pass: a Transient attachment is neither loaded nor stored")) return;
    in_render_ = true;
    blit_open_ = false;
    ++render_encoders;
    pipeline_ = nullptr;
    param_buffers_.reset();
    pass_ = desc;
    pass_.name = {};
    passes.push_back(pass_);
    pass_.name = desc.name;
    Cmd& c = add(Op::BeginRender);
    c.a = static_cast<std::uint32_t>(passes.size() - 1);
    c.first = static_cast<std::uint32_t>(textures.size());
    c.count = static_cast<std::uint32_t>(pending_uses_.size());
    textures.insert(textures.end(), pending_uses_.begin(), pending_uses_.end());
    pass_uses_.swap(pending_uses_);
    pending_uses_.clear();
}
void GlesCommandList::end_render_pass() {
    if (!device_.chk(in_render_, "end_render_pass without begin")) return;
    in_render_ = false;
    pipeline_ = nullptr;
    param_buffers_.reset();
    pass_uses_.clear();
    add(Op::EndRender);
}

void GlesCommandList::set_pipeline(PipelineHandle p) {
    const GlPipeline* gp = device_.pipelines_.get(p);
    if (!device_.chk(gp != nullptr, "set_pipeline: pipeline is not alive")) return;
    if (!device_.chk(gp->compute ? in_compute_ : in_render_, "set_pipeline: pipeline kind does not match the open pass")) return;
    pipeline_ = gp;
    param_buffers_.reset();
    push_bytes_ = gp->program->push_bytes;
    add(Op::Pipeline).p0 = const_cast<GlPipeline*>(gp);
}
void GlesCommandList::set_viewport(const Viewport& vp) {
    Cmd& c = add(Op::Viewport);
    c.f[0] = vp.x; c.f[1] = vp.y; c.f[2] = vp.width; c.f[3] = vp.height; c.f[4] = vp.min_depth; c.f[5] = vp.max_depth;
}
void GlesCommandList::set_scissor(const Rect& r) {
    Cmd& c = add(Op::Scissor);
    c.s = r.x;
    c.e = static_cast<std::uint32_t>(std::max(r.y, 0));
    c.a = r.width;
    c.b = r.height;
}
void GlesCommandList::set_stencil_reference(std::uint8_t ref) { add(Op::StencilRef).a = ref; }
void GlesCommandList::set_vertex_buffer(std::uint32_t slot, BufferHandle buffer, std::uint64_t offset) {
    GlBuffer* b = device_.buffers_.get(buffer);
    if (!device_.chk(b != nullptr, "set_vertex_buffer: buffer is not alive")) return;
    if (!device_.chk(slot < 16, "set_vertex_buffer: slot out of range")) return;
    Cmd& c = add(Op::VertexBuffer);
    c.a = slot;
    c.p0 = b;
    c.x = offset;
}
void GlesCommandList::set_index_buffer(BufferHandle buffer, IndexType type, std::uint64_t offset) {
    GlBuffer* b = device_.buffers_.get(buffer);
    if (!device_.chk(b != nullptr, "set_index_buffer: buffer is not alive")) return;
    Cmd& c = add(Op::IndexBuffer);
    c.a = type == IndexType::UInt16 ? 0u : 1u;
    c.p0 = b;
    c.x = offset;
}
void GlesCommandList::push_constants(std::span<const std::uint8_t> data) {
    (void)device_.chk(data.size() <= kMaxPushConstantBytes, "push_constants: more than kMaxPushConstantBytes");
    if (pipeline_ != nullptr && data.size() < push_bytes_ && push_bytes_ <= kMaxPushConstantBytes) (void)device_.chk(false, short_push_message(data.size(), push_bytes_));
    Cmd& c = add(Op::Push);
    c.first = static_cast<std::uint32_t>(bytes.size());
    c.count = static_cast<std::uint32_t>(std::min<std::size_t>(data.size(), kMaxPushConstantBytes));
    bytes.insert(bytes.end(), data.begin(), data.begin() + static_cast<std::ptrdiff_t>(c.count));
}
void GlesCommandList::set_parameter_buffer(BindingKind kind, std::uint32_t slot, BufferHandle buffer, std::uint64_t offset) {
    if (slot == kNoParameterSlot) return;
    if (!device_.chk(slot < kParameterSlotLimit, "set_parameter_buffer: slot out of range")) return;
    GlBuffer* b = device_.buffers_.get(buffer);
    if (!device_.chk(b != nullptr, "set_parameter_buffer: buffer is not alive")) return;
    if (kind == BindingKind::StorageBuffer && !device_.chk((b->desc.usage & BufferUsage::Storage) != 0, "set_parameter_buffer: " + (b->desc.name.empty() ? std::string("a buffer") : "the buffer " + std::string(b->desc.name)) + " is bound as a storage buffer without BufferUsage::Storage")) return;
    if (kind == BindingKind::StorageBuffer && !device_.chk(offset < b->desc.size, "set_parameter_buffer: storage offset past the buffer")) return;
    if (kind == BindingKind::StorageBuffer && in_compute_ && !device_.chk(offset % device_.capabilities().storage_offset_alignment == 0, "set_parameter_buffer: unaligned storage block")) return;
    if (kind == BindingKind::StorageBuffer && !device_.chk(offset % kRecordTexelBytes == 0, "set_parameter_buffer: a storage buffer's offset is a multiple of 16 bytes on OpenGL ES (its records are 16-byte texels)")) return;
    Cmd& c = add(Op::ParamBuffer);
    c.a = static_cast<std::uint32_t>(kind);
    c.b = slot;
    c.p0 = b;
    c.x = offset;
    param_buffers_.set(kind, slot);
}
void GlesCommandList::set_parameter_texture(BindingKind kind, std::uint32_t slot, TextureHandle texture, const TextureRange& range) {
    if (slot == kNoParameterSlot) return;
    if (!device_.chk(in_render_ || in_compute_, "set_parameter_texture outside a pass")) return;
    if (!device_.chk(slot < kParameterTextureSlotLimit, "set_parameter_texture: slot out of range")) return;
    GlTexture* t = device_.textures_.get(texture);
    if (!device_.chk(t != nullptr, "set_parameter_texture: texture is not alive")) return;
    TextureRange r;
    if (!resolve_range(t->desc, range, r)) { (void)device_.chk(false, "set_parameter_texture: the range leaves " + label(*t)); return; }
    if (pipeline_ != nullptr && !param_buffers_.texture(kind, slot, device_.check_texture_kind(pipeline_->name, pipeline_->declared_textures, kind, slot, t->desc, r))) return;
    if (const std::string error = parameter_texture_error(t->desc, kind, r); !error.empty()) { (void)device_.chk(false, error); return; }
    if (kind == BindingKind::StorageTexture && !device_.chk(device_.es31_, "set_parameter_texture: storage textures need the gl31 or gl32 class")) return;
    Cmd& c = add(Op::ParamTexture);
    c.a = slot;
    c.b = r.mip; c.c = r.mips; c.d = r.layer; c.e = r.layers;
    c.s = static_cast<std::int32_t>(kind);
    c.p0 = t;
    const auto it = std::find_if(param_textures_.begin(), param_textures_.end(), [&](const ParamTex& p) { return p.slot == slot; });
    if (kind == BindingKind::Texture) {
        if (it != param_textures_.end()) *it = ParamTex{slot, texture, r};
        else param_textures_.push_back(ParamTex{slot, texture, r});
    }
}
void GlesCommandList::set_bindless_window(std::uint32_t textures_window, std::uint32_t buffers_window) {
    (void)buffers_window;
    if (!device_.chk(recording_, "set_bindless_window: list is not recording")) return;
    if (!device_.chk(textures_window < std::max(1u, device_.texture_windows()), "set_bindless_window: window beyond the bindless table")) return;
    window_ = textures_window;
    add(Op::Window).a = textures_window;
}

// A draw samples its pass's declared textures in slots by type: too many of one type, or a texture of the pass's own attachments, refuse it.
bool GlesCommandList::check_slots(std::string_view call) {
    const UnitPlan& u = pipeline_->program->plan;
    const std::string pass = pass_.name.empty() ? std::string("a pass") : "the pass " + std::string(pass_.name);
    const std::string where = pass + " with the pipeline " + (pipeline_->name.empty() ? std::string("(unnamed)") : pipeline_->name);
    std::vector<const GlTexture*> sampled;
    std::array<std::uint32_t, kSlotTypes> pass_reads{}, window_reads{};
    std::array<const GlTexture*, kSlotTypes> first_left_out{};
    std::array<std::uint32_t, kSlotTypes> left_out_entry{};
    std::vector<std::uint32_t> taken;
    std::vector<std::uint32_t> declared;
    for (const TextureHandle h : pass_uses_) {
        const GlTexture* t = device_.textures_.get(h);
        if (t == nullptr) continue;
        const std::uint32_t type = type_of(t->desc);
        if (u.count[type] == 0) continue;
        device_.declared_indices(*t, window_, declared);
        if (declared.empty()) continue;
        for (const std::uint32_t index : declared) { ++pass_reads[type]; taken.push_back(slot_map_index(index)); }
        sampled.push_back(t);
    }
    for (std::uint32_t type = 0; type < kSlotTypes; ++type) {
        if (pass_reads[type] <= u.count[type]) continue;
        if (!pipeline_->first_overflow()) return false;
        (void)device_.chk(false, std::string(call) + " in " + where + ": " + std::to_string(pass_reads[type]) + " " + std::string(kTypeNames[type]) +
                                     " textures declared with use_resources, the program has " + std::to_string(u.count[type]) + " " + std::string(kTypeNames[type]) +
                                     " units (manual 08, \"OpenGL ES device\")");
        return false;
    }
    for (std::uint32_t o = 0; o < kWindowSlots; ++o) {
        const GlTexture* t = device_.table_texture(device_.window_entry(window_, o));
        if (t == nullptr || std::find(taken.begin(), taken.end(), kGlobalHandles + o) != taken.end()) continue;
        const std::uint32_t type = type_of(t->desc);
        if (u.count[type] == 0) continue;
        if (pass_reads[type] + window_reads[type] >= u.count[type] && first_left_out[type] == nullptr) { first_left_out[type] = t; left_out_entry[type] = o; }
        ++window_reads[type];
        sampled.push_back(t);
    }
    for (std::uint32_t type = 0; type < kSlotTypes; ++type) {
        if (first_left_out[type] == nullptr) continue;
        if (!pipeline_->first_overflow()) return false;
        (void)device_.chk(false, std::string(call) + " in " + where + ": " + label(*first_left_out[type]) + " (window " + std::to_string(window_) + ", entry " +
                                     std::to_string(left_out_entry[type]) + ") has no " + std::string(kTypeNames[type]) + " unit: " + std::to_string(pass_reads[type] + window_reads[type]) +
                                     " " + std::string(kTypeNames[type]) + " textures for " + pass + " and its window, the program has " + std::to_string(u.count[type]) +
                                     " " + std::string(kTypeNames[type]) + " units (manual 08, \"OpenGL ES device\")");
        return false;
    }
    std::vector<const ParamTex*> params;
    for (const UnitPlan::Param& param : u.params)
        for (const ParamTex& p : param_textures_)
            if (p.slot == param.slot) params.push_back(&p);
    const auto check_attachment = [&](TextureHandle att, std::uint32_t mip) -> bool {
        const GlTexture* t = device_.textures_.get(att);
        if (t == nullptr) return true;
        // a parameter texture binds its own mip range
        for (const ParamTex* p : params)
            if (p->texture == att && mip >= p->range.mip && mip < p->range.mip + p->range.mips) {
                (void)device_.chk(false, std::string(call) + " in " + pass + ": " + label(*t) + " is sampled and an attachment of the pass (a feedback loop)");
                return false;
            }
        if (std::find(sampled.begin(), sampled.end(), t) == sampled.end()) return true;
        // a slot texture whose read ranges this list set all leave out the attached mip samples other mips only
        bool known = false, loop = false;
        for (const KnownRead& k : reads_)
            if (k.texture == att) { known = true; loop = loop || (mip >= k.range.mip && mip < k.range.mip + k.range.mips); }
        if (known && !loop) return true;
        (void)device_.chk(false, std::string(call) + " in " + pass + ": " + label(*t) + " is sampled and an attachment of the pass (a feedback loop)");
        return false;
    };
    for (std::uint32_t i = 0; i < pass_.color_count; ++i)
        if (!check_attachment(pass_.colors[i].texture, pass_.colors[i].mip)) return false;
    return check_attachment(pass_.depth.texture, 0);
}

bool GlesCommandList::check_declared_buffers(std::string_view call) const {
    if (param_buffers_.refused()) return false;
    if (!device_.validation() || pipeline_ == nullptr) return true;
    const std::string err = param_buffers_.unset_error(call, pipeline_->name, pipeline_->declared_buffers);
    return err.empty() || device_.chk(false, err);
}

bool GlesCommandList::draw_allowed(std::string_view call, std::uint32_t first_instance) {
    if (!device_.chk(in_render_ && pipeline_ != nullptr, std::string(call) + ": no render pass or pipeline")) return false;
    if (first_instance != 0) {
        (void)device_.chk(false, std::string(call) + ": first_instance " + std::to_string(first_instance) +
                                     " on a device without base instance (Capabilities::base_instance): the base goes into the push block (manual 08, \"OpenGL ES device\")");
        device_.count_skipped_draw();
        return false;
    }
    if (!check_declared_buffers(call)) { device_.count_skipped_draw(); return false; }
    if (!check_slots(call)) { device_.count_skipped_draw(); return false; }
    return true;
}

void GlesCommandList::draw(std::uint32_t vertices, std::uint32_t instances, std::uint32_t first_vertex, std::uint32_t first_instance) {
    if (!draw_allowed("draw", first_instance)) return;
    ++draws;
    Cmd& c = add(Op::Draw);
    c.a = vertices; c.b = instances; c.c = first_vertex;
}
void GlesCommandList::draw_indexed(std::uint32_t indices, std::uint32_t instances, std::uint32_t first_index, std::int32_t vertex_offset, std::uint32_t first_instance) {
    if (!draw_allowed("draw_indexed", first_instance)) return;
    if (!device_.chk(vertex_offset >= 0, "draw_indexed: a negative vertex offset (OpenGL ES 3.0 has no base vertex; the device moves the attribute pointers)")) return;
    ++draws;
    Cmd& c = add(Op::DrawIndexed);
    c.a = indices; c.b = instances; c.c = first_index; c.s = vertex_offset;
}
void GlesCommandList::draw_indirect(BufferHandle args, std::uint64_t offset, std::uint32_t count, std::uint32_t stride) {
    GlBuffer* b = device_.buffers_.get(args);
    if (!device_.chk(b != nullptr, "draw_indirect: args is not alive") || !draw_allowed("draw_indirect", 0)) return;
    ++draws;
    Cmd& c = add(Op::DrawIndirect);
    c.p0 = b; c.x = offset; c.a = count; c.b = stride == 0 ? 16u : stride;
}
void GlesCommandList::draw_indexed_indirect(BufferHandle args, std::uint64_t offset, std::uint32_t count, std::uint32_t stride) {
    GlBuffer* b = device_.buffers_.get(args);
    if (!device_.chk(b != nullptr, "draw_indexed_indirect: args is not alive") || !draw_allowed("draw_indexed_indirect", 0)) return;
    ++draws;
    Cmd& c = add(Op::DrawIndexedIndirect);
    c.p0 = b; c.x = offset; c.a = count; c.b = stride == 0 ? 20u : stride;
}
void GlesCommandList::draw_indexed_indirect_count(BufferHandle, std::uint32_t, BufferHandle, std::uint64_t, std::uint32_t) {
    (void)device_.chk(false, "draw_indexed_indirect_count: OpenGL ES has no draw counts (Capabilities::draw_count)");
}

void GlesCommandList::begin_compute_pass(const ComputePassDesc& desc) {
    if (!device_.chk(recording_ && !in_render_ && !in_compute_, "begin_compute_pass: not recording or a pass is open")) return;
    if (!device_.chk(device_.es31_, "begin_compute_pass: the gl30 class has no compute (Capabilities::compute)")) return;
    in_compute_ = true;
    blit_open_ = false;
    ++compute_encoders;
    pipeline_ = nullptr;
    param_buffers_.reset();
    Cmd& c = add(Op::BeginCompute);
    c.p0 = desc.timestamps.valid() && desc.timestamp_begin != kNoTimestamp ? device_.pools_.get(desc.timestamps) : nullptr;
    c.a = desc.timestamp_begin;
    c.first = static_cast<std::uint32_t>(textures.size());
    c.count = static_cast<std::uint32_t>(pending_uses_.size());
    textures.insert(textures.end(), pending_uses_.begin(), pending_uses_.end());
    pass_uses_.swap(pending_uses_);
    pending_uses_.clear();
    pass_ = RenderPassDesc{};
    pass_.name = desc.name;
    end_pool_ = desc.timestamps.valid() && desc.timestamp_end != kNoTimestamp ? device_.pools_.get(desc.timestamps) : nullptr;
    end_index_ = desc.timestamp_end;
}
void GlesCommandList::end_compute_pass() {
    if (!device_.chk(in_compute_, "end_compute_pass without begin")) return;
    in_compute_ = false;
    pipeline_ = nullptr;
    param_buffers_.reset();
    pass_uses_.clear();
    Cmd& c = add(Op::EndCompute);
    c.p0 = end_pool_;
    c.a = end_index_;
}
void GlesCommandList::dispatch(std::uint32_t x, std::uint32_t y, std::uint32_t z) {
    if (!device_.chk(in_compute_ && pipeline_ != nullptr, "dispatch: no compute pass or pipeline")) return;
    if (!check_declared_buffers("dispatch")) return;
    if (!check_slots("dispatch")) return;
    ++dispatches;
    Cmd& c = add(Op::Dispatch);
    c.a = x; c.b = y; c.c = z;
}
void GlesCommandList::dispatch_indirect(BufferHandle args, std::uint64_t offset) {
    GlBuffer* b = device_.buffers_.get(args);
    if (!device_.chk(in_compute_ && pipeline_ != nullptr && b != nullptr, "dispatch_indirect: no compute pass, pipeline or args")) return;
    if (!check_declared_buffers("dispatch_indirect")) return;
    ++dispatches;
    Cmd& c = add(Op::DispatchIndirect);
    c.p0 = b;
    c.x = offset;
}

void GlesCommandList::copy_buffer(BufferHandle src, std::uint64_t so, BufferHandle dst, std::uint64_t doff, std::uint64_t size) {
    if (!device_.chk(!in_render_ && !in_compute_, "copy_buffer inside a pass")) return;
    GlBuffer* s = device_.buffers_.get(src);
    GlBuffer* d = device_.buffers_.get(dst);
    if (!device_.chk(s != nullptr && d != nullptr, "copy_buffer: a buffer is not alive")) return;
    if (!device_.chk(so + size <= s->desc.size && doff + size <= d->desc.size, "copy_buffer: range out of bounds")) return;
    copy_run();
    Cmd& c = add(Op::CopyBuffer);
    c.p0 = s; c.p1 = d; c.x = so; c.y = doff; c.z = size;
}
void GlesCommandList::copy_buffer_to_texture(BufferHandle src, std::uint64_t so, std::uint32_t pitch, TextureHandle dst, const TextureRegion& region) {
    if (!device_.chk(!in_render_ && !in_compute_, "copy_buffer_to_texture inside a pass")) return;
    GlBuffer* s = device_.buffers_.get(src);
    GlTexture* t = device_.textures_.get(dst);
    if (!device_.chk(s != nullptr && t != nullptr, "copy_buffer_to_texture: a resource is not alive")) return;
    if (!device_.chk(t->desc.samples <= 1, "copy_buffer_to_texture: a multisampled target")) return;
    const std::uint32_t bpp = format_info(t->desc.format).bytes;
    if (!device_.chk(format_is_compressed(t->desc.format) || (bpp != 0 && pitch % bpp == 0), "copy_buffer_to_texture: the row pitch is not a whole number of texels")) return;
    copy_run();
    Cmd& c = add(Op::CopyBufferToTexture);
    c.p0 = s; c.p1 = t; c.x = so; c.a = pitch; c.r0 = region;
}
void GlesCommandList::copy_texture_to_buffer(TextureHandle src, const TextureRegion& region, BufferHandle dst, std::uint64_t doff, std::uint32_t pitch) {
    if (!device_.chk(!in_render_ && !in_compute_, "copy_texture_to_buffer inside a pass")) return;
    GlTexture* t = device_.textures_.get(src);
    GlBuffer* d = device_.buffers_.get(dst);
    if (!device_.chk(t != nullptr && d != nullptr, "copy_texture_to_buffer: a resource is not alive")) return;
    if (!device_.chk(!format_is_compressed(t->desc.format) && !format_is_depth(t->desc.format) && t->desc.samples <= 1,
                     "copy_texture_to_buffer: OpenGL ES reads back single-sample colour textures only, not " + label(*t))) return;
    const std::uint32_t bpp = format_info(t->desc.format).bytes;
    if (!device_.chk(bpp != 0 && pitch % bpp == 0, "copy_texture_to_buffer: the row pitch is not a whole number of texels")) return;
    copy_run();
    Cmd& c = add(Op::CopyTextureToBuffer);
    c.p0 = t; c.p1 = d; c.x = doff; c.a = pitch; c.r0 = region;
}
void GlesCommandList::copy_texture(TextureHandle src, const TextureRegion& sr, TextureHandle dst, const TextureRegion& dr) {
    if (!device_.chk(!in_render_ && !in_compute_, "copy_texture inside a pass")) return;
    GlTexture* s = device_.textures_.get(src);
    GlTexture* d = device_.textures_.get(dst);
    if (!device_.chk(s != nullptr && d != nullptr && s->desc.format == d->desc.format, "copy_texture: resources not alive or formats differ")) return;
    if (!device_.chk(!format_is_compressed(s->desc.format), "copy_texture: OpenGL ES 3 copies no compressed texels between textures")) return;
    copy_run();
    Cmd& c = add(Op::CopyTexture);
    c.p0 = s; c.p1 = d; c.r0 = sr; c.r1 = dr;
}
void GlesCommandList::write_timestamp(QueryPoolHandle pool, std::uint32_t index) {
    if (!device_.chk(!in_render_ && !in_compute_, "write_timestamp inside a pass; use the pass descriptors")) return;
    blit_open_ = false;
    ++blit_encoders;
    Cmd& c = add(Op::Timestamp);
    c.p0 = device_.pools_.get(pool);
    c.a = index;
}
bool GlesCommandList::capture_vertices(PipelineHandle pipeline, std::span<const BufferHandle> vertex_buffers, BufferHandle out, std::uint64_t out_offset, std::uint32_t first_vertex, std::uint32_t count) {
    if (!device_.chk(recording_ && !in_render_ && !in_compute_, "capture_vertices: outside passes only")) return false;
    const GlPipeline* p = device_.pipelines_.get(pipeline);
    if (!device_.chk(p != nullptr, "capture_vertices: the pipeline is not alive")) return false;
    if (!device_.chk(!p->compute && p->program->capture_stride > 0, "capture_vertices: the pipeline " + p->name + " captures no outputs")) return false;
    GlBuffer* o = device_.buffers_.get(out);
    if (!device_.chk(o != nullptr, "capture_vertices: the output buffer is not alive")) return false;
    if (!device_.chk(out_offset + std::uint64_t{count} * p->program->capture_stride <= o->desc.size,
                     "capture_vertices: " + std::to_string(count) + " vertices of " + std::to_string(p->program->capture_stride) + " bytes leave the output buffer")) return false;
    for (const BufferHandle b : vertex_buffers)
        if (!device_.chk(device_.buffers_.alive(b), "capture_vertices: a vertex buffer is not alive")) return false;
    copy_run();
    Cmd& c = add(Op::Capture);
    c.p0 = const_cast<GlPipeline*>(p);
    c.p1 = o;
    c.x = out_offset;
    c.a = first_vertex;
    c.b = count;
    c.first = static_cast<std::uint32_t>(buffers.size());
    c.count = static_cast<std::uint32_t>(vertex_buffers.size());
    buffers.insert(buffers.end(), vertex_buffers.begin(), vertex_buffers.end());
    return true;
}

}  // namespace jage::rhi::gles
