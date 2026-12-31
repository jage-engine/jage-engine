// source: own, manual 15 "Traced reflections"
#include "lit_history.hpp"

#include <algorithm>
#include <cstring>
#include <utility>

#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"

namespace jage::renderer {
namespace r = rhi;
namespace rg = rendergraph;

bool KeptTexture::create(r::Device& device, std::uint32_t w, std::uint32_t h, r::Format format, std::string_view name) {
    destroy(device);
    r::TextureDesc d;
    d.width = width = w;
    d.height = height = h;
    d.format = format;
    d.usage = r::TextureUsage::Sampled | r::TextureUsage::Bindless | r::TextureUsage::Storage;
    d.name = name;
    handle = device.create_texture(d);
    return handle.valid();
}

void KeptTexture::destroy(r::Device& device) noexcept {
    if (handle.valid()) device.destroy(handle);
    *this = {};
}

rg::TextureId KeptTexture::import(rg::Graph& graph, std::string_view name) {
    const rg::TextureId id = graph.import_texture(handle, state, name);
    graph.export_resource(id, r::ResourceState::ShaderRead);
    state = r::ResourceState::ShaderRead;
    return id;
}

bool ScreenKernel::build(r::Device& device, std::string_view file, std::string_view entry, std::string& error) {
    if (!build_shader(device, file, entry, r::ShaderStage::Compute, shader, error)) return false;
    r::ComputePipelineDesc cd;
    cd.compute = shader.object.get();
    cd.name = entry;
    pipeline = device.create_compute_pipeline(cd);
    if (!pipeline.valid()) error = "the pipeline of " + std::string(entry) + " was refused";
    return pipeline.valid();
}
void ScreenKernel::constants(rg::PassContext& ctx, std::string_view name, r::BufferHandle buffer) const {
    if (const std::uint32_t slot = shader.slot(name); slot != r::kNoParameterSlot) ctx.list.set_parameter_buffer(r::BindingKind::ConstantBuffer, slot, buffer, 0);
}
void ScreenKernel::constants(rg::PassContext& ctx, std::string_view name, rg::BufferId buffer) const { constants(ctx, name, ctx.buffer(buffer)); }
void ScreenKernel::storage(rg::PassContext& ctx, std::string_view name, r::BufferHandle buffer) const {
    if (const std::uint32_t slot = shader.slot(name); slot != r::kNoParameterSlot) ctx.list.set_parameter_buffer(r::BindingKind::StorageBuffer, slot, buffer, 0);
}
void ScreenKernel::read(rg::PassContext& ctx, std::string_view name, rg::TextureId texture) const {
    if (const std::uint32_t slot = shader.slot(name); slot != r::kNoParameterSlot) ctx.list.set_parameter_texture(r::BindingKind::Texture, slot, ctx.texture(texture), {});
}
void ScreenKernel::write(rg::PassContext& ctx, std::string_view name, rg::TextureId texture) const {
    if (const std::uint32_t slot = shader.slot(name); slot != r::kNoParameterSlot) ctx.list.set_parameter_texture(r::BindingKind::StorageTexture, slot, ctx.texture(texture), {});
}

std::uint64_t LitCamera::bytes() const noexcept {
    std::uint64_t n = 0;
    for (const auto* set : {&lit, &before}) for (const KeptTexture& t : *set) n += 8ull * t.width * t.height;
    return n;
}

LitHistory::~LitHistory() {
    build_.wait();
    clear();
    for (ScreenKernel* k : {&capture_, &reduce_}) if (k->pipeline.valid()) device_.destroy(k->pipeline);
}

bool LitHistory::ready() {
    if (!build_.ready(device_, [this] {
            if (capture_.build(device_, "lit_history.slang", "csCapture", error_)) (void)reduce_.build(device_, "lit_history.slang", "csReduce", error_);
        })) return false;
    if (reduce_.pipeline.valid()) return true;
    if (!reported_) core::emit(core::Severity::Warning, "renderer", "lit history: " + error_);
    reported_ = true;
    return false;
}

void LitHistory::begin_frame(bool wanted) {
    ++frame_;
    std::erase_if(cameras_, [&](auto& item) {
        if (wanted && frame_ - item.second.used < kKeptFrames) return false;
        item.second.free(device_);
        return true;
    });
}

void LitHistory::cut() noexcept {
    for (auto& [id, c] : cameras_) c.phase = 0;
}
void LitHistory::clear() {
    for (auto& [id, c] : cameras_) c.free(device_);
    cameras_.clear();
}

LitCamera* LitHistory::open(const ExtractedCamera& camera, std::uint64_t world, std::uint32_t width, std::uint32_t height, std::uint32_t divider, bool cut, bool reference) {
    LitCamera& c = cameras_[camera.entity];
    const std::uint32_t mips = divider == 1 ? 4u : 3u;
    for (KeptTexture& t : c.before) t.destroy(device_);
    if (c.width != width || c.height != height || c.divider != divider) {
        c.before = std::exchange(c.lit, {});
        c.before_size[0] = c.width; c.before_size[1] = c.height; c.before_size[2] = c.divider; c.before_size[3] = c.mips;
        for (std::uint32_t i = 0, d = divider; i < mips; ++i, d *= 2)
            if (!c.lit[i].create(device_, (width + d - 1) / d, (height + d - 1) / d, r::Format::RGBA16Float, "lit-history")) {
                c.free(device_);
                cameras_.erase(camera.entity);
                return nullptr;
            }
        c.width = width; c.height = height; c.divider = divider; c.mips = mips;
    }
    if (!reference && (cut || c.world != world || c.used + 1u != frame_ || c.epoch != camera.camera.history_epoch)) c.phase = 0;
    c.used = frame_;
    c.world = world;
    c.epoch = camera.camera.history_epoch;
    return &c;
}

// the previous view moved to this render origin
ScreenFrameBlock LitHistory::block(const LitCamera& c, const ScreenView& v, const DepthPyramidLayout& pyramid) const {
    ScreenFrameBlock b{};
    const auto put = [](float (&out)[4], float x, float y, float z, float w) { out[0] = x; out[1] = y; out[2] = z; out[3] = w; };
    const auto projection = [&](float (&out)[4], const Mat4& p) {
        const int col = v.orthographic ? 3 : 2;
        put(out, p.at(0, 0), p.at(1, 1), p.at(0, col), p.at(1, col));
    };
    const LitCamera& last = c;
    const bool seen = c.phase != 0;
    b.size[0] = c.width; b.size[1] = c.height; b.size[2] = v.width; b.size[3] = v.height;
    b.grid[0] = v.divider; b.grid[1] = c.phase; b.grid[2] = v.blue_noise;
    b.grid[3] = (seen ? kScreenLit | (v.temporal && !c.resized() ? kScreenHistory : 0u) : 0u) | (v.orthographic ? kScreenOrthographic : 0u);
    const bool other = c.resized();
    const std::array<KeptTexture, 4>& lit = other ? c.before : c.lit;
    for (std::uint32_t i = 0; i < 4; ++i) b.lit[i] = lit[i].width != 0 ? device_.bindless_index(lit[i].handle) : 0xFFFFFFFFu;
    b.lit_shape[0] = other ? c.before_size[2] : c.divider; b.lit_shape[1] = other ? c.before_size[3] : c.mips;
    b.lit_shape[2] = other ? c.before_size[0] : c.width; b.lit_shape[3] = other ? c.before_size[1] : c.height;
    put(b.eye, v.camera.at(0, 3), v.camera.at(1, 3), v.camera.at(2, 3), v.far_plane);
    put(b.forward, -v.camera.at(0, 2), -v.camera.at(1, 2), -v.camera.at(2, 2), v.near_plane);
    projection(b.projection, v.raster);
    put(b.anchor, v.anchor[0], v.anchor[1], v.anchor[2], v.exposure);
    const float dx = v.origin.x - last.origin.x, dy = v.origin.y - last.origin.y, dz = v.origin.z - last.origin.z;
    b.world = v.camera;
    b.view_projection = v.view_projection;
    b.previous_world = seen ? last.camera : v.camera;
    b.previous = seen ? last.view_projection : v.view_projection;
    if (seen) {
        b.previous_world.at(0, 3) -= dx; b.previous_world.at(1, 3) -= dy; b.previous_world.at(2, 3) -= dz;
        for (int i = 0; i < 4; ++i) b.previous.at(i, 3) += b.previous.at(i, 0) * dx + b.previous.at(i, 1) * dy + b.previous.at(i, 2) * dz;
    }
    put(b.previous_eye, b.previous_world.at(0, 3), b.previous_world.at(1, 3), b.previous_world.at(2, 3), seen ? last.far_plane : v.far_plane);
    put(b.previous_forward, -b.previous_world.at(0, 2), -b.previous_world.at(1, 2), -b.previous_world.at(2, 2), seen ? last.exposure : v.exposure);
    projection(b.previous_projection, seen ? last.raster : v.raster);
    b.pyramid = depth_pyramid_info(pyramid);
    return b;
}

void LitHistory::capture(rg::Graph& graph, LitCamera& c, const ScreenView& v, rg::BufferId constants, r::BufferHandle camera, rg::TextureId color, rg::TextureId depth, rg::TextureId normals,
                         std::span<const rg::ResourceUse> fog) {
    JAGE_PROFILE_ZONE("renderer.lit_history", "renderer");
    constexpr std::string_view kNames[] = {"lit-history", "lit-history-1", "lit-history-2", "lit-history-3"};
    rg::TextureId source = color;
    std::uint32_t divider = c.divider;
    for (std::uint32_t i = 0; i < c.mips; ++i, divider *= 2) {
        KeptTexture& t = c.lit[i];
        const rg::TextureId out = t.import(graph, kNames[i]);
        rg::PassDesc p;
        p.name = kNames[i];
        p.reads = {rg::ResourceUse{source, rg::Access::ShaderRead}, rg::ResourceUse{constants, rg::Access::ShaderRead}};
        if (i == 0) {
            p.reads.push_back(rg::ResourceUse{depth, rg::Access::ShaderRead});
            p.reads.push_back(rg::ResourceUse{normals, rg::Access::ShaderRead});
            p.reads.insert(p.reads.end(), fog.begin(), fog.end());
        }
        p.writes = {rg::ResourceUse{out, rg::Access::ShaderWrite}};
        p.side_effects = true;  // the next frame reads it
        p.execute = [k = i == 0 ? &capture_ : &reduce_, i, source, out, constants, camera, depth, normals, w = t.width, h = t.height, divider](rg::PassContext& ctx) {
            ctx.list.set_pipeline(k->pipeline);
            k->constants(ctx, "gScreen", constants);
            k->constants(ctx, "gCamera", camera);
            k->read(ctx, "gSource", source);
            if (i == 0) {
                k->read(ctx, "gDepth", depth);
                k->read(ctx, "gNormals", normals);
            }
            k->write(ctx, "gOut", out);
            const std::uint32_t push[8] = {w, h, i, divider, 0, 0, 0, 0};
            ctx.list.push_constants({reinterpret_cast<const std::uint8_t*>(push), sizeof push});
            ScreenKernel::dispatch(ctx, w, h);
        };
        (void)graph.add_pass(std::move(p));
        source = out;
    }
    ++c.phase;
    c.raster = v.raster;
    c.view_projection = v.view_projection;
    c.camera = v.camera;
    c.origin = v.origin;
    c.exposure = v.exposure;
    c.far_plane = v.far_plane;
}

}  // namespace jage::renderer
