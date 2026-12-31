// source: own, manual 15 "Depth pyramid"

// The depth pyramid (manual 15, "Depth pyramid"): built once per view after the depth-normals prepass when a consumer asks for it.
#include "jage/renderer/depth_pyramid.hpp"

#include <algorithm>
#include <cstring>
#include <limits>

#include "jage/assets/image.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/renderer/renderer.hpp"
#include "shader_internal.hpp"

namespace jage::renderer {
namespace r = rhi;
namespace rg = rendergraph;

namespace {
std::uint32_t ceil_shift(std::uint32_t v, std::uint32_t s) noexcept { return (v + (1u << s) - 1u) >> s; }
constexpr std::string_view kPassNames[] = {"depth-pyramid-0", "depth-pyramid-1", "depth-pyramid-2", "depth-pyramid-3"};
constexpr std::string_view kTexPassNames[kMaxDepthPyramidLevels] = {
    "depth-pyramid-tex-0", "depth-pyramid-tex-1", "depth-pyramid-tex-2", "depth-pyramid-tex-3",
    "depth-pyramid-tex-4", "depth-pyramid-tex-5", "depth-pyramid-tex-6", "depth-pyramid-tex-7",
    "depth-pyramid-tex-8", "depth-pyramid-tex-9", "depth-pyramid-tex-10", "depth-pyramid-tex-11",
    "depth-pyramid-tex-12", "depth-pyramid-tex-13", "depth-pyramid-tex-14", "depth-pyramid-tex-15"};
std::uint32_t tile_floats(const DepthPyramidLevel& l) noexcept { return l.tiles_x * ((l.height + kDepthPyramidTile - 1) / kDepthPyramidTile) * kDepthPyramidTile * kDepthPyramidTile; }
struct PyramidFragPush { std::uint32_t source, src_mip, src_w, src_h, dst_w, dst_h, pad0, pad1; };
static_assert(sizeof(PyramidFragPush) == 32, "PyramidFragPush mirrors depth_pyramid_fragment.slang");
float half_to_float_pyr(std::uint16_t h) noexcept {
    const std::uint32_t sign = (h >> 15) & 1u, exp = (h >> 10) & 31u, mant = h & 1023u;
    float v;
    if (exp == 0) v = std::ldexp(static_cast<float>(mant), -24);
    else if (exp == 31) v = mant != 0 ? 0.0f : 1e30f;
    else v = std::ldexp(static_cast<float>(mant | 1024u), static_cast<int>(exp) - 25);
    return sign != 0 ? -v : v;
}
}  // namespace

DepthPyramidLayout depth_pyramid_layout(std::uint32_t width, std::uint32_t height) noexcept {
    DepthPyramidLayout out;
    if (width > kMaxDepthPyramidSize || height > kMaxDepthPyramidSize) return out;
    width = std::max(width, 1u); height = std::max(height, 1u);
    std::uint64_t at = 0;
    for (std::uint32_t l = 0; l < kMaxDepthPyramidLevels; ++l) {
        DepthPyramidLevel& lv = out.level[l];
        lv.width = ceil_shift(width, l); lv.height = ceil_shift(height, l);
        lv.tiles_x = (lv.width + kDepthPyramidTile - 1) / kDepthPyramidTile;
        lv.offset_min = static_cast<std::uint32_t>(at);
        at += tile_floats(lv);
        lv.offset_max = l == 0 ? lv.offset_min : static_cast<std::uint32_t>(at);
        if (l != 0) at += tile_floats(lv);
        out.levels = l + 1;
        if (lv.width == 1 && lv.height == 1) break;
    }
    out.floats = at;
    return out;
}

std::uint32_t depth_pyramid_texel(const DepthPyramidLevel& l, std::uint32_t x, std::uint32_t y) noexcept {
    return ((y / kDepthPyramidTile) * l.tiles_x + x / kDepthPyramidTile) * kDepthPyramidTile * kDepthPyramidTile + (y % kDepthPyramidTile) * kDepthPyramidTile + x % kDepthPyramidTile;
}

DepthPyramidInfo depth_pyramid_info(const DepthPyramidLayout& layout) noexcept {
    DepthPyramidInfo info{};
    for (std::uint32_t l = 0; l < layout.levels; ++l) {
        const DepthPyramidLevel& lv = layout.level[l];
        info.level[l][0] = lv.offset_min; info.level[l][1] = lv.offset_max;
        info.level[l][2] = lv.width | (lv.height << 16); info.level[l][3] = lv.tiles_x;
    }
    info.count[0] = layout.levels;
    return info;
}

std::vector<float> depth_pyramid_cpu(std::span<const float> depth, std::uint32_t width, std::uint32_t height) {
    const DepthPyramidLayout layout = depth_pyramid_layout(width, height);
    std::vector<float> out(static_cast<std::size_t>(layout.floats), std::numeric_limits<float>::max());
    for (std::uint32_t l = 1; l < layout.levels; ++l) std::fill_n(out.begin() + static_cast<std::ptrdiff_t>(layout.level[l].offset_max), tile_floats(layout.level[l]), -std::numeric_limits<float>::max());
    const DepthPyramidLevel& l0 = layout.level[0];
    for (std::uint32_t y = 0; y < height; ++y) for (std::uint32_t x = 0; x < width; ++x) out[l0.offset_min + depth_pyramid_texel(l0, x, y)] = depth[static_cast<std::size_t>(y) * width + x];
    for (std::uint32_t l = 1; l < layout.levels; ++l) {
        const DepthPyramidLevel& lv = layout.level[l];
        const DepthPyramidLevel& below = layout.level[l - 1];
        for (std::uint32_t y = 0; y < lv.height; ++y) for (std::uint32_t x = 0; x < lv.width; ++x) {
            float lo = std::numeric_limits<float>::max(), hi = -std::numeric_limits<float>::max();
            for (std::uint32_t j = 0; j < 2; ++j) for (std::uint32_t i = 0; i < 2; ++i) {
                const std::uint32_t qx = x * 2 + i, qy = y * 2 + j;
                if (qx >= below.width || qy >= below.height) continue;
                const std::uint32_t t = depth_pyramid_texel(below, qx, qy);
                lo = std::min(lo, out[below.offset_min + t]);
                hi = std::max(hi, out[below.offset_max + t]);
            }
            const std::uint32_t t = depth_pyramid_texel(lv, x, y);
            out[lv.offset_min + t] = lo;
            out[lv.offset_max + t] = hi;
        }
    }
    return out;
}

DepthPyramidLayout depth_pyramid_texture_layout(std::uint32_t width, std::uint32_t height) noexcept {
    DepthPyramidLayout out;
    if (width > kMaxDepthPyramidSize || height > kMaxDepthPyramidSize) return out;
    width = std::max(width, 1u); height = std::max(height, 1u);
    std::uint64_t at = 0;
    for (std::uint32_t l = 0; l < kMaxDepthPyramidLevels; ++l) {
        DepthPyramidLevel& lv = out.level[l];
        lv.width = std::max(1u, width >> l);
        lv.height = std::max(1u, height >> l);
        lv.tiles_x = 0;
        lv.offset_min = lv.offset_max = static_cast<std::uint32_t>(at);
        at += static_cast<std::uint64_t>(lv.width) * lv.height;
        out.levels = l + 1;
        if (lv.width == 1 && lv.height == 1) break;
    }
    out.floats = at;
    return out;
}

std::vector<float> depth_pyramid_texture_cpu(std::span<const float> depth, std::uint32_t width, std::uint32_t height) {
    const DepthPyramidLayout layout = depth_pyramid_texture_layout(width, height);
    std::vector<float> out(static_cast<std::size_t>(layout.floats), std::numeric_limits<float>::max());
    if (layout.levels == 0 || depth.size() < static_cast<std::size_t>(width) * height) return out;
    const DepthPyramidLevel& l0 = layout.level[0];
    for (std::uint32_t y = 0; y < l0.height; ++y)
        for (std::uint32_t x = 0; x < l0.width; ++x)
            out[l0.offset_min + static_cast<std::size_t>(y) * l0.width + x] = depth[static_cast<std::size_t>(y) * width + x];
    for (std::uint32_t l = 1; l < layout.levels; ++l) {
        const DepthPyramidLevel& lv = layout.level[l];
        const DepthPyramidLevel& below = layout.level[l - 1];
        auto at = [&](std::uint32_t x, std::uint32_t y) {
            return out[below.offset_min + static_cast<std::size_t>(std::min(y, below.height - 1)) * below.width + std::min(x, below.width - 1)];
        };
        for (std::uint32_t y = 0; y < lv.height; ++y) {
            for (std::uint32_t x = 0; x < lv.width; ++x) {
                const std::uint32_t bx = x * 2, by = y * 2;
                float lo = std::min({at(bx, by), at(bx + 1, by), at(bx, by + 1), at(bx + 1, by + 1)});
                const bool odd_x = below.width > 1 && (below.width & 1u) != 0 && x + 1 == lv.width;
                const bool odd_y = below.height > 1 && (below.height & 1u) != 0 && y + 1 == lv.height;
                if (odd_x) lo = std::min({lo, at(bx + 2, by), at(bx + 2, by + 1)});
                if (odd_y) lo = std::min({lo, at(bx, by + 2), at(bx + 1, by + 2)});
                if (odd_x && odd_y) lo = std::min(lo, at(bx + 2, by + 2));
                out[lv.offset_min + static_cast<std::size_t>(y) * lv.width + x] = lo;
            }
        }
    }
    return out;
}

r::Format Renderer::depth_pyramid_texture_format() const noexcept {
    const std::uint32_t need = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled;
    if (device_.supports_format(r::Format::R32Float, need)) return r::Format::R32Float;
    if (device_.supports_format(r::Format::R16Float, need)) return r::Format::R16Float;
    return r::Format::Unknown;
}

bool Renderer::depth_pyramid_uses_texture() const noexcept { return !(device_.capabilities().compute && device_.capabilities().compute_buffers); }

bool Renderer::ao_pyramid_supported() noexcept {
    const std::uint32_t need = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled;
    const bool half_ok = device_.supports_format(r::Format::RGBA16Float, need);
    const bool pyr_ok = depth_pyramid_uses_texture() ? depth_pyramid_texture_format() != r::Format::Unknown : device_.supports_format(r::Format::R32Float, need);
    if (half_ok && pyr_ok) return true;
    if (!ao_pyramid_warned_) {
        ao_pyramid_warned_ = true;
        core::emit(core::Severity::Warning, "renderer", "ao.form forced off: device cannot render depth pyramid or ambient occlusion float targets");
    }
    return false;
}

void Renderer::destroy_depth_pyramid() {
    if (!pyramid_) return;
    pyramid_->compute_build.reset();
    pyramid_->tex_build.reset();
    if (pyramid_->depth_pipeline.valid()) device_.destroy(pyramid_->depth_pipeline);
    if (pyramid_->level_pipeline.valid()) device_.destroy(pyramid_->level_pipeline);
    if (pyramid_->samples_pipeline.valid()) device_.destroy(pyramid_->samples_pipeline);
    if (pyramid_->frag_copy_pipeline.valid()) device_.destroy(pyramid_->frag_copy_pipeline);
    if (pyramid_->frag_reduce_pipeline.valid()) device_.destroy(pyramid_->frag_reduce_pipeline);
    pyramid_.reset();
}

void Renderer::ask_depth_pyramid() {
    if (depth_pyramid_uses_texture()) {
        (void)ask_shader("depth_pyramid_fragment.slang", "vsMain", r::ShaderStage::Vertex);
        (void)ask_shader("depth_pyramid_fragment.slang", "fsCopyLevel0", r::ShaderStage::Fragment);
        (void)ask_shader("depth_pyramid_fragment.slang", "fsReduceLevel", r::ShaderStage::Fragment);
        flush_census_shaders();
        if (census_collecting_) return;
        const r::Format fmt = depth_pyramid_texture_format();
        if (fmt != r::Format::Unknown) { std::string error; (void)depth_pyramid_texture_pipelines(fmt, error); }
        return;
    }
    (void)ask_shader("depth_pyramid_build.slang", "csFromDepth", r::ShaderStage::Compute);
    (void)ask_shader("depth_pyramid_build.slang", "csFromLevel", r::ShaderStage::Compute);
    (void)ask_shader("depth_pyramid_build.slang", "csFromSamples", r::ShaderStage::Compute);
    flush_census_shaders();
    if (census_collecting_) return;
    std::string error;
    (void)depth_pyramid_pipelines(error);
}

bool Renderer::depth_pyramid_pipelines(std::string& error) {
    if (!pyramid_) pyramid_ = std::make_unique<PyramidPipelines>();
    PyramidPipelines& p = *pyramid_;
    if (p.compute_build.done()) {
        if (p.failed) error = p.compute_error;
        return !p.failed;
    }
    const bool ok = p.compute_build.ready(device_, [this] {
        PyramidPipelines& pp = *pyramid_;
        pp.failed = true;
        pp.compute_error.clear();
        if (!build_shader(device_, "depth_pyramid_build.slang", "csFromDepth", r::ShaderStage::Compute, pp.from_depth, pp.compute_error)) return;
        if (!build_shader(device_, "depth_pyramid_build.slang", "csFromLevel", r::ShaderStage::Compute, pp.from_level, pp.compute_error)) return;
        if (!build_shader(device_, "depth_pyramid_build.slang", "csFromSamples", r::ShaderStage::Compute, pp.from_samples, pp.compute_error)) return;
        pp.depth_out = pp.from_depth.slot("gPyramid"); pp.depth_info = pp.from_depth.slot("gInfo");
        pp.level_out = pp.from_level.slot("gPyramid"); pp.level_info = pp.from_level.slot("gInfo");
        pp.samples_out = pp.from_samples.slot("gPyramid"); pp.samples_info = pp.from_samples.slot("gInfo");
        pp.samples_named = std::any_of(pp.from_samples.bindings.begin(), pp.from_samples.bindings.end(), [](const r::ShaderBinding& b) { return b.name == "gDepthSamples"; });
        pp.samples_depth = pp.from_samples.slot("gDepthSamples");
        r::ComputePipelineDesc cd;
        cd.compute = pp.from_depth.object.get();
        cd.name = "renderer-depth-pyramid-depth";
        pp.depth_pipeline = device_.create_compute_pipeline(cd);
        cd.compute = pp.from_level.object.get();
        cd.name = "renderer-depth-pyramid-level";
        pp.level_pipeline = device_.create_compute_pipeline(cd);
        cd.compute = pp.from_samples.object.get();
        cd.name = "renderer-depth-pyramid-samples";
        pp.samples_pipeline = device_.create_compute_pipeline(cd);
        if (!pp.depth_pipeline.valid() || !pp.level_pipeline.valid() || !pp.samples_pipeline.valid()) { pp.compute_error = "depth pyramid pipelines failed"; return; }
        pp.failed = false;
    });
    if (!ok) {
        if (!capture_waits() && !census_running_) return false;
        p.compute_build.wait();
    }
    if (p.failed) error = p.compute_error;
    return !p.failed;
}

bool Renderer::depth_pyramid_texture_pipelines(r::Format format, std::string& error) {
    if (format == r::Format::Unknown) { error = "no renderable float format for depth pyramid"; return false; }
    if (!pyramid_) pyramid_ = std::make_unique<PyramidPipelines>();
    PyramidPipelines& p = *pyramid_;
    if (p.tex_format == format && p.tex_build.done()) {
        if (p.tex_failed) error = p.tex_error;
        return !p.tex_failed;
    }
    if (p.tex_format != format && p.tex_build.started()) {
        p.tex_build.reset();
        if (p.frag_copy_pipeline.valid()) { device_.destroy(p.frag_copy_pipeline); p.frag_copy_pipeline = {}; }
        if (p.frag_reduce_pipeline.valid()) { device_.destroy(p.frag_reduce_pipeline); p.frag_reduce_pipeline = {}; }
    }
    p.tex_format = format;
    const bool ok = p.tex_build.ready(device_, [this, format] {
        PyramidPipelines& pp = *pyramid_;
        pp.tex_failed = true;
        pp.tex_error.clear();
        if (pp.frag_vs.object == nullptr && !build_shader(device_, "depth_pyramid_fragment.slang", "vsMain", r::ShaderStage::Vertex, pp.frag_vs, pp.tex_error)) return;
        if (pp.frag_copy.object == nullptr && !build_shader(device_, "depth_pyramid_fragment.slang", "fsCopyLevel0", r::ShaderStage::Fragment, pp.frag_copy, pp.tex_error)) return;
        if (pp.frag_reduce.object == nullptr && !build_shader(device_, "depth_pyramid_fragment.slang", "fsReduceLevel", r::ShaderStage::Fragment, pp.frag_reduce, pp.tex_error)) return;
        r::GraphicsPipelineDesc pd;
        pd.vertex = pp.frag_vs.object.get();
        pd.raster.cull = r::CullMode::None;
        pd.color_formats[0] = format;
        pd.depth_format = r::Format::Unknown;
        pd.samples = 1;
        pd.fragment = pp.frag_copy.object.get();
        pd.name = "renderer-depth-pyramid-frag-copy";
        pp.frag_copy_pipeline = device_.create_graphics_pipeline(pd);
        pd.fragment = pp.frag_reduce.object.get();
        pd.name = "renderer-depth-pyramid-frag-reduce";
        pp.frag_reduce_pipeline = device_.create_graphics_pipeline(pd);
        if (!pp.frag_copy_pipeline.valid() || !pp.frag_reduce_pipeline.valid()) { pp.tex_error = "depth pyramid fragment pipelines failed"; return; }
        pp.tex_failed = false;
    });
    if (!ok) {
        if (!capture_waits() && !census_running_) return false;
        p.tex_build.wait();
    }
    if (p.tex_failed) error = p.tex_error;
    return !p.tex_failed;
}

DepthPyramid Renderer::add_depth_pyramid_texture(rg::Graph& graph, rg::TextureId source, std::uint32_t width, std::uint32_t height, r::Format format) {
    DepthPyramid out;
    std::string error;
    if (!source.valid() || format == r::Format::Unknown) return out;
    if (!depth_pyramid_texture_pipelines(format, error)) {
        if (error.empty()) depth_pyramid_deferred_ = true;
        else if (!pyramid_->tex_reported) { core::emit(core::Severity::Error, "renderer", "depth pyramid: " + error); pyramid_->tex_reported = true; }
        return out;
    }
    if (width > kMaxDepthPyramidSize || height > kMaxDepthPyramidSize) { core::emit(core::Severity::Error, "renderer", "depth pyramid: a side above 32768 texels"); return out; }
    out.source = source;
    out.layout = depth_pyramid_texture_layout(width, height);
    out.texture_format = format;
    r::TextureDesc td;
    td.width = out.layout.level[0].width;
    td.height = out.layout.level[0].height;
    td.mips = out.layout.levels;
    td.format = format;
    td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::Bindless | r::TextureUsage::CopySource;
    td.name = "depth-pyramid-tex";
    out.texture = graph.create_texture(td);
    const PyramidPipelines* p = pyramid_.get();
    const rg::TextureId tex = out.texture;
    const DepthPyramidLevel l0 = out.layout.level[0];
    {
        rg::PassDesc pd;
        pd.name = kTexPassNames[0];
        rg::PassAttachment a;
        a.texture = tex;
        a.mip = 0;
        a.load = r::LoadOp::DontCare;
        a.store = r::StoreOp::Store;
        pd.colors = {a};
        pd.reads = {rg::ResourceUse{source, rg::Access::ShaderRead}};
        pd.execute = [this, p, source, width, height, l0](rg::PassContext& ctx) {
            ctx.list.set_viewport(r::Viewport{0, 0, static_cast<float>(l0.width), static_cast<float>(l0.height), 0, 1});
            ctx.list.set_scissor(r::Rect{0, 0, l0.width, l0.height});
            ctx.list.set_pipeline(p->frag_copy_pipeline);
            const PyramidFragPush push{device_.bindless_index(ctx.texture(source)), 0, width, height, l0.width, l0.height, 0, 0};
            ctx.list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&push), sizeof push));
            ctx.list.draw(3, 1, 0, 0);
        };
        (void)graph.add_pass(std::move(pd));
    }
    for (std::uint32_t l = 1; l < out.layout.levels; ++l) {
        const DepthPyramidLevel prev = out.layout.level[l - 1];
        const DepthPyramidLevel lv = out.layout.level[l];
        rg::PassDesc pd;
        pd.name = kTexPassNames[l];
        rg::PassAttachment a;
        a.texture = tex;
        a.mip = l;
        a.load = r::LoadOp::DontCare;
        a.store = r::StoreOp::Store;
        pd.colors = {a};
        pd.reads = {rg::ResourceUse{tex, rg::Access::ShaderRead, r::TextureRange{l - 1, 1, 0, 1}}};
        pd.execute = [this, p, tex, l, prev, lv](rg::PassContext& ctx) {
            ctx.list.set_viewport(r::Viewport{0, 0, static_cast<float>(lv.width), static_cast<float>(lv.height), 0, 1});
            ctx.list.set_scissor(r::Rect{0, 0, lv.width, lv.height});
            ctx.list.set_pipeline(p->frag_reduce_pipeline);
            const PyramidFragPush push{device_.bindless_index(ctx.texture(tex)), l - 1, prev.width, prev.height, lv.width, lv.height, 0, 0};
            ctx.list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&push), sizeof push));
            ctx.list.draw(3, 1, 0, 0);
        };
        (void)graph.add_pass(std::move(pd));
    }
    stats_.depth_pyramid = true;
    stats_.depth_pyramid_texture = true;
    stats_.depth_pyramid_format = format;
    stats_.depth_pyramid_levels = out.layout.levels;
    stats_.depth_pyramid_bytes = out.layout.floats * (format == r::Format::R16Float ? 2ull : 4ull);
    return out;
}

DepthPyramid Renderer::add_depth_pyramid(rg::Graph& graph, rg::TextureId source, std::uint32_t width, std::uint32_t height) { return add_depth_pyramid(graph, source, width, height, 1); }

DepthPyramid Renderer::add_depth_pyramid(rg::Graph& graph, rg::TextureId source, std::uint32_t width, std::uint32_t height, std::uint32_t samples) {
    JAGE_PROFILE_ZONE("renderer.depth_pyramid", "renderer");
    if (depth_pyramid_uses_texture()) return add_depth_pyramid_texture(graph, source, width, height, depth_pyramid_texture_format());
    DepthPyramid out;
    std::string error;
    if (!source.valid()) return out;
    if (!depth_pyramid_pipelines(error)) {
        if (error.empty()) depth_pyramid_deferred_ = true;
        else if (!pyramid_->reported) { core::emit(core::Severity::Error, "renderer", "depth pyramid: " + error); pyramid_->reported = true; }
        return out;
    }
    if (width > kMaxDepthPyramidSize || height > kMaxDepthPyramidSize) { core::emit(core::Severity::Error, "renderer", "depth pyramid: a side above 32768 texels"); return out; }
    out.source = source;
    out.layout = depth_pyramid_layout(width, height);
    const DepthPyramidInfo info = depth_pyramid_info(out.layout);
    const rg::BufferId info_id = frame_constants(graph, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&info), sizeof info), "depth-pyramid-info");
    r::BufferDesc bd;
    bd.size = out.layout.floats * 4;
    bd.usage = r::BufferUsage::Storage;
    bd.name = "depth-pyramid";
    out.buffer = graph.create_buffer(bd);
    const PyramidPipelines* p = pyramid_.get();
    const rg::BufferId buffer = out.buffer;
    const DepthPyramidLayout& layout = out.layout;
    {
        rg::PassDesc pd;
        pd.name = kPassNames[0];
        pd.reads = {rg::ResourceUse{source, rg::Access::ShaderRead}, rg::ResourceUse{info_id, rg::Access::ShaderRead}};
        pd.writes = {rg::ResourceUse{buffer, rg::Access::ShaderWrite}};
        const std::uint32_t gx = (layout.level[std::min(1u, layout.levels - 1)].width + 7) / 8, gy = (layout.level[std::min(1u, layout.levels - 1)].height + 7) / 8;
        pd.execute = [this, p, source, buffer, info_id, gx, gy, samples](rg::PassContext& ctx) {
            const std::uint32_t push[4] = {device_.bindless_index(ctx.texture(source)), 0, samples, 0};
            ctx.list.set_pipeline(samples > 1 ? p->samples_pipeline : p->depth_pipeline);
            ctx.list.set_parameter_buffer(r::BindingKind::StorageBuffer, samples > 1 ? p->samples_out : p->depth_out, ctx.buffer(buffer), 0);
            ctx.list.set_parameter_buffer(r::BindingKind::ConstantBuffer, samples > 1 ? p->samples_info : p->depth_info, ctx.buffer(info_id), 0);
            // the slots profile reads the multisampled depth from a texture of its own, not by its index
            if (samples > 1 && p->samples_named) ctx.list.set_parameter_texture(r::BindingKind::Texture, p->samples_depth, ctx.texture(source), r::TextureRange{});
            ctx.list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(push), sizeof push));
            ctx.list.dispatch(gx, gy, 1);
        };
        (void)graph.add_pass(std::move(pd));
    }
    for (std::uint32_t from = 4; from + 1 < layout.levels; from += 4) {
        rg::PassDesc pd;
        pd.name = kPassNames[std::min<std::uint32_t>(from / 4, 3)];
        pd.reads = {rg::ResourceUse{info_id, rg::Access::ShaderRead}};
        pd.writes = {rg::ResourceUse{buffer, rg::Access::ShaderWrite}};
        const std::uint32_t gx = (layout.level[from + 1].width + 7) / 8, gy = (layout.level[from + 1].height + 7) / 8;
        pd.execute = [p, buffer, info_id, gx, gy, from](rg::PassContext& ctx) {
            const std::uint32_t push[4] = {0, from, 0, 0};
            ctx.list.set_pipeline(p->level_pipeline);
            ctx.list.set_parameter_buffer(r::BindingKind::StorageBuffer, p->level_out, ctx.buffer(buffer), 0);
            ctx.list.set_parameter_buffer(r::BindingKind::ConstantBuffer, p->level_info, ctx.buffer(info_id), 0);
            ctx.list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(push), sizeof push));
            ctx.list.dispatch(gx, gy, 1);
        };
        (void)graph.add_pass(std::move(pd));
    }
    stats_.depth_pyramid = true;
    stats_.depth_pyramid_texture = false;
    stats_.depth_pyramid_format = r::Format::R32Float;
    stats_.depth_pyramid_levels = layout.levels;
    stats_.depth_pyramid_bytes = layout.floats * 4;
    return out;
}

bool Renderer::read_depth_pyramid(std::span<const float> depth, std::uint32_t width, std::uint32_t height, std::vector<float>& out, std::string& error) {
    if (depth.size() < static_cast<std::size_t>(width) * height || width == 0 || height == 0) { error = "depth image smaller than its size"; return false; }
    if (depth_pyramid_uses_texture()) { error = "this device builds the depth pyramid as a texture chain, which read_depth_pyramid_texture reads"; return false; }
    if (!depth_pyramid_pipelines(error)) return false;
    r::TextureDesc td;
    td.width = width; td.height = height;
    td.format = r::Format::R32Float;
    td.usage = r::TextureUsage::Sampled | r::TextureUsage::Bindless;
    td.name = "depth-pyramid-source";
    td.upload_state = r::ResourceState::CopyDest;  // the graph imports it in CopyDest
    const r::TextureHandle source = device_.create_texture(td, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(depth.data()), static_cast<std::size_t>(width) * height * 4));
    const DepthPyramidLayout layout = depth_pyramid_layout(width, height);
    r::BufferDesc rb;
    rb.size = layout.floats * 4;
    rb.memory = r::MemoryKind::Readback;
    rb.usage = r::BufferUsage::CopyDest;
    rb.name = "depth-pyramid-readback";
    const r::BufferHandle readback = device_.create_buffer(rb);
    if (!source.valid() || !readback.valid()) { error = "depth pyramid test resources failed"; return false; }
    bool ok = false;
    {
        rg::Graph graph(device_);
        device_.begin_frame();
        graph.begin();
        const rg::TextureId src = graph.import_texture(source, r::ResourceState::CopyDest, "depth-pyramid-source");
        const DepthPyramid pyramid = add_depth_pyramid(graph, src, width, height);
        if (pyramid.valid()) {
            rg::PassDesc copy;
            copy.name = "depth-pyramid-readback";
            copy.queue = r::QueueType::Copy;
            copy.reads = {rg::ResourceUse{pyramid.buffer, rg::Access::CopySource}};
            copy.side_effects = true;
            const rg::BufferId id = pyramid.buffer;
            const std::uint64_t bytes = rb.size;
            copy.execute = [id, readback, bytes](rg::PassContext& ctx) { ctx.list.copy_buffer(ctx.buffer(id), 0, readback, 0, bytes); };
            (void)graph.add_pass(std::move(copy));
            ok = graph.compile();
            if (ok) graph.execute();
        }
        device_.end_frame();
        device_.wait_idle();
        graph.release();
    }
    if (ok) {
        out.resize(static_cast<std::size_t>(layout.floats));
        const void* p = device_.map(readback);
        ok = p != nullptr;
        if (ok) std::memcpy(out.data(), p, out.size() * 4);
        device_.unmap(readback);
    }
    if (!ok && error.empty()) error = "depth pyramid did not build";
    device_.destroy(readback);
    device_.destroy(source);
    return ok;
}

bool Renderer::read_depth_pyramid_texture(std::span<const float> depth, std::uint32_t width, std::uint32_t height, std::vector<float>& out, DepthPyramidLayout& layout, std::string& error) {
    if (depth.size() < static_cast<std::size_t>(width) * height || width == 0 || height == 0) { error = "depth image smaller than its size"; return false; }
    const r::Format fmt = depth_pyramid_texture_format();
    if (fmt == r::Format::Unknown) { error = "no renderable float format for depth pyramid"; return false; }
    if (!depth_pyramid_texture_pipelines(fmt, error)) return false;
    const bool half = fmt == r::Format::R16Float;
    const std::uint32_t bpp = half ? 2u : 4u;
    r::TextureDesc td;
    td.width = width; td.height = height;
    td.format = fmt;
    td.usage = r::TextureUsage::Sampled | r::TextureUsage::Bindless;
    td.name = "depth-pyramid-tex-source";
    td.upload_state = r::ResourceState::CopyDest;
    std::vector<std::uint16_t> half_src;
    std::span<const std::uint8_t> upload_bytes;
    if (half) {
        half_src.resize(static_cast<std::size_t>(width) * height);
        for (std::size_t i = 0; i < half_src.size(); ++i) half_src[i] = assets::half_from_float(depth[i]);
        upload_bytes = std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(half_src.data()), half_src.size() * 2);
    } else {
        upload_bytes = std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(depth.data()), static_cast<std::size_t>(width) * height * 4);
    }
    const r::TextureHandle source = device_.create_texture(td, upload_bytes);
    layout = depth_pyramid_texture_layout(width, height);
    std::uint64_t offsets[kMaxDepthPyramidLevels] = {};
    std::uint32_t pitches[kMaxDepthPyramidLevels] = {};
    std::uint64_t total_bytes = 0;
    for (std::uint32_t l = 0; l < layout.levels; ++l) {
        total_bytes = (total_bytes + 511ull) & ~511ull;
        offsets[l] = total_bytes;
        pitches[l] = r::texture_copy_pitch(layout.level[l].width * bpp);
        total_bytes += static_cast<std::uint64_t>(pitches[l]) * layout.level[l].height;
    }
    r::BufferDesc rb;
    rb.size = std::max<std::uint64_t>(total_bytes, 256);
    rb.memory = r::MemoryKind::Readback;
    rb.usage = r::BufferUsage::CopyDest;
    rb.name = "depth-pyramid-tex-readback";
    const r::BufferHandle readback = device_.create_buffer(rb);
    if (!source.valid() || !readback.valid()) { error = "depth pyramid test resources failed"; return false; }
    bool ok = false;
    {
        rg::Graph graph(device_);
        device_.begin_frame();
        graph.begin();
        const rg::TextureId src = graph.import_texture(source, r::ResourceState::CopyDest, "depth-pyramid-tex-source");
        const DepthPyramid pyramid = add_depth_pyramid_texture(graph, src, width, height, fmt);
        if (pyramid.is_texture()) {
            rg::PassDesc copy;
            copy.name = "depth-pyramid-tex-readback";
            copy.queue = r::QueueType::Copy;
            copy.reads = {rg::ResourceUse{pyramid.texture, rg::Access::CopySource}};
            copy.side_effects = true;
            const rg::TextureId id = pyramid.texture;
            const DepthPyramidLayout lay = layout;
            std::array<std::uint64_t, kMaxDepthPyramidLevels> offs{};
            std::array<std::uint32_t, kMaxDepthPyramidLevels> pits{};
            for (std::uint32_t l = 0; l < lay.levels; ++l) { offs[l] = offsets[l]; pits[l] = pitches[l]; }
            copy.execute = [id, readback, lay, offs, pits](rg::PassContext& ctx) {
                for (std::uint32_t l = 0; l < lay.levels; ++l) {
                    r::TextureRegion reg;
                    reg.mip = l;
                    reg.width = lay.level[l].width;
                    reg.height = lay.level[l].height;
                    ctx.list.copy_texture_to_buffer(ctx.texture(id), reg, readback, offs[l], pits[l]);
                }
            };
            (void)graph.add_pass(std::move(copy));
            ok = graph.compile();
            if (ok) graph.execute();
        }
        device_.end_frame();
        device_.wait_idle();
        graph.release();
    }
    if (ok) {
        out.assign(static_cast<std::size_t>(layout.floats), 0.0f);
        const auto* p = static_cast<const std::uint8_t*>(device_.map(readback));
        ok = p != nullptr;
        if (ok) {
            for (std::uint32_t l = 0; l < layout.levels; ++l) {
                const DepthPyramidLevel& lv = layout.level[l];
                for (std::uint32_t y = 0; y < lv.height; ++y) {
                    const std::uint8_t* row = p + offsets[l] + static_cast<std::size_t>(y) * pitches[l];
                    float* dst = out.data() + lv.offset_min + static_cast<std::size_t>(y) * lv.width;
                    if (half) {
                        for (std::uint32_t x = 0; x < lv.width; ++x) { std::uint16_t h; std::memcpy(&h, row + static_cast<std::size_t>(x) * 2, 2); dst[x] = half_to_float_pyr(h); }
                    } else {
                        std::memcpy(dst, row, static_cast<std::size_t>(lv.width) * 4);
                    }
                }
            }
        }
        device_.unmap(readback);
    }
    if (!ok && error.empty()) error = "depth pyramid texture did not build";
    device_.destroy(readback);
    device_.destroy(source);
    return ok;
}

}  // namespace jage::renderer
