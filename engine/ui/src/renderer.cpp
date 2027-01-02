#include "jage/core/diagnostics.hpp"
#include "jage/core/saturate.hpp"
#include "jage/ui/renderer.hpp"
#include "jage/ui/canvas_requests.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "jage/rhi/shader_code.hpp"
#include "jage/shaders/compiler.hpp"

namespace jage::ui {
namespace {
using namespace rhi;

// canvas.slang's gPush (128 bytes): flags 1 linear, 2 premultiplied; up to two active rounded clips (c0_rect holds clear in fsResolve)
struct Push {
    float viewport[2] = {0, 0};
    std::uint32_t texture = 0, sampler = 0, flags = 0, clip_count = 0, behind = 0, has_behind = 0;
    float c0_rect[4] = {0, 0, 0, 0}, c0_rx[4] = {0, 0, 0, 0}, c0_ry[4] = {0, 0, 0, 0};
    float c1_rect[4] = {0, 0, 0, 0}, c1_rx[4] = {0, 0, 0, 0}, c1_ry[4] = {0, 0, 0, 0};
};
static_assert(sizeof(Push) == 128);

BindingKind kind_of(shaders::BindingKind k) {
    switch (k) {
        case shaders::BindingKind::ConstantBuffer: return BindingKind::ConstantBuffer;
        case shaders::BindingKind::Texture: return BindingKind::Texture;
        case shaders::BindingKind::StorageTexture: return BindingKind::StorageTexture;
        case shaders::BindingKind::Sampler: return BindingKind::Sampler;
        case shaders::BindingKind::PushConstant: return BindingKind::PushConstants;
        default: return BindingKind::StorageBuffer;
    }
}
void precompile_canvas_shaders(Device& dev, bool with_resolve) {
    if (!shaders::compiler_available()) return;
    const shaders::Target target = shader_target(dev);
    std::vector<shaders::CompileRequest> reqs;
    for (const std::string_view entry : {"vsMain", "fsMain"}) {
        shaders::CompileRequest req = canvas_request(target, entry);
        if (!req.source_path.empty()) reqs.push_back(std::move(req));
    }
    if (with_resolve) {
        for (const std::string_view entry : {"vsFull", "fsResolve"}) {
            shaders::CompileRequest req = canvas_request(target, entry);
            if (!req.source_path.empty()) reqs.push_back(std::move(req));
        }
    }
    shaders::precompile_batch(reqs);
}

using Compiled = std::vector<std::shared_ptr<const shaders::CompileResult>>;

// `keep` takes the compile result: the binding names read it, so it lasts as long as `bindings`.
bool build_shader(Device& dev, std::string_view entry, ShaderStage stage, std::unique_ptr<ShaderObject>& object, std::vector<ShaderBinding>& bindings, Compiled& keep, std::string& error) {
    const shaders::CompileRequest req = canvas_request(shader_target(dev), entry);
    if (req.source_path.empty()) { error = "ui canvas: no request for the entry " + std::string(entry); return false; }
    const shaders::UncheckedAnswers for_a_frame;
    keep.push_back(std::make_shared<const shaders::CompileResult>(shaders::compile(req)));
    const shaders::CompileResult& res = *keep.back();
    if (!res.ok) { error = "ui canvas shader: " + res.diagnostics; return false; }
    bindings.clear();
    for (const shaders::Binding& b : res.bindings) bindings.push_back(ShaderBinding{b.name, kind_of(b.kind), b.set, b.slot, b.size, b.writable, b.texture});
    ShaderDesc sd;
    sd.stage = stage;
    sd.code = res.code;
    sd.entry = entry;
    sd.bindings = bindings;
    sd.code_hash = res.key;
    sd.name = "ui-canvas";
    object = dev.create_shader(sd);
    if (object == nullptr) { error = "ui canvas: create_shader failed"; return false; }
    return true;
}

PipelineHandle make_canvas_pipeline(Device& dev, const ShaderObject* vs, const ShaderObject* fs, Format target_format) {
    static const VertexAttribute attrs[] = {
        {0, VertexFormat::Float2, 0, 0, "POSITION", 0}, {1, VertexFormat::Float2, 8, 0, "TEXCOORD", 0}, {2, VertexFormat::UByte4Norm, 16, 0, "COLOR", 0},
        {3, VertexFormat::Float4, 20, 0, "TEXCOORD", 1}, {4, VertexFormat::UInt, 36, 0, "TEXCOORD", 2}, {5, VertexFormat::Float4, 40, 0, "TEXCOORD", 3},
        {6, VertexFormat::Float4, 56, 0, "TEXCOORD", 4}};
    static const VertexBufferLayout layouts[] = {{sizeof(CanvasVertex), false}};
    GraphicsPipelineDesc pd;
    pd.vertex = vs;
    pd.fragment = fs;
    pd.attributes = attrs;
    pd.vertex_buffers = layouts;
    pd.raster.cull = CullMode::None;
    pd.color_formats[0] = CanvasRenderer::stores_linear(target_format) ? Format::RGBA16Float : target_format;
    pd.blend[0].enabled = true;
    pd.blend[0].src_color = BlendFactor::One; pd.blend[0].dst_color = BlendFactor::OneMinusSrcAlpha;
    pd.blend[0].src_alpha = BlendFactor::One; pd.blend[0].dst_alpha = BlendFactor::OneMinusSrcAlpha;
    pd.name = "ui-canvas";
    return dev.create_graphics_pipeline(pd);
}

GraphicsPipelineDesc resolve_desc(const ShaderObject* full_vs, const ShaderObject* resolve_fs, Format target_format) {
    GraphicsPipelineDesc pd;
    pd.vertex = full_vs;
    pd.fragment = resolve_fs;
    pd.raster.cull = CullMode::None;
    pd.color_formats[0] = target_format;
    pd.name = "ui-canvas-resolve";
    return pd;
}
}  // namespace

void CanvasRenderer::census_pipelines(Device& device) {
    if (device.capabilities().backend == Backend::Null) return;
    precompile_canvas_shaders(device, true);
    std::string err;
    Compiled compiled;
    std::unique_ptr<ShaderObject> vs, fs, full_vs, resolve_fs;
    std::vector<ShaderBinding> b0, b1, b2, b3;
    if (build_shader(device, "vsMain", ShaderStage::Vertex, vs, b0, compiled, err) && build_shader(device, "fsMain", ShaderStage::Fragment, fs, b1, compiled, err)) {
        for (const Format fmt : {Format::RGBA8Unorm, Format::BGRA8Unorm, Format::RGBA16Float}) {
            const PipelineHandle p = make_canvas_pipeline(device, vs.get(), fs.get(), fmt);
            if (p.valid()) device.destroy(p);
        }
    }
    if (build_shader(device, "vsFull", ShaderStage::Vertex, full_vs, b2, compiled, err) && build_shader(device, "fsResolve", ShaderStage::Fragment, resolve_fs, b3, compiled, err)) {
        for (const Format fmt : {Format::RGBA8Srgb, Format::BGRA8Srgb, Format::RGBA16Float}) {
            const PipelineHandle p = device.create_graphics_pipeline(resolve_desc(full_vs.get(), resolve_fs.get(), fmt));
            if (p.valid()) device.destroy(p);
        }
    }
}

CanvasRenderer::CanvasRenderer(Device& device, Format target_format) : dev_(device), format_(target_format), images_(std::make_shared<DeviceTextures>(device)) { (void)build(); }

CanvasRenderer::~CanvasRenderer() {
    for (auto& [k, g] : gradient_ramps_) dev_.destroy(g.texture);
    if (white_.valid()) dev_.destroy(white_);
    if (clear_.valid()) dev_.destroy(clear_);
    if (error_texture_.valid()) dev_.destroy(error_texture_);
    for (auto& [key, p] : pool_) dev_.destroy(p.texture);
    if (resolve_.valid()) dev_.destroy(resolve_);
    for (auto& [format, pipe] : target_resolves_) pipe.release();
    if (sampler_.valid()) dev_.destroy(sampler_);
    if (pipeline_.valid()) dev_.destroy(pipeline_);
    for (BufferHandle& b : streams_) if (b.valid()) dev_.destroy(b);
}

bool CanvasRenderer::build() {
    precompile_canvas_shaders(dev_, stores_linear(format_));
    if (!build_shader(dev_, "vsMain", ShaderStage::Vertex, vs_, vs_bindings_, compiled_, error_)) return false;
    if (!build_shader(dev_, "fsMain", ShaderStage::Fragment, fs_, fs_bindings_, compiled_, error_)) return false;
    pipeline_ = make_canvas_pipeline(dev_, vs_.get(), fs_.get(), format_);
    if (!pipeline_.valid()) { error_ = "ui canvas: create_graphics_pipeline failed"; return false; }
    SamplerDesc sd;
    sd.min = sd.mag = sd.mip = Filter::Linear;
    sd.u = sd.v = AddressMode::ClampToEdge;
    sampler_ = dev_.create_sampler(sd);
    const std::uint8_t white[4] = {255, 255, 255, 255};
    TextureDesc td;
    td.width = td.height = 1;
    td.usage = TextureUsage::Sampled | TextureUsage::Bindless | TextureUsage::CopyDest;
    td.name = "ui-white";
    td.upload_state = ResourceState::ShaderRead;  // sampled with no transition
    white_ = dev_.create_texture(td, white);
    const std::uint8_t nothing[4] = {0, 0, 0, 0};
    td.name = "ui-clear";
    clear_ = dev_.create_texture(td, nothing);
    const std::uint8_t magenta[4] = {255, 0, 255, 255};
    td.name = "ui-error";
    error_texture_ = dev_.create_texture(td, magenta);
    stream_size_ = 64u << 10;
    for (std::uint32_t i = 0; i < kFrames; ++i) { BufferDesc bd; bd.size = stream_size_; bd.usage = BufferUsage::Vertex | BufferUsage::Index; bd.memory = MemoryKind::Upload; bd.name = "ui-stream"; streams_[i] = dev_.create_buffer(bd); stream_sizes_[i] = stream_size_; }
    return !stores_linear(format_) || build_resolve();
}

bool CanvasRenderer::build_resolve() {
    if (!build_shader(dev_, "vsFull", ShaderStage::Vertex, full_vs_, full_vs_bindings_, compiled_, error_)) return false;
    if (!build_shader(dev_, "fsResolve", ShaderStage::Fragment, resolve_fs_, resolve_fs_bindings_, compiled_, error_)) return false;
    resolve_ = dev_.create_graphics_pipeline(resolve_desc(full_vs_.get(), resolve_fs_.get(), format_));
    if (!resolve_.valid()) { error_ = "ui canvas: the resolve pipeline failed"; return false; }
    return true;
}

bool CanvasRenderer::stores_linear(Format format) noexcept {
    switch (format) {
        case Format::RGBA8Srgb: case Format::BGRA8Srgb: case Format::BC1Srgb: case Format::BC3Srgb: case Format::BC7Srgb:
        case Format::R16Float: case Format::RG16Float: case Format::RGBA16Float: case Format::R32Float: case Format::RG32Float: case Format::RGBA32Float:
        case Format::RG11B10Float: case Format::BC6HFloat: return true;
        default: return false;
    }
}

void CanvasRenderer::begin_frame() {
    frame_ = (frame_ + 1) % kFrames;
    cursor_[frame_] = 0;
    ++frames_;
    // a size no panel drew at for a while goes; its release waits for the frames in flight
    for (auto it = pool_.begin(); it != pool_.end();) {
        if (it->second.used + kFrames < frames_) { dev_.destroy(it->second.texture); it = pool_.erase(it); } else ++it;
    }
    const std::uint64_t ramp_ttl = gradient_ramps_.size() > 256 ? kFrames : (kFrames + 60);
    for (auto it = gradient_ramps_.begin(); it != gradient_ramps_.end();) {
        if (it->second.used + ramp_ttl < frames_) { dev_.destroy(it->second.texture); it = gradient_ramps_.erase(it); } else ++it;
    }
}

CanvasRenderer::Pooled* CanvasRenderer::pooled(std::uint32_t width, std::uint32_t height, Format format, bool behind) {
    const std::array<std::uint32_t, 4> key{width, height, static_cast<std::uint32_t>(format), behind ? 1u : 0u};
    Pooled& p = pool_[key];
    p.used = frames_;
    if (p.texture.valid()) return &p;
    TextureDesc td;
    td.width = width; td.height = height;
    td.format = format;
    td.usage = (behind ? TextureUsage::CopyDest : TextureUsage::RenderTarget) | TextureUsage::Sampled | TextureUsage::Bindless;
    td.name = behind ? "ui-linear-behind" : "ui-linear-scratch";
    td.premultiplied = true;
    p.texture = dev_.create_texture(td);
    p.state = ResourceState::Common;
    if (p.texture.valid()) return &p;
    pool_.erase(key);
    return nullptr;
}

PipelineHandle CanvasRenderer::resolve_pipeline(Format format) {
    if (format == format_) return resolve_;
    auto& pipeline = target_resolves_[format];
    if (!pipeline.described()) pipeline.describe(dev_, resolve_desc(full_vs_.get(), resolve_fs_.get(), format));
    return pipeline.ready_off_frame() ? pipeline.get() : PipelineHandle{};
}

void CanvasRenderer::resolve_linear(CommandList& cl, PipelineHandle resolve, TextureHandle scratch, TextureHandle behind, Color clear) const {
    const auto desc = dev_.texture_desc(scratch);
    cl.set_pipeline(resolve);
    cl.set_viewport(Viewport{0, 0, static_cast<float>(desc.width), static_cast<float>(desc.height), 0, 1});
    cl.set_scissor(rhi::Rect{0, 0, desc.width, desc.height});
    Push push{};
    push.texture = dev_.bindless_index(scratch);
    push.behind = behind.valid() ? dev_.bindless_index(behind) : push.texture;
    push.has_behind = behind.valid() ? 1u : 0u;
    push.c0_rect[0] = clear.r; push.c0_rect[1] = clear.g; push.c0_rect[2] = clear.b; push.c0_rect[3] = clear.a;
    cl.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&push), sizeof push));
    cl.draw(3, 1, 0, 0);
}

bool CanvasRenderer::render_linear(const DrawList& list, CommandList& cl, TextureHandle target, ResourceState state, std::uint32_t layout_width, std::uint32_t layout_height, const Color* clear) {
    if (!valid() || !stores_linear(format_) || !target.valid()) return false;
    const TextureDesc desc = dev_.texture_desc(target);
    if (desc.width == 0 || desc.height == 0) return false;
    const auto resolve = resolve_pipeline(desc.format);
    if (!resolve.valid()) return false;
    Pooled* scratch = pooled(desc.width, desc.height, Format::RGBA16Float, false);
    Pooled* behind = clear == nullptr ? pooled(desc.width, desc.height, desc.format, true) : nullptr;  // a copy only to draw over what the target holds
    if (scratch == nullptr || (clear == nullptr && behind == nullptr)) return false;
    (void)images_->record(cl, rhi::FrameUploads::Mode::Bounded);
    const TextureBarrier to_draw[] = {{scratch->texture, scratch->state, ResourceState::RenderTarget}};
    cl.barrier(to_draw, {});
    RenderPassDesc rp;
    rp.name = "ui-linear-panel";
    rp.color_count = 1;
    rp.colors[0].texture = scratch->texture;
    rp.colors[0].load = LoadOp::Clear;
    rp.colors[0].clear[0] = rp.colors[0].clear[1] = rp.colors[0].clear[2] = rp.colors[0].clear[3] = 0;
    cl.begin_render_pass(rp);
    render(list, cl, layout_width, layout_height, desc.width, desc.height);
    cl.end_render_pass();
    TextureBarrier to_resolve[3] = {{scratch->texture, ResourceState::RenderTarget, ResourceState::ShaderRead}};
    std::size_t resolves = 1;
    if (behind != nullptr) {
        const TextureBarrier to_copy[] = {{target, state, ResourceState::CopySource}, {behind->texture, behind->state, ResourceState::CopyDest}};
        cl.barrier(to_copy, {});
        cl.copy_texture(target, TextureRegion{}, behind->texture, TextureRegion{});
        to_resolve[resolves++] = {behind->texture, ResourceState::CopyDest, ResourceState::ShaderRead};
        to_resolve[resolves++] = {target, ResourceState::CopySource, ResourceState::RenderTarget};
        behind->state = ResourceState::ShaderRead;
    } else {
        to_resolve[resolves++] = {target, state, ResourceState::RenderTarget};
    }
    cl.barrier(std::span<const TextureBarrier>(to_resolve, resolves), {});
    scratch->state = ResourceState::ShaderRead;
    RenderPassDesc out;
    out.name = "ui-linear-resolve";
    out.color_count = 1;
    out.colors[0].texture = target;
    out.colors[0].load = LoadOp::DontCare;  // the resolve writes every pixel
    // the panel and the copy are read through the table: a texture slots device binds only what the pass declares
    const TextureHandle resolved[] = {scratch->texture, behind != nullptr ? behind->texture : scratch->texture};
    cl.use_resources(std::span<const TextureHandle>(resolved, behind != nullptr ? 2u : 1u), {});
    cl.begin_render_pass(out);
    resolve_linear(cl, resolve, scratch->texture, behind ? behind->texture : TextureHandle{}, clear ? *clear : Color{});
    cl.end_render_pass();
    const TextureBarrier back[] = {{target, ResourceState::RenderTarget, state}};
    cl.barrier(back, {});
    return true;
}

TextureHandle CanvasRenderer::unknown_texture(std::uint64_t key) {
    if (warned_keys_.insert(key).second) {
        char line[128];
        std::snprintf(line, sizeof line, "canvas: no texture under the key %016llx, drawn as the error texture", static_cast<unsigned long long>(key));
        core::emit(core::Severity::Warning, "ui", line);
    }
    return error_texture_;
}

void CanvasRenderer::register_fonts(FontSet& fonts) {
    if (std::find(font_sets_.begin(), font_sets_.end(), &fonts) == font_sets_.end()) font_sets_.push_back(&fonts);
    sync_fonts();
}

void CanvasRenderer::sync_fonts() {
    for (FontSet* set : font_sets_) {
        images_->take_atlases(*set);
        images_->sync_glyphs(*set);  // the pages live in the device's UI textures, one texture a page for every canvas
    }
}

void CanvasRenderer::register_image(std::uint64_t key, std::uint32_t width, std::uint32_t height, std::span<const std::uint8_t> rgba) {
    if (key == 0 || images_->has_image(key) || width == 0 || height == 0 || rgba.size() < static_cast<std::size_t>(width) * height * 4) return;
    images_->set_image(key, width, height, std::vector<std::uint8_t>(rgba.begin(), rgba.end()));
}

void CanvasRenderer::update_image(std::uint64_t key, std::uint32_t width, std::uint32_t height, std::span<const std::uint8_t> rgba) {
    if (key == 0 || width == 0 || height == 0 || rgba.size() < static_cast<std::size_t>(width) * height * 4) return;
    images_->set_image(key, width, height, std::vector<std::uint8_t>(rgba.begin(), rgba.end()));
}

void CanvasRenderer::set_external_image(std::uint64_t key, TextureHandle texture) {
    // the alias stays the texture's: shader globals and other canvases read the same one, and the texture's release frees it
    if (const auto it = external_aliases_.find(key); it != external_aliases_.end() && it->second.first != texture) external_aliases_.erase(it);
    if (texture.valid()) externals_[key] = texture; else externals_.erase(key);
}

// The index a draw reads an external texture under: on texture slots a declared texture of a pool window is read through a global alias.
std::uint32_t CanvasRenderer::external_index(std::uint64_t key, TextureHandle texture) {
    const std::uint32_t index = dev_.bindless_index(texture);
    const rhi::Capabilities& caps = dev_.capabilities();
    if (caps.binding != rhi::BindingModel::TextureSlots || index == rhi::kInvalidBindless || index < caps.bindless_global) return index;
    if (const auto it = external_aliases_.find(key); it != external_aliases_.end() && it->second.first == texture) return it->second.second;
    const std::uint32_t alias = dev_.bindless_alias(index, rhi::kBindlessGlobalWindow);
    if (alias == rhi::kInvalidBindless) return index;
    external_aliases_[key] = {texture, alias};
    dev_.set_table_sampler(alias, sampler_);
    return alias;
}

// The frame slot holds `bytes` more (the vertices and the indices of one list): a larger buffer replaces it before the first write, so a handle returned for this list stays alive.
bool CanvasRenderer::reserve(std::uint64_t bytes) {
    const std::uint64_t aligned = (cursor_[frame_] + 255) & ~std::uint64_t{255};
    if (aligned + bytes <= stream_sizes_[frame_]) return true;
    std::uint64_t size = stream_sizes_[frame_] * 2;
    while (size < bytes) size *= 2;
    BufferDesc bd;
    bd.size = size;
    bd.usage = BufferUsage::Vertex | BufferUsage::Index;
    bd.memory = MemoryKind::Upload;
    bd.name = "ui-stream";
    const BufferHandle grown = dev_.create_buffer(bd);
    if (!grown.valid()) return false;
    dev_.destroy(streams_[frame_]);  // the draws already recorded keep it until the GPU is done
    streams_[frame_] = grown;
    stream_sizes_[frame_] = size;
    cursor_[frame_] = 0;
    return true;
}

BufferHandle CanvasRenderer::stream(std::span<const std::uint8_t> bytes, std::uint64_t& offset) {
    const std::uint64_t aligned = (cursor_[frame_] + 255) & ~std::uint64_t{255};
    void* p = aligned + bytes.size() <= stream_sizes_[frame_] ? dev_.map(streams_[frame_]) : nullptr;
    if (p == nullptr) { offset = 0; return {}; }
    std::memcpy(static_cast<std::uint8_t*>(p) + aligned, bytes.data(), bytes.size());
    dev_.unmap(streams_[frame_]);
    cursor_[frame_] = aligned + bytes.size();
    offset = aligned;
    return streams_[frame_];
}

void CanvasRenderer::render(const DrawList& list, CommandList& cl, std::uint32_t width, std::uint32_t height, std::uint32_t target_width, std::uint32_t target_height) {
    draws_ = 0;
    // a target without a size (a window before its surface) draws nothing: a viewport is wider and higher than 0
    if (!pipeline_.valid() || list.indices().empty() || target_width == 0 || target_height == 0) return;
    std::uint64_t voff = 0, ioff = 0;
    if (!reserve(list.vertices().size() * sizeof(CanvasVertex) + list.indices().size() * 4 + 512)) return;
    const BufferHandle vb = stream(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(list.vertices().data()), list.vertices().size() * sizeof(CanvasVertex)), voff);
    const BufferHandle ib = stream(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(list.indices().data()), list.indices().size() * 4), ioff);
    if (!vb.valid() || !ib.valid()) return;
    // textures used this frame become shader-readable once (they were created in the copy-dest state)
    cl.set_pipeline(pipeline_);
    cl.set_viewport(Viewport{0, 0, static_cast<float>(target_width), static_cast<float>(target_height), 0, 1});
    const float sx = width != 0 ? static_cast<float>(target_width) / static_cast<float>(width) : 1.0f;
    const float sy = height != 0 ? static_cast<float>(target_height) / static_cast<float>(height) : 1.0f;
    cl.set_vertex_buffer(0, vb, voff);
    cl.set_index_buffer(ib, IndexType::UInt32, ioff);
    const std::uint32_t sampler_index = dev_.bindless_index(sampler_);
    for (const GradientRamp& ramp : list.gradient_ramps()) {
        if (auto it = gradient_ramps_.find(ramp.key); it != gradient_ramps_.end()) {
            it->second.used = frames_;
            continue;
        }
        TextureDesc td;
        td.width = 256; td.height = 1;
        td.format = Format::RGBA8Unorm;
        td.usage = TextureUsage::Sampled | TextureUsage::Bindless | TextureUsage::CopyDest;
        td.name = "ui-gradient-ramp";
        td.upload_state = ResourceState::ShaderRead;
        const TextureHandle th = dev_.create_texture(td, ramp.rgba);
        if (th.valid()) gradient_ramps_.emplace(ramp.key, Pooled{th, ResourceState::ShaderRead, frames_});
    }
    // every texture read through the bindless table, declared to the pass: what writes it may lie in an earlier submit (a settle, a view's picture)
    used_.clear();
    for (const DrawBatch& b : list.batches()) {
        if (b.texture == 0) continue;
        TextureHandle t = images_->image(b.texture);
        if (!t.valid()) t = images_->glyph_page(b.texture);
        if (!t.valid() && !images_->pending(b.texture)) {
            if (const auto it = gradient_ramps_.find(b.texture); it != gradient_ramps_.end()) t = it->second.texture;
            else if (const auto ex = externals_.find(b.texture); ex != externals_.end() && dev_.alive(ex->second)) t = ex->second;
        }
        if (t.valid() && std::find(used_.begin(), used_.end(), t) == used_.end()) used_.push_back(t);
    }
    if (!used_.empty()) cl.use_resources(used_, {});
    for (const DrawBatch& b : list.batches()) {
        if (b.index_count == 0) continue;
        rhi::Rect sc{b.scissor.x, b.scissor.y, b.scissor.width, b.scissor.height};
        if (sc.width == 0xFFFFFFFFu) { sc = rhi::Rect{0, 0, target_width, target_height}; }
        else {
            // the layout's scissor in target pixels, rounded outwards
            const auto x0 = jage::core::saturate_cast<std::int32_t>(std::floor(static_cast<float>(std::max<std::int32_t>(0, sc.x)) * sx));
            const auto y0 = jage::core::saturate_cast<std::int32_t>(std::floor(static_cast<float>(std::max<std::int32_t>(0, sc.y)) * sy));
            const auto x1 = jage::core::saturate_cast<std::int32_t>(std::ceil(static_cast<float>(b.scissor.x + static_cast<std::int32_t>(b.scissor.width)) * sx));
            const auto y1 = jage::core::saturate_cast<std::int32_t>(std::ceil(static_cast<float>(b.scissor.y + static_cast<std::int32_t>(b.scissor.height)) * sy));
            sc.x = x0;
            sc.y = y0;
            sc.width = x1 > x0 ? std::min<std::uint32_t>(static_cast<std::uint32_t>(x1 - x0), target_width - static_cast<std::uint32_t>(std::min<std::int32_t>(x0, static_cast<std::int32_t>(target_width)))) : 0;
            sc.height = y1 > y0 ? std::min<std::uint32_t>(static_cast<std::uint32_t>(y1 - y0), target_height - static_cast<std::uint32_t>(std::min<std::int32_t>(y0, static_cast<std::int32_t>(target_height)))) : 0;
        }
        if (sc.width == 0 || sc.height == 0) continue;
        cl.set_scissor(sc);
        TextureHandle tex = white_;
        std::uint32_t flags = 0, external = rhi::kInvalidBindless;
        if (b.texture != 0) {
            if (const TextureHandle image = images_->image(b.texture); image.valid()) tex = image;
            else if (images_->pending(b.texture)) { ++skipped_images_; if (!b.untextured) continue; tex = clear_; }
            else if (const TextureHandle page = images_->glyph_page(b.texture); page.valid()) tex = page;
            else if (const auto gi = gradient_ramps_.find(b.texture); gi != gradient_ramps_.end()) { gi->second.used = frames_; tex = gi->second.texture; }
            else if (const auto ex = externals_.find(b.texture); ex != externals_.end() && !ex->second.valid()) { ++skipped_images_; if (!b.untextured) continue; tex = clear_; }
            else if (ex != externals_.end() && dev_.alive(ex->second)) {
                tex = ex->second;
                external = external_index(b.texture, tex);
                const TextureDesc d = dev_.texture_desc(tex);
                const bool painted = d.premultiplied && (d.format == Format::R8Unorm || d.format == Format::RG8Unorm || d.format == Format::R16Unorm);
                flags = (stores_linear(d.format) || painted ? 1u : 0u) | (d.premultiplied ? 2u : 0u);
            }
            else tex = unknown_texture(b.texture);
        }
        Push push{};
        push.viewport[0] = static_cast<float>(width);
        push.viewport[1] = static_cast<float>(height);
        push.texture = external != rhi::kInvalidBindless ? external : dev_.bindless_index(tex);
        push.sampler = sampler_index;
        push.flags = flags;
        push.clip_count = b.rounded_clip_count;
        if (b.rounded_clip_count >= 1) {
            const RoundedClip& rc = b.rounded_clips[0];
            push.c0_rect[0] = rc.cx; push.c0_rect[1] = rc.cy; push.c0_rect[2] = rc.hw; push.c0_rect[3] = rc.hh;
            for (int k = 0; k < 4; ++k) { push.c0_rx[k] = rc.rx[k]; push.c0_ry[k] = rc.ry[k]; }
        }
        if (b.rounded_clip_count >= 2) {
            const RoundedClip& rc = b.rounded_clips[1];
            push.c1_rect[0] = rc.cx; push.c1_rect[1] = rc.cy; push.c1_rect[2] = rc.hw; push.c1_rect[3] = rc.hh;
            for (int k = 0; k < 4; ++k) { push.c1_rx[k] = rc.rx[k]; push.c1_ry[k] = rc.ry[k]; }
        }
        cl.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&push), sizeof push));
        cl.draw_indexed(b.index_count, 1, b.first_index, 0, 0);
        ++draws_;
    }
}

std::uint32_t layout_extent(std::uint32_t pixels, float scale) noexcept {
    if (!(scale > 0) || scale == 1) return pixels;
    return std::max<std::uint32_t>(1, static_cast<std::uint32_t>(jage::core::saturate_cast<long>(std::round(static_cast<double>(pixels) / static_cast<double>(scale)))));
}

bool render_document_to_image(Device& dev, Document& doc, Painter& painter, std::uint32_t width, std::uint32_t height, std::vector<std::uint8_t>& out, std::string& error, const Color& clear, const UploadHook& upload, float scale, std::shared_ptr<DeviceTextures> textures) {
    rhi::wait_for_pause(dev);
    if (const auto lost = dev.lost_reason(); !lost.empty()) { error = lost; return false; }
    const PictureScope picture;  // its text whole on any clock: settled before the paint, drawn by it
    CanvasRenderer renderer(dev);
    if (!renderer.valid()) { error = renderer.error(); return false; }
    if (textures && &textures->device() == &dev) renderer.share_textures(std::move(textures));
    renderer.register_fonts(painter.fonts());
    doc.set_measure(painter.measure());
    const std::uint32_t lw = layout_extent(width, scale), lh = layout_extent(height, scale);
    doc.set_size(static_cast<float>(lw), static_cast<float>(lh));
    (void)doc.update();
    painter.fonts().settle();  // a picture is a fixed clock's frame: the glyphs its layout missed are placed before the paint
    DrawList list;
    painter.paint(doc, list);
    renderer.sync_fonts();
    if (upload) upload(renderer);
    renderer.textures().settle();  // an offscreen picture has its images and glyphs: a settle records every one
    TextureDesc td;
    td.width = width; td.height = height;
    td.usage = TextureUsage::RenderTarget | TextureUsage::CopySource;
    td.name = "ui-offscreen";
    const TextureHandle color = dev.create_texture(td);
    BufferDesc rb;
    const std::uint32_t row = width * 4, pitch = texture_copy_pitch(row);
    rb.size = static_cast<std::uint64_t>(pitch) * height;
    rb.memory = MemoryKind::Readback;
    rb.usage = BufferUsage::CopyDest;
    rb.name = "ui-readback";
    const BufferHandle readback = dev.create_buffer(rb);
    dev.begin_frame();
    renderer.begin_frame();
    CommandList* cl = dev.create_command_list(QueueType::Graphics, "ui-render");
    cl->begin();
    const TextureBarrier to_rt[] = {{color, ResourceState::Common, ResourceState::RenderTarget}};
    cl->barrier(to_rt, {});
    RenderPassDesc rp;
    rp.name = "ui";
    rp.color_count = 1;
    rp.colors[0].texture = color;
    rp.colors[0].clear[0] = clear.r; rp.colors[0].clear[1] = clear.g; rp.colors[0].clear[2] = clear.b; rp.colors[0].clear[3] = clear.a;
    cl->begin_render_pass(rp);
    renderer.render(list, *cl, lw, lh, width, height);
    cl->end_render_pass();
    const TextureBarrier to_copy[] = {{color, ResourceState::RenderTarget, ResourceState::CopySource}};
    cl->barrier(to_copy, {});
    TextureRegion all;
    cl->copy_texture_to_buffer(color, all, readback, 0, pitch);
    cl->end();
    CommandList* lists[] = {cl};
    const std::uint64_t fence = dev.submit(QueueType::Graphics, lists);
    dev.wait(QueueType::Graphics, fence);
    out.resize(static_cast<std::size_t>(width) * height * 4);
    const void* p = dev.map(readback);
    if (p != nullptr) for (std::uint32_t y = 0; y < height; ++y) std::memcpy(out.data() + static_cast<std::size_t>(y) * row, static_cast<const std::uint8_t*>(p) + static_cast<std::size_t>(y) * pitch, row);
    dev.unmap(readback);
    dev.end_frame();
    dev.destroy_command_list(cl);
    dev.destroy(color);
    dev.destroy(readback);
    dev.wait_idle();
    return true;
}

}  // namespace jage::ui
