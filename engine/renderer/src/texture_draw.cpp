#include "jage/core/command_part.hpp"
// source: own, manual 15 "Drawing into textures"

// Render-graph texture drawing: brush strokes, stamps, masks, blend modes, clip rects, CLI command and probe.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <map>
#include <string>
#include <vector>

#include "jage/assets/image.hpp"
#include "jage/core/command.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/saturate.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/camera.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/project_assets.hpp"
#include "jage/scene/components.hpp"
#include "shader_internal.hpp"
#include "texture_texel.hpp"

namespace jage::renderer {
namespace r = rhi;
namespace rg = rendergraph;

namespace {

struct TextureDrawPush {
    float color[4];
    float geom0[4];
    float geom1[4];
    float geom2[4];
    float params[4];
    std::uint32_t tex[4];
    std::uint32_t flags[4];
};
static_assert(sizeof(TextureDrawPush) == 112 && sizeof(TextureDrawPush) % 16 == 0 && sizeof(TextureDrawPush) <= r::kMaxPushConstantBytes);

std::atomic<std::uint64_t> g_next_texture_readback_id{0};

const std::array<float, 65536>& half_to_float_lut() noexcept {
    static const std::array<float, 65536> lut = [] {
        std::array<float, 65536> t{};
        for (std::uint32_t i = 0; i < 65536u; ++i) t[i] = half_bits_to_float(static_cast<std::uint16_t>(i));
        return t;
    }();
    return lut;
}

float clamp01_rb(float v) noexcept { return std::isfinite(v) ? std::clamp(v, 0.0f, 1.0f) : (v > 0.0f ? 1.0f : 0.0f); }
std::uint8_t unorm8_rb(float v) noexcept { return static_cast<std::uint8_t>(core::saturate_cast<long>(std::round(clamp01_rb(v) * 255.0f))); }

void warn_readback_failure(const std::string& reason) {
    core::emit(core::Severity::Warning, "renderer", "texture readback failed: " + reason);
}

std::vector<std::uint8_t> copy_packed_readback_rows(const void* mapped, std::uint32_t width, std::uint32_t height, std::uint32_t pitch, std::uint32_t bpp) {
    const std::size_t row_bytes = static_cast<std::size_t>(width) * bpp;
    std::vector<std::uint8_t> raw(row_bytes * height);
    if (mapped == nullptr || raw.empty()) return raw;
    for (std::uint32_t yy = 0; yy < height; ++yy) {
        const std::uint8_t* src = static_cast<const std::uint8_t*>(mapped) + static_cast<std::size_t>(yy) * pitch;
        std::memcpy(raw.data() + static_cast<std::size_t>(yy) * row_bytes, src, row_bytes);
    }
    return raw;
}

std::vector<std::uint8_t> unpack_gpu_readback_rgba8(std::span<const std::uint8_t> raw, std::uint32_t width, std::uint32_t height,
                                                    r::Format gpu_format, TextureFormat tex_format, bool premultiplied, bool encode_srgb) {
    const std::size_t count = static_cast<std::size_t>(width) * height;
    std::vector<std::uint8_t> out(count * 4u, 0);
    if (raw.empty() || count == 0) return out;
    const bool srgb8 = gpu_format == r::Format::RGBA8Srgb;
    const bool unorm8 = gpu_format == r::Format::RGBA8Unorm;
    if (texture_format_channels(gpu_format) < 4) {
        const auto stride = r::format_bytes_per_block(gpu_format);
        for (std::size_t i = 0; i < count; ++i)
            store_texel(r::Format::RGBA8Unorm, out.data() + i * 4, load_texel(gpu_format, raw.data() + i * stride));
        return out;
    }
    const std::array<float, 65536>& half_lut = half_to_float_lut();
    for (std::size_t i = 0; i < count; ++i) {
        float pr = 0.0f, pg = 0.0f, pb = 0.0f, a = 0.0f;
        if (srgb8 || unorm8) {
            const std::uint8_t* p = raw.data() + i * 4u;
            pr = static_cast<float>(p[0]) / 255.0f;
            pg = static_cast<float>(p[1]) / 255.0f;
            pb = static_cast<float>(p[2]) / 255.0f;
            a = static_cast<float>(p[3]) / 255.0f;
            if (srgb8) {
                pr = assets::srgb_to_linear(pr);
                pg = assets::srgb_to_linear(pg);
                pb = assets::srgb_to_linear(pb);
            }
        } else {
            const auto* half = reinterpret_cast<const std::uint16_t*>(raw.data()) + i * 4u;
            pr = half_lut[half[0]];
            pg = half_lut[half[1]];
            pb = half_lut[half[2]];
            a = half_lut[half[3]];
        }
        float sr = pr, sg = pg, sb = pb;
        if (premultiplied) {
            sr = a > 1e-6f ? pr / a : 0.0f;
            sg = a > 1e-6f ? pg / a : 0.0f;
            sb = a > 1e-6f ? pb / a : 0.0f;
        }
        if (encode_srgb) {
            sr = linear_to_srgb(clamp01_rb(sr));
            sg = linear_to_srgb(clamp01_rb(sg));
            sb = linear_to_srgb(clamp01_rb(sb));
        }
        std::uint8_t* px = out.data() + i * 4u;
        if (tex_format == TextureFormat::R8) {
            px[0] = unorm8_rb(sr); px[1] = 0; px[2] = 0; px[3] = 255;
        } else if (tex_format == TextureFormat::RG8) {
            px[0] = unorm8_rb(sr); px[1] = unorm8_rb(sg); px[2] = 0; px[3] = 255;
        } else {
            px[0] = unorm8_rb(sr); px[1] = unorm8_rb(sg); px[2] = unorm8_rb(sb); px[3] = unorm8_rb(a);
        }
    }
    return out;
}

bool finite4(const schema::Color& c) noexcept {
    return std::isfinite(c.r) && std::isfinite(c.g) && std::isfinite(c.b) && std::isfinite(c.a);
}
bool finite4(const schema::Vec4& v) noexcept {
    return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z) && std::isfinite(v.w);
}
bool finite2(const schema::Vec2& v) noexcept { return std::isfinite(v.x) && std::isfinite(v.y); }

r::BlendState blend_state_for(TextureBlendMode mode) noexcept {
    r::BlendState b;
    switch (mode) {
        case TextureBlendMode::Alpha:
            b.enabled = true;
            b.src_color = r::BlendFactor::One;
            b.dst_color = r::BlendFactor::OneMinusSrcAlpha;
            b.color_op = r::BlendOp::Add;
            b.src_alpha = r::BlendFactor::One;
            b.dst_alpha = r::BlendFactor::OneMinusSrcAlpha;
            b.alpha_op = r::BlendOp::Add;
            break;
        case TextureBlendMode::Additive:
            b.enabled = true;
            b.src_color = r::BlendFactor::One;
            b.dst_color = r::BlendFactor::One;
            b.color_op = r::BlendOp::Add;
            b.src_alpha = r::BlendFactor::One;
            b.dst_alpha = r::BlendFactor::OneMinusSrcAlpha;
            b.alpha_op = r::BlendOp::Add;
            break;
        case TextureBlendMode::Erase:
            b.enabled = true;
            b.src_color = r::BlendFactor::Zero;
            b.dst_color = r::BlendFactor::OneMinusSrcAlpha;
            b.color_op = r::BlendOp::Add;
            b.src_alpha = r::BlendFactor::Zero;
            b.dst_alpha = r::BlendFactor::OneMinusSrcAlpha;
            b.alpha_op = r::BlendOp::Add;
            break;
        case TextureBlendMode::Max:
            b.enabled = true;
            b.src_color = r::BlendFactor::One;
            b.dst_color = r::BlendFactor::One;
            b.color_op = r::BlendOp::Max;
            b.src_alpha = r::BlendFactor::One;
            b.dst_alpha = r::BlendFactor::One;
            b.alpha_op = r::BlendOp::Max;
            break;
        case TextureBlendMode::Multiply:
            b.enabled = true;
            b.src_color = r::BlendFactor::DstColor;
            b.dst_color = r::BlendFactor::OneMinusSrcAlpha;
            b.color_op = r::BlendOp::Add;
            b.src_alpha = r::BlendFactor::Zero;
            b.dst_alpha = r::BlendFactor::One;
            b.alpha_op = r::BlendOp::Add;
            break;
        case TextureBlendMode::Replace:
            b.enabled = false;
            break;
        case TextureBlendMode::Min:
            b.enabled = true;
            b.src_color = r::BlendFactor::One;
            b.dst_color = r::BlendFactor::One;
            b.color_op = r::BlendOp::Min;
            b.src_alpha = r::BlendFactor::Zero;
            b.dst_alpha = r::BlendFactor::One;
            b.alpha_op = r::BlendOp::Add;
            break;
    }
    return b;
}

bool compute_scissor(const TextureDrawOp& op, std::uint32_t w, std::uint32_t h, r::Rect& out) noexcept {
    double min_x = 0.0, min_y = 0.0, max_x = static_cast<double>(w), max_y = static_cast<double>(h);
    if (op.kind == TextureDrawKind::Brush) {
        const double r0 = std::max(0.0, static_cast<double>(op.radius_start));
        const double r1 = std::max(0.0, static_cast<double>(op.radius_end));
        const double ax = static_cast<double>(op.start.x), ay = static_cast<double>(op.start.y);
        const double bx = static_cast<double>(op.end.x), by = static_cast<double>(op.end.y);
        min_x = std::floor(std::min(ax - r0, bx - r1)) - 2.0;
        min_y = std::floor(std::min(ay - r0, by - r1)) - 2.0;
        max_x = std::ceil(std::max(ax + r0, bx + r1)) + 2.0;
        max_y = std::ceil(std::max(ay + r0, by + r1)) + 2.0;
    } else if (op.kind == TextureDrawKind::Stamp) {
        const double hw = 0.5 * static_cast<double>(op.end.x);
        const double hh = 0.5 * static_cast<double>(op.end.y);
        const double c = std::fabs(static_cast<double>(core::detmath::cosf(op.rotation_radians)));
        const double s = std::fabs(static_cast<double>(core::detmath::sinf(op.rotation_radians)));
        const double rx = hw * c + hh * s + 2.0;
        const double ry = hw * s + hh * c + 2.0;
        min_x = std::floor(static_cast<double>(op.start.x) - rx);
        min_y = std::floor(static_cast<double>(op.start.y) - ry);
        max_x = std::ceil(static_cast<double>(op.start.x) + rx);
        max_y = std::ceil(static_cast<double>(op.start.y) + ry);
    }
    const double dw = static_cast<double>(w), dh = static_cast<double>(h);
    std::int64_t x0 = static_cast<std::int64_t>(std::clamp(min_x, 0.0, dw));
    std::int64_t y0 = static_cast<std::int64_t>(std::clamp(min_y, 0.0, dh));
    std::int64_t x1 = static_cast<std::int64_t>(std::clamp(max_x, 0.0, dw));
    std::int64_t y1 = static_cast<std::int64_t>(std::clamp(max_y, 0.0, dh));
    if (op.has_clip) {
        const std::int64_t cx0 = static_cast<std::int64_t>(op.clip.x);
        const std::int64_t cy0 = static_cast<std::int64_t>(op.clip.y);
        const std::int64_t cx1 = cx0 + static_cast<std::int64_t>(op.clip.width);
        const std::int64_t cy1 = cy0 + static_cast<std::int64_t>(op.clip.height);
        x0 = std::max(x0, std::clamp<std::int64_t>(cx0, 0, static_cast<std::int64_t>(w)));
        y0 = std::max(y0, std::clamp<std::int64_t>(cy0, 0, static_cast<std::int64_t>(h)));
        x1 = std::min(x1, std::clamp<std::int64_t>(cx1, 0, static_cast<std::int64_t>(w)));
        y1 = std::min(y1, std::clamp<std::int64_t>(cy1, 0, static_cast<std::int64_t>(h)));
    }
    if (x1 <= x0 || y1 <= y0) return false;
    out = r::Rect{static_cast<std::int32_t>(x0), static_cast<std::int32_t>(y0), static_cast<std::uint32_t>(x1 - x0), static_cast<std::uint32_t>(y1 - y0)};
    return true;
}

bool refuse_draw(const std::string& msg) {
    core::emit(core::Severity::Error, "renderer", "texture draw: " + msg);
    return false;
}

// A source and mask pair's window from the registry: on texture slots the pair holds it until either texture goes (manual 15, "Texture windows").
std::uint32_t place_pair_in_window(WindowRegistry& registry, std::uint32_t& a, std::uint32_t& b) {
    std::uint32_t* fields[] = {&a, &b};
    return registry.place(fields, WindowRegistry::Holder::TextureDraw);
}

}  // namespace

bool Renderer::ensure_texture_draw_pipelines(r::Format format) {
    if (format == r::Format::Unknown) format = textures_->runtime_format(TextureFormat::RGBAFloat, true, true);
    auto& pipelines = texture_draw_pipelines_[format];
    if (pipelines[0].valid()) return true;
    std::string error;
    if (!texture_draw_vs_) {
        texture_draw_vs_ = std::make_unique<Shader>();
        if (!build_shader(device_, "fullscreen_vs.slang", "vsMain", r::ShaderStage::Vertex, *texture_draw_vs_, error)) {
            texture_draw_vs_.reset();
            return refuse_draw("vertex shader failed: " + error);
        }
    }
    if (!texture_draw_fs_) {
        texture_draw_fs_ = std::make_unique<Shader>();
        if (!build_shader(device_, "texture_draw.slang", "fsTextureDraw", r::ShaderStage::Fragment, *texture_draw_fs_, error)) {
            texture_draw_fs_.reset();
            return refuse_draw("fragment shader failed: " + error);
        }
    }
    static constexpr const char* kNames[7] = {"texture-draw-alpha", "texture-draw-additive", "texture-draw-erase", "texture-draw-max", "texture-draw-multiply", "texture-draw-replace", "texture-draw-min"};
    for (std::uint32_t i = 0; i < 7; ++i) {
        if (pipelines[i].valid()) continue;
        r::GraphicsPipelineDesc pd;
        pd.vertex = texture_draw_vs_->object.get();
        pd.fragment = texture_draw_fs_->object.get();
        pd.raster.cull = r::CullMode::None;
        pd.color_formats[0] = format;
        pd.depth_format = r::Format::Unknown;
        pd.samples = 1;
        pd.blend[0] = blend_state_for(static_cast<TextureBlendMode>(i));
        pd.name = kNames[i];
        pipelines[i] = device_.create_graphics_pipeline(pd);
        if (!pipelines[i].valid()) {
            destroy_texture_draw();
            return refuse_draw(std::string("pipeline ") + kNames[i] + " failed");
        }
    }
    return true;
}

void Renderer::destroy_texture_draw() {
    clear_texture_readbacks(true);
    for (auto& [format, pipelines] : texture_draw_pipelines_)
        for (r::PipelineHandle p : pipelines) if (p.valid()) device_.destroy(p);
    texture_draw_pipelines_.clear();
    texture_draw_fs_.reset();
    texture_draw_vs_.reset();
}

bool Renderer::promote_runtime_texture(std::uint64_t id, RuntimeTextureSlot& slot) {
    const std::uint32_t w = slot.texture.width(), h = slot.texture.height();
    if (w == 0 || h == 0) return refuse_draw("runtime texture has zero extent");
    const bool cpu_changed = slot.uploaded_pixels_version != slot.texture.pixels_version() || slot.gpu_width != w || slot.gpu_height != h;
    if (slot.drawable && slot.gpu_texture.valid() && !cpu_changed) return true;
    const std::string key = texture_reference(id);
    if (textures_->find(key) == 0 || cpu_changed) {
        if (!apply_texture(id)) return refuse_draw("failed to upload runtime texture before draw");
    }
    submit_uploads();
    const r::TextureHandle old_tex = textures_->texture(key);
    if (!old_tex.valid()) return refuse_draw("runtime texture has no GPU backing");
    r::TextureDesc td;
    td.width = w;
    td.height = h;
    td.mips = 1;
    td.format = textures_->runtime_format(slot.texture.format(), true, true);
    if (td.format == r::Format::Unknown) return refuse_draw("no filterable target for the requested channels");
    if (!ensure_texture_draw_pipelines(td.format)) return false;
    const auto replace = texture_draw_pipelines_.at(td.format)[static_cast<std::size_t>(TextureBlendMode::Replace)];
    td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::Bindless | r::TextureUsage::CopySource | r::TextureUsage::CopyDest;
    td.residency = r::BindlessResidency::Global;
    td.name = "drawable-runtime-texture";
    td.premultiplied = true;
    const r::TextureHandle new_tex = device_.create_texture(td);
    if (!new_tex.valid()) return refuse_draw("failed to allocate drawable texture");
    if (!texture_draw_graph_) texture_draw_graph_ = std::make_unique<rg::Graph>(device_);
    rg::Graph& graph = *texture_draw_graph_;
    std::uint64_t last[3];
    for (int q = 0; q < 3; ++q) last[q] = graph.submitted(static_cast<r::QueueType>(q));
    graph.begin();
    for (int q = 0; q < 3; ++q) if (last[q] != 0) graph.wait_for(static_cast<r::QueueType>(q), last[q]);
    wait_for_cameras(graph);
    const rg::TextureId src_id = graph.import_texture(old_tex, r::ResourceState::ShaderRead, "promote-src");
    const rg::TextureId dst_id = graph.import_texture(new_tex, r::ResourceState::Common, "promote-dst");
    const bool src_premul = textures_->premultiplied(key);
    const std::uint32_t point_clamp = sampler_index(false, false);
    rg::PassDesc promote;
    promote.name = "runtime-texture-promote";
    rg::PassAttachment att;
    att.texture = dst_id;
    att.load = r::LoadOp::DontCare;
    att.store = r::StoreOp::Store;
    promote.colors.push_back(att);
    promote.reads.push_back(rg::ResourceUse{src_id, rg::Access::ShaderRead});
    promote.execute = [this, src_id, w, h, src_premul, point_clamp, replace](rg::PassContext& ctx) {
        ctx.list.set_viewport(r::Viewport{0, 0, static_cast<float>(w), static_cast<float>(h), 0, 1});
        ctx.list.set_scissor(r::Rect{0, 0, w, h});
        std::uint32_t src_idx = device_.bindless_index(ctx.texture(src_id));
        BindlessWindowTracker windows(ctx.list, nullptr);
        std::uint32_t dummy_mask = 0;
        windows.use(place_pair_in_window(*materials_->window_registry(), src_idx, dummy_mask));
        ctx.list.set_pipeline(replace);
        TextureDrawPush push{};
        push.color[0] = 1.0f; push.color[1] = 1.0f; push.color[2] = 1.0f; push.color[3] = 1.0f;
        push.geom0[0] = 0.5f * static_cast<float>(w);
        push.geom0[1] = 0.5f * static_cast<float>(h);
        push.geom0[2] = 1.0f / static_cast<float>(w);
        push.geom0[3] = 1.0f / static_cast<float>(h);
        push.geom1[0] = 0.0f; push.geom1[1] = 0.0f; push.geom1[2] = 1.0f; push.geom1[3] = 1.0f;
        push.geom2[0] = static_cast<float>(w);
        push.geom2[1] = static_cast<float>(h);
        push.geom2[2] = 1.0f;
        push.geom2[3] = 0.0f;
        push.tex[0] = src_idx;
        push.tex[1] = point_clamp;
        push.flags[0] = static_cast<std::uint32_t>(TextureDrawKind::Stamp);
        push.flags[1] = static_cast<std::uint32_t>(TextureBlendMode::Replace);
        push.flags[3] = src_premul ? 1u : 0u;
        ctx.list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&push), sizeof push));
        ctx.list.draw(3, 1, 0, 0);
    };
    (void)graph.add_pass(std::move(promote));
    graph.export_resource(src_id, r::ResourceState::ShaderRead);
    graph.export_resource(dst_id, r::ResourceState::ShaderRead);
    if (!graph.compile()) { device_.destroy(new_tex); return refuse_draw("promotion graph compile failed"); }
    graph.execute();
    for (int q = 0; q < 3; ++q) {
        const auto qt = static_cast<r::QueueType>(q);
        const std::uint64_t val = graph.submitted(qt);
        if (val != 0) {
            order_after(qt, val);
            camera_submitted_[q] = std::max(camera_submitted_[q], val);
        }
    }
    std::vector<std::string> kept_aliases;
    const std::uint32_t new_index = textures_->replace_with_render_target(key, new_tex, td, &kept_aliases);
    if (new_index == 0) { device_.destroy(new_tex); return refuse_draw("TextureStore replacement failed"); }
    slot.drawable = true;
    slot.draw_revision = ++draw_revision_;
    slot.gpu_texture = new_tex;
    slot.state = r::ResourceState::ShaderRead;
    slot.gpu_width = w;
    slot.gpu_height = h;
    slot.uploaded_pixels_version = slot.texture.pixels_version();
    slot.index = new_index;
    refresh_texture_users(key, slot.index, true, false, w, h);
    for (const std::string& alias : kept_aliases) refresh_texture_users(alias, slot.index, true, false, w, h);
    return true;
}

bool Renderer::is_drawn_runtime_texture(std::uint64_t id) const noexcept {
    const auto it = runtime_textures_.find(id);
    return it != runtime_textures_.end() && it->second.drawable && it->second.gpu_texture.valid();
}

rhi::TextureHandle Renderer::drawable_texture_handle(std::uint64_t id) const noexcept {
    if (const auto it = render_textures_.find(id); it != render_textures_.end()) return it->second.texture;
    if (const auto it = runtime_textures_.find(id); it != runtime_textures_.end() && it->second.drawable) return it->second.gpu_texture;
    return {};
}

std::array<std::uint32_t, 2> Renderer::drawable_texture_size(std::uint64_t id) const noexcept {
    if (const auto it = render_textures_.find(id); it != render_textures_.end()) return {it->second.width, it->second.height};
    if (const auto it = runtime_textures_.find(id); it != runtime_textures_.end() && it->second.drawable) return {it->second.gpu_width, it->second.gpu_height};
    return {0, 0};
}

bool Renderer::check_texture_draw(std::uint64_t target, std::span<const TextureDrawOp> ops) const {
    if (!ready_ || target == 0) return refuse_draw("renderer not ready or target id is zero");
    if (const auto rt_it = render_textures_.find(target); rt_it != render_textures_.end()) {
        if (rt_it->second.width == 0 || rt_it->second.height == 0) return refuse_draw("render texture has zero extent");
    } else if (const auto tex_it = runtime_textures_.find(target); tex_it != runtime_textures_.end()) {
        if (tex_it->second.texture.width() == 0 || tex_it->second.texture.height() == 0) return refuse_draw("runtime texture has zero extent");
    } else {
        return refuse_draw("unknown target texture " + std::to_string(target));
    }
    auto check_ref = [&](std::uint64_t tex_id, const char* role) -> bool {
        if (tex_id == 0) return true;
        if (tex_id == target) return refuse_draw(std::string(role) + " texture cannot be the draw target");
        if (const auto sit = render_textures_.find(tex_id); sit != render_textures_.end()) {
            if (sit->second.width == 0 || sit->second.height == 0) return refuse_draw(std::string(role) + " render texture has zero extent");
            return true;
        }
        if (const auto tit = runtime_textures_.find(tex_id); tit != runtime_textures_.end()) {
            if (tit->second.texture.width() == 0 || tit->second.texture.height() == 0) return refuse_draw(std::string(role) + " runtime texture has zero extent");
            return true;
        }
        if (!textures_->texture(texture_reference(tex_id)).valid()) return refuse_draw(std::string("unknown ") + role + " texture " + std::to_string(tex_id));
        return true;
    };
    for (const TextureDrawOp& op : ops) {
        if (static_cast<std::uint8_t>(op.kind) > static_cast<std::uint8_t>(TextureDrawKind::Stamp)) return refuse_draw("invalid draw op kind");
        if (static_cast<std::uint8_t>(op.blend) > static_cast<std::uint8_t>(TextureBlendMode::Min)) return refuse_draw("invalid blend mode");
        if (static_cast<std::uint8_t>(op.mask_channel) > static_cast<std::uint8_t>(TextureMaskChannel::InvertedRed)) return refuse_draw("invalid mask channel");
        if (!finite4(op.color) || !finite2(op.start) || !finite2(op.end) || !finite4(op.uv_rect) || !std::isfinite(op.radius_start) || !std::isfinite(op.radius_end) || !std::isfinite(op.pressure_start) || !std::isfinite(op.pressure_end) || !std::isfinite(op.hardness) || !std::isfinite(op.rotation_radians))
            return refuse_draw("non-finite floating-point argument in draw op");
        if (op.kind == TextureDrawKind::Brush) {
            if (op.radius_start < 0.0f || op.radius_end < 0.0f || op.pressure_start < 0.0f || op.pressure_end < 0.0f) return refuse_draw("brush radius and pressure must be non-negative");
        } else if (op.kind == TextureDrawKind::Stamp) {
            if (op.source_texture == 0) return refuse_draw("stamp draw requires a source texture");
            if (op.end.x <= 0.0f || op.end.y <= 0.0f) return refuse_draw("stamp size must be positive");
        }
        if (!check_ref(op.source_texture, "source") || !check_ref(op.mask_texture, "mask")) return false;
    }
    return true;
}

bool Renderer::stage_texture_draw(std::uint64_t target, std::span<const TextureDrawOp> ops) {
    JAGE_PROFILE_ZONE("texture-draw-stage", "renderer");
    if (!check_texture_draw(target, ops)) return false;
    if (ops.empty()) return true;
    StagedTextureDraw staged;
    staged.target = target;
    staged.ops.assign(ops.begin(), ops.end());
    staged_texture_draws_.push_back(std::move(staged));
    return true;
}

std::size_t Renderer::staged_texture_draws() const noexcept {
    std::size_t n = 0;
    for (const StagedTextureDraw& d : staged_texture_draws_) if (!d.is_readback) ++n;
    return n;
}

void Renderer::apply_staged_texture_draws() {
    if (texture_readbacks_active_.load(std::memory_order_acquire)) pump_texture_readbacks();
    if (staged_texture_draws_.empty()) return;
    JAGE_PROFILE_ZONE("texture-draws-staged", "renderer");
    std::vector<StagedTextureDraw> ops;
    ops.swap(staged_texture_draws_);
    for (const StagedTextureDraw& d : ops) {
        if (d.is_readback) submit_texture_readback_slot(d.readback_id, d.target, d.x, d.y, d.width, d.height);
        else (void)draw_texture(d.target, d.ops);
    }
}

bool Renderer::texture_draws_staged(std::uint64_t id) const noexcept {
    for (const StagedTextureDraw& d : staged_texture_draws_) {
        if (d.target == id) return true;
        for (const TextureDrawOp& op : d.ops) if (op.source_texture == id || op.mask_texture == id) return true;
    }
    return false;
}

bool Renderer::draw_texture(std::uint64_t target, std::span<const TextureDrawOp> ops) {
    JAGE_PROFILE_ZONE("texture-draw", "renderer");
    apply_staged_texture_draws();
    if (!check_texture_draw(target, ops)) return false;
    RenderTextureSlot* dst_rt = nullptr;
    RuntimeTextureSlot* dst_runtime = nullptr;
    std::uint32_t dst_w = 0, dst_h = 0;
    if (const auto rt_it = render_textures_.find(target); rt_it != render_textures_.end()) {
        dst_rt = &rt_it->second;
        dst_w = dst_rt->width;
        dst_h = dst_rt->height;
    } else {
        dst_runtime = &runtime_textures_.find(target)->second;
        dst_w = dst_runtime->texture.width();
        dst_h = dst_runtime->texture.height();
    }
    if (ops.empty()) return true;

    struct RefTex {
        r::TextureHandle handle;
        r::ResourceState state = r::ResourceState::ShaderRead;
        RenderTextureSlot* rt = nullptr;
        RuntimeTextureSlot* drawn = nullptr;
        bool premultiplied = false;
        std::uint32_t sampler = 0;
    };
    std::map<std::uint64_t, RefTex> refs;
    auto add_ref = [&](std::uint64_t tex_id) {
        if (tex_id == 0 || refs.contains(tex_id)) return;
        if (const auto sit = render_textures_.find(tex_id); sit != render_textures_.end()) {
            refs[tex_id] = RefTex{{}, sit->second.state, &sit->second, nullptr, true, 0};
        } else if (const auto tit = runtime_textures_.find(tex_id); tit != runtime_textures_.end()) {
            refs[tex_id] = RefTex{{}, r::ResourceState::ShaderRead, nullptr, &tit->second, false, 0};
        } else {
            const std::string key = texture_reference(tex_id);
            refs[tex_id] = RefTex{textures_->texture(key), r::ResourceState::ShaderRead, nullptr, nullptr, textures_->premultiplied(key), 0};
        }
    };
    for (const TextureDrawOp& op : ops) {
        add_ref(op.source_texture);
        add_ref(op.mask_texture);
    }

    // Resolve destination handle (lazy recreation for released RenderTexture, promotion for RuntimeTexture).
    r::TextureHandle dst_handle;
    r::ResourceState dst_state = r::ResourceState::Common;
    if (dst_rt != nullptr) {
        if (!dst_rt->texture.valid() && !bind_render_texture(target, dst_rt->width, dst_rt->height)) return refuse_draw("failed to bind released render texture target");
        dst_handle = dst_rt->texture;
        dst_state = dst_rt->state;
    } else {
        if (!promote_runtime_texture(target, *dst_runtime)) return false;
        dst_handle = dst_runtime->gpu_texture;
        dst_state = dst_runtime->state;
    }

    const auto format = device_.texture_desc(dst_handle).format;
    if (!ensure_texture_draw_pipelines(format)) return false;
    // Resolve all referenced source/tip/mask textures and check handle-level alias self-hazards.
    const std::uint32_t default_clamp_sampler = sampler_index(true, false);
    for (auto& [tex_id, ref] : refs) {
        const std::string key = texture_reference(tex_id);
        if (ref.rt != nullptr) {
            if (!ref.rt->texture.valid() && !bind_render_texture(tex_id, ref.rt->width, ref.rt->height)) return refuse_draw("failed to bind released render texture input");
            ref.handle = ref.rt->texture;
            ref.state = ref.rt->state;
            ref.premultiplied = true;
            ref.sampler = textures_->has_sampler_settings(key) ? textures_->material_sampler(textures_->sampler_settings(key), key) : default_clamp_sampler;
        } else if (ref.drawn != nullptr) {
            const bool cpu_dirty = ref.drawn->uploaded_pixels_version != ref.drawn->texture.pixels_version()
                || ref.drawn->gpu_width != ref.drawn->texture.width() || ref.drawn->gpu_height != ref.drawn->texture.height();
            if (ref.drawn->drawable && ref.drawn->gpu_texture.valid() && !cpu_dirty) {
                ref.handle = ref.drawn->gpu_texture;
                ref.state = ref.drawn->state;
                ref.premultiplied = true;
            } else {
                if ((textures_->find(key) == 0 || cpu_dirty) && !apply_texture(tex_id)) return refuse_draw("failed to upload input runtime texture");
                submit_uploads();
                ref.handle = textures_->texture(key);
                ref.state = r::ResourceState::ShaderRead;
                ref.premultiplied = textures_->premultiplied(key);
            }
            ref.sampler = textures_->has_sampler_settings(key) ? textures_->material_sampler(textures_->sampler_settings(key), key) : default_clamp_sampler;
        } else {
            submit_uploads();
            ref.sampler = textures_->has_sampler_settings(key) ? textures_->material_sampler(textures_->sampler_settings(key), key) : default_clamp_sampler;
        }
        if (!ref.handle.valid()) return refuse_draw("input texture has no GPU handle");
        if (ref.handle == dst_handle) return refuse_draw("aliased input texture matches draw target");
    }

    if (!texture_draw_graph_) texture_draw_graph_ = std::make_unique<rg::Graph>(device_);
    rg::Graph& graph = *texture_draw_graph_;
    std::uint64_t last[3];
    for (int q = 0; q < 3; ++q) last[q] = graph.submitted(static_cast<r::QueueType>(q));
    graph.begin();
    for (int q = 0; q < 3; ++q) if (last[q] != 0) graph.wait_for(static_cast<r::QueueType>(q), last[q]);
    wait_for_cameras(graph);

    const rg::TextureId dst_id = graph.import_texture(dst_handle, dst_state, "texture-draw-target");
    std::map<std::uint64_t, rg::TextureId> ref_ids;
    for (const auto& [tex_id, ref] : refs) ref_ids[tex_id] = graph.import_texture(ref.handle, ref.state, "texture-draw-input");

    // Op 0 unclipped, unmasked Replace Clear uses hardware LoadOp::Clear.
    std::size_t first_op = 0;
    rg::PassDesc pass;
    pass.name = "texture-draw";
    rg::PassAttachment color_att;
    color_att.texture = dst_id;
    color_att.store = r::StoreOp::Store;
    if (ops[0].kind == TextureDrawKind::Clear && ops[0].blend == TextureBlendMode::Replace && !ops[0].has_clip && ops[0].mask_texture == 0) {
        color_att.load = r::LoadOp::Clear;
        const float a = std::clamp(ops[0].color.a, 0.0f, 1.0f);
        color_att.clear[0] = ops[0].color.r * a;
        color_att.clear[1] = ops[0].color.g * a;
        color_att.clear[2] = ops[0].color.b * a;
        color_att.clear[3] = a;
        first_op = 1;
    } else {
        color_att.load = r::LoadOp::Load;
    }
    pass.colors = {color_att};
    for (const auto& [tex_id, rg_id] : ref_ids) pass.reads.push_back(rg::ResourceUse{rg_id, rg::Access::ShaderRead});

    std::vector<TextureDrawOp> draw_ops(ops.begin() + static_cast<std::ptrdiff_t>(first_op), ops.end());
    struct ResolvedRef { rg::TextureId rg_id; std::uint32_t sampler; bool premul; };
    std::map<std::uint64_t, ResolvedRef> resolved_map;
    for (const auto& [tex_id, ref] : refs) resolved_map[tex_id] = ResolvedRef{ref_ids[tex_id], ref.sampler, ref.premultiplied};

    pass.execute = [this, dst_w, dst_h, pipelines = texture_draw_pipelines_.at(format), ops_copy = std::move(draw_ops), resolved_map = std::move(resolved_map)](rg::PassContext& ctx) {
        ctx.list.set_viewport(r::Viewport{0, 0, static_cast<float>(dst_w), static_cast<float>(dst_h), 0, 1});
        BindlessWindowTracker windows(ctx.list, nullptr);
        std::uint32_t bound_pipeline = 0xFFFFFFFFu;
        for (const TextureDrawOp& op : ops_copy) {
            if (op.kind == TextureDrawKind::Brush) {
                if (op.radius_start <= 0.0f && op.radius_end <= 0.0f) continue;
                if (op.blend != TextureBlendMode::Replace && op.pressure_start <= 0.0f && op.pressure_end <= 0.0f) continue;
            }
            r::Rect scissor{};
            if (!compute_scissor(op, dst_w, dst_h, scissor)) continue;
            std::uint32_t src_idx = 0, src_samp = 0, mask_idx = 0, mask_samp = 0, tex_flags = 0;
            if (op.source_texture != 0) {
                const auto fit = resolved_map.find(op.source_texture);
                if (fit != resolved_map.end()) {
                    src_idx = device_.bindless_index(ctx.texture(fit->second.rg_id));
                    src_samp = fit->second.sampler;
                    if (fit->second.premul) tex_flags |= 1u;
                }
            }
            if (op.mask_texture != 0) {
                const auto fit = resolved_map.find(op.mask_texture);
                if (fit != resolved_map.end()) {
                    mask_idx = device_.bindless_index(ctx.texture(fit->second.rg_id));
                    mask_samp = fit->second.sampler;
                    if (fit->second.premul) tex_flags |= 2u;
                }
            }
            const std::uint32_t win = place_pair_in_window(*materials_->window_registry(), src_idx, mask_idx);
            windows.use(win);
            const std::uint32_t blend_idx = static_cast<std::uint32_t>(op.blend);
            if (bound_pipeline != blend_idx) {
                ctx.list.set_pipeline(pipelines[blend_idx]);
                bound_pipeline = blend_idx;
            }
            ctx.list.set_scissor(scissor);
            TextureDrawPush push{};
            push.color[0] = op.color.r;
            push.color[1] = op.color.g;
            push.color[2] = op.color.b;
            push.color[3] = op.color.a;
            if (op.kind == TextureDrawKind::Stamp) {
                push.geom0[0] = op.start.x;
                push.geom0[1] = op.start.y;
                push.geom0[2] = 1.0f / op.end.x;
                push.geom0[3] = 1.0f / op.end.y;
                const bool default_uv = op.uv_rect.z == 0.0f && op.uv_rect.w == 0.0f;
                push.geom1[0] = default_uv ? 0.0f : op.uv_rect.x;
                push.geom1[1] = default_uv ? 0.0f : op.uv_rect.y;
                push.geom1[2] = default_uv ? 1.0f : op.uv_rect.z;
                push.geom1[3] = default_uv ? 1.0f : op.uv_rect.w;
            } else {
                push.geom0[0] = op.start.x;
                push.geom0[1] = op.start.y;
                push.geom0[2] = op.end.x;
                push.geom0[3] = op.end.y;
                push.geom1[0] = op.radius_start;
                push.geom1[1] = op.radius_end;
                push.geom1[2] = op.pressure_start;
                push.geom1[3] = op.pressure_end;
            }
            push.geom2[0] = static_cast<float>(dst_w);
            push.geom2[1] = static_cast<float>(dst_h);
            push.geom2[2] = core::detmath::cosf(op.rotation_radians);
            push.geom2[3] = core::detmath::sinf(op.rotation_radians);
            push.params[0] = op.hardness;
            push.tex[0] = src_idx;
            push.tex[1] = src_samp;
            push.tex[2] = mask_idx;
            push.tex[3] = mask_samp;
            push.flags[0] = static_cast<std::uint32_t>(op.kind);
            push.flags[1] = blend_idx;
            push.flags[2] = static_cast<std::uint32_t>(op.mask_channel);
            push.flags[3] = tex_flags;
            ctx.list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&push), sizeof push));
            ctx.list.draw(3, 1, 0, 0);
        }
    };
    (void)graph.add_pass(std::move(pass));
    if (dst_rt != nullptr) record_render_texture_mips(graph, dst_id);
    graph.export_resource(dst_id, r::ResourceState::ShaderRead);
    for (const auto& [tex_id, rg_id] : ref_ids) graph.export_resource(rg_id, r::ResourceState::ShaderRead);
    if (!graph.compile()) return refuse_draw("render graph compile failed");
    graph.execute();

    if (dst_rt != nullptr) {
        dst_rt->state = r::ResourceState::ShaderRead;
        dst_rt->revision = ++draw_revision_;
    } else {
        dst_runtime->state = r::ResourceState::ShaderRead;
        dst_runtime->draw_revision = ++draw_revision_;
    }
    for (auto& [tex_id, ref] : refs) {
        if (ref.rt != nullptr) ref.rt->state = r::ResourceState::ShaderRead;
        else if (ref.drawn != nullptr && ref.drawn->drawable) ref.drawn->state = r::ResourceState::ShaderRead;
    }
    for (int q = 0; q < 3; ++q) {
        const auto qt = static_cast<r::QueueType>(q);
        const std::uint64_t val = graph.submitted(qt);
        if (val != 0) {
            order_after(qt, val);
            camera_submitted_[q] = std::max(camera_submitted_[q], val);
        }
    }
    return true;
}

bool Renderer::clear_texture(std::uint64_t target, const schema::Color& color, std::uint64_t mask_texture, TextureMaskChannel mask_channel, const TextureClipRect* clip, TextureBlendMode blend) {
    const TextureDrawOp op = TextureDrawOp::make_clear(color, mask_texture, mask_channel, clip, blend);
    return draw_texture(target, std::span<const TextureDrawOp>(&op, 1));
}

bool Renderer::draw_brush(std::uint64_t target, const TextureDrawOp& op) {
    TextureDrawOp copy = op;
    copy.kind = TextureDrawKind::Brush;
    return draw_texture(target, std::span<const TextureDrawOp>(&copy, 1));
}

bool Renderer::draw_stroke(std::uint64_t target, std::span<const TextureStrokePoint> points, const schema::Color& color, float hardness, TextureBlendMode blend, std::uint64_t tip_texture, float rotation_radians, std::uint64_t mask_texture, TextureMaskChannel mask_channel, const TextureClipRect* clip) {
    if (points.empty()) return true;
    std::vector<TextureDrawOp> ops;
    if (points.size() == 1) {
        ops.push_back(TextureDrawOp::make_brush(points[0].position, points[0].position, points[0].radius, points[0].radius, points[0].pressure, points[0].pressure, color, hardness, blend, tip_texture, rotation_radians, mask_texture, mask_channel, clip));
    } else {
        ops.reserve(points.size() - 1);
        for (std::size_t i = 0; i + 1 < points.size(); ++i)
            ops.push_back(TextureDrawOp::make_brush(points[i].position, points[i + 1].position, points[i].radius, points[i + 1].radius, points[i].pressure, points[i + 1].pressure, color, hardness, blend, tip_texture, rotation_radians, mask_texture, mask_channel, clip));
    }
    return draw_texture(target, ops);
}

bool Renderer::draw_stamp(std::uint64_t target, const TextureDrawOp& op) {
    TextureDrawOp copy = op;
    copy.kind = TextureDrawKind::Stamp;
    return draw_texture(target, std::span<const TextureDrawOp>(&copy, 1));
}

bool Renderer::read_drawn_texture(std::uint64_t target) {
    apply_staged_texture_draws();
    const auto it = runtime_textures_.find(target);
    if (it == runtime_textures_.end()) return refuse_draw("read_drawn_texture: unknown runtime texture " + std::to_string(target));
    RuntimeTextureSlot& s = it->second;
    if (!s.drawable || !s.gpu_texture.valid()) return true;
    std::vector<float> rgba;
    if (!read_region(s.gpu_texture, s.state, 0, 0, s.gpu_width, s.gpu_height, rgba)) return refuse_draw("read_drawn_texture: GPU readback failed");
    const std::size_t count = static_cast<std::size_t>(s.gpu_width) * s.gpu_height;
    if (s.texture.width() != s.gpu_width || s.texture.height() != s.gpu_height) {
        RuntimeTexture resized(s.gpu_width, s.gpu_height, s.texture.format(), s.texture.linear());
        resized.sampler = s.texture.sampler;
        resized.continue_versions(s.texture);
        s.texture = std::move(resized);
    }
    const bool encode_srgb = s.texture.format() == TextureFormat::RGBA8 && !s.texture.linear();
    std::vector<schema::Color> pixels(count);
    for (std::size_t i = 0; i < count; ++i) {
        const float pr = rgba[i * 4 + 0], pg = rgba[i * 4 + 1], pb = rgba[i * 4 + 2], a = rgba[i * 4 + 3];
        const float sr = a > 1e-6f ? pr / a : 0.0f;
        const float sg = a > 1e-6f ? pg / a : 0.0f;
        const float sb = a > 1e-6f ? pb / a : 0.0f;
        if (encode_srgb) pixels[i] = {linear_to_srgb(std::clamp(sr, 0.0f, 1.0f)), linear_to_srgb(std::clamp(sg, 0.0f, 1.0f)), linear_to_srgb(std::clamp(sb, 0.0f, 1.0f)), std::clamp(a, 0.0f, 1.0f)};
        else pixels[i] = {sr, sg, sb, a};
    }
    if (!s.texture.set_pixels(pixels)) return false;
    s.uploaded_pixels_version = s.texture.pixels_version();
    return true;
}

bool Renderer::check_texture_readback_rect(std::uint64_t target, std::uint32_t x, std::uint32_t y, std::uint32_t width, std::uint32_t height,
                                           std::uint32_t& out_x, std::uint32_t& out_y, std::uint32_t& out_w, std::uint32_t& out_h) const {
    const auto it = runtime_textures_.find(target);
    if (it == runtime_textures_.end()) return refuse_draw("request_texture_readback: unknown runtime texture " + std::to_string(target));
    const RuntimeTextureSlot& s = it->second;
    const std::uint32_t tex_w = (s.drawable && s.gpu_texture.valid()) ? s.gpu_width : s.texture.width();
    const std::uint32_t tex_h = (s.drawable && s.gpu_texture.valid()) ? s.gpu_height : s.texture.height();
    if (tex_w == 0 || tex_h == 0) return refuse_draw("request_texture_readback: runtime texture has zero extent");
    if (width == 0 && height == 0) {
        if (x != 0 || y != 0) return refuse_draw("request_texture_readback: empty rect with non-zero origin");
        out_x = 0; out_y = 0; out_w = tex_w; out_h = tex_h;
        return true;
    }
    if (width == 0 || height == 0) return refuse_draw("request_texture_readback: rect dimensions must be positive");
    if (x > tex_w || y > tex_h || width > tex_w - x || height > tex_h - y) return refuse_draw("request_texture_readback: rect leaves the runtime texture");
    out_x = x; out_y = y; out_w = width; out_h = height;
    return true;
}

std::uint64_t Renderer::allocate_texture_readback_slot(std::uint32_t width, std::uint32_t height) {
    const std::lock_guard lock(texture_readbacks_mutex_);
    if (texture_readbacks_.size() >= kMaxPendingTextureReadbacks) {
        warn_readback_failure("pending queue full (" + std::to_string(kMaxPendingTextureReadbacks) + " max)");
        return 0;
    }
    std::uint64_t id = (g_next_texture_readback_id.fetch_add(1, std::memory_order_relaxed) + 1u) & ~(1ULL << 63);
    if (id == 0) id = (g_next_texture_readback_id.fetch_add(1, std::memory_order_relaxed) + 1u) & ~(1ULL << 63);
    TextureReadbackSlot slot;
    slot.state = TextureReadbackState::Staged;
    slot.width = width;
    slot.height = height;
    texture_readbacks_.emplace(id, std::move(slot));
    texture_readbacks_active_.store(true, std::memory_order_release);
    return id;
}

void Renderer::submit_texture_readback_slot(std::uint64_t request_id, std::uint64_t target, std::uint32_t x, std::uint32_t y, std::uint32_t width, std::uint32_t height) {
    JAGE_PROFILE_ZONE("texture-draw-readback-submit", "renderer");
    const auto fail_slot = [&](const std::string& why) {
        warn_readback_failure(why);
        const std::lock_guard lock(texture_readbacks_mutex_);
        if (const auto r = texture_readbacks_.find(request_id); r != texture_readbacks_.end()) r->second.state = TextureReadbackState::Failed;
    };
    const auto it = runtime_textures_.find(target);
    if (it == runtime_textures_.end()) { fail_slot("runtime texture " + std::to_string(target) + " no longer exists"); return; }
    RuntimeTextureSlot& s = it->second;
    const std::uint32_t tex_w = (s.drawable && s.gpu_texture.valid()) ? s.gpu_width : s.texture.width();
    const std::uint32_t tex_h = (s.drawable && s.gpu_texture.valid()) ? s.gpu_height : s.texture.height();
    if (x > tex_w || y > tex_h || width == 0 || height == 0 || width > tex_w - x || height > tex_h - y) {
        fail_slot("rect no longer fits runtime texture " + std::to_string(target));
        return;
    }
    if (!s.drawable || !s.gpu_texture.valid()) {
        std::vector<std::uint8_t> pixels = s.texture.rgba8_rect(x, y, width, height);
        const std::lock_guard lock(texture_readbacks_mutex_);
        if (const auto r = texture_readbacks_.find(request_id); r != texture_readbacks_.end()) {
            r->second.width = width;
            r->second.height = height;
            r->second.raw_needs_unpack = false;
            r->second.rgba8 = std::move(pixels);
            r->second.state = TextureReadbackState::Ready;
        }
        return;
    }
    if (const std::string lost = device_.lost_reason(); !lost.empty()) { fail_slot("graphics device lost: " + lost); return; }
    const r::Format gpu_fmt = device_.texture_desc(s.gpu_texture).format;
    const std::uint32_t bpp = r::format_bytes_per_block(gpu_fmt);
    const std::uint32_t pitch = r::texture_copy_pitch(width * bpp);
    r::BufferDesc rb;
    rb.size = static_cast<std::uint64_t>(pitch) * height;
    rb.memory = r::MemoryKind::Readback;
    rb.usage = r::BufferUsage::CopyDest;
    rb.name = "texture-draw-readback";
    const r::BufferHandle buffer = device_.create_buffer(rb);
    r::CommandList* cl = device_.create_command_list(r::QueueType::Graphics, "texture-draw-readback");
    if (!buffer.valid() || cl == nullptr) {
        if (cl != nullptr) device_.destroy_command_list(cl);
        if (buffer.valid()) device_.destroy(buffer);
        fail_slot("could not allocate readback buffer or command list");
        return;
    }
    cl->begin();
    const r::TextureBarrier to_copy[] = {{s.gpu_texture, s.state, r::ResourceState::CopySource}};
    cl->barrier(to_copy, {});
    r::TextureRegion region;
    region.x = x; region.y = y; region.width = width; region.height = height;
    cl->copy_texture_to_buffer(s.gpu_texture, region, buffer, 0, pitch);
    const r::TextureBarrier back[] = {{s.gpu_texture, r::ResourceState::CopySource, s.state}};
    cl->barrier(back, {});
    cl->end();
    for (int q = 0; q < 3; ++q)
        if (camera_submitted_[q] != 0 && static_cast<r::QueueType>(q) != r::QueueType::Graphics)
            device_.queue_wait(r::QueueType::Graphics, static_cast<r::QueueType>(q), camera_submitted_[q]);
    const std::uint64_t refused_before = device_.refused_submits();
    const std::uint64_t errors_at_submit = device_.gpu_errors();
    r::CommandList* lists[] = {cl};
    const std::uint64_t fence = device_.submit(r::QueueType::Graphics, lists);
    if (fence != 0) order_after(r::QueueType::Graphics, fence);
    const bool refused_now = device_.refused_submits() != refused_before;
    const std::string lost_now = device_.lost_reason();
    if (refused_now || !lost_now.empty()) {
        device_.destroy_command_list(cl);
        device_.destroy(buffer);
        fail_slot(!lost_now.empty() ? "graphics device lost: " + lost_now : "graphics device refused submission");
        return;
    }
    const TextureFormat tex_fmt = s.texture.format();
    const bool encode_srgb = tex_fmt == TextureFormat::RGBA8 && !s.texture.linear();
    const std::lock_guard lock(texture_readbacks_mutex_);
    if (const auto r = texture_readbacks_.find(request_id); r != texture_readbacks_.end()) {
        TextureReadbackSlot& slot = r->second;
        slot.buffer = buffer;
        slot.cmd = cl;
        slot.fence = fence;
        slot.gpu_errors_at_submit = errors_at_submit;
        slot.refused_at_submit = refused_before;
        slot.width = width;
        slot.height = height;
        slot.pitch = pitch;
        slot.bpp = bpp;
        slot.gpu_format = gpu_fmt;
        slot.tex_format = tex_fmt;
        slot.premultiplied = true;
        slot.encode_srgb = encode_srgb;
        slot.raw_needs_unpack = true;
        slot.state = TextureReadbackState::InFlight;
        texture_readbacks_active_.store(true, std::memory_order_release);
    } else {
        retired_texture_readbacks_.push_back(RetiredTextureReadback{buffer, cl, fence});
        texture_readbacks_active_.store(true, std::memory_order_release);
    }
}

std::uint64_t Renderer::stage_texture_readback(std::uint64_t target, std::uint32_t x, std::uint32_t y, std::uint32_t width, std::uint32_t height) {
    JAGE_PROFILE_ZONE("texture-draw-readback-stage", "renderer");
    std::uint32_t rx = 0, ry = 0, rw = 0, rh = 0;
    if (!check_texture_readback_rect(target, x, y, width, height, rx, ry, rw, rh)) return 0;
    const std::uint64_t id = allocate_texture_readback_slot(rw, rh);
    if (id == 0) return 0;
    StagedTextureDraw staged;
    staged.target = target;
    staged.is_readback = true;
    staged.readback_id = id;
    staged.x = rx;
    staged.y = ry;
    staged.width = rw;
    staged.height = rh;
    staged_texture_draws_.push_back(std::move(staged));
    return id;
}

std::uint64_t Renderer::request_texture_readback(std::uint64_t target, std::uint32_t x, std::uint32_t y, std::uint32_t width, std::uint32_t height) {
    JAGE_PROFILE_ZONE("texture-draw-readback-request", "renderer");
    apply_staged_texture_draws();
    std::uint32_t rx = 0, ry = 0, rw = 0, rh = 0;
    if (!check_texture_readback_rect(target, x, y, width, height, rx, ry, rw, rh)) return 0;
    const std::uint64_t id = allocate_texture_readback_slot(rw, rh);
    if (id == 0) return 0;
    submit_texture_readback_slot(id, target, rx, ry, rw, rh);
    return id;
}

void Renderer::release_retired_readbacks(std::uint64_t done, bool wait_for_gpu) {
    std::vector<RetiredTextureReadback> due;
    {
        const std::lock_guard lock(texture_readbacks_mutex_);
        for (auto it = retired_texture_readbacks_.begin(); it != retired_texture_readbacks_.end();) {
            if (wait_for_gpu || it->fence == 0 || done >= it->fence) {
                due.push_back(*it);
                it = retired_texture_readbacks_.erase(it);
            } else {
                ++it;
            }
        }
    }
    const bool lost = !device_.lost_reason().empty();
    for (RetiredTextureReadback& r : due) {
        if (wait_for_gpu && !lost && r.fence != 0 && device_.completed_value(r::QueueType::Graphics) < r.fence)
            device_.wait(r::QueueType::Graphics, r.fence);
        if (r.cmd != nullptr) device_.destroy_command_list(r.cmd);
        if (r.buffer.valid()) device_.destroy(r.buffer);
    }
}

void Renderer::pump_texture_readbacks() {
    const std::string lost_msg = device_.lost_reason();
    const bool lost = !lost_msg.empty();
    const std::uint64_t refused = device_.refused_submits();
    const std::uint64_t done = device_.completed_value(r::QueueType::Graphics);
    release_retired_readbacks(done, false);

    struct Completed {
        std::uint64_t id = 0;
        r::BufferHandle buffer{};
        r::CommandList* cmd = nullptr;
        std::uint64_t gpu_errors_at_submit = 0;
        std::uint32_t width = 0, height = 0, pitch = 0, bpp = 0;
        bool fail_lost = false;
        bool fail_refused = false;
    };
    std::vector<Completed> ready;
    {
        const std::lock_guard lock(texture_readbacks_mutex_);
        for (auto& [id, slot] : texture_readbacks_) {
            if (slot.state != TextureReadbackState::InFlight) continue;
            const bool slot_refused = refused != slot.refused_at_submit;
            if (!lost && !slot_refused && slot.fence != 0 && done < slot.fence) continue;
            if (!lost && !slot_refused && slot.buffer.valid()) {
                slot.read.ask(device_, slot.buffer);
                if (!slot.read.ready(device_)) continue;
            }
            slot.read.clear();
            Completed c;
            c.id = id;
            c.buffer = slot.buffer;
            c.cmd = slot.cmd;
            c.gpu_errors_at_submit = slot.gpu_errors_at_submit;
            c.width = slot.width;
            c.height = slot.height;
            c.pitch = slot.pitch;
            c.bpp = slot.bpp;
            c.fail_lost = lost;
            c.fail_refused = slot_refused;
            slot.buffer = {};
            slot.cmd = nullptr;
            slot.fence = 0;
            ready.push_back(c);
        }
    }
    for (Completed& c : ready) {
        if (c.cmd != nullptr) device_.destroy_command_list(c.cmd);
        const bool gpu_err = device_.gpu_errors() != c.gpu_errors_at_submit;
        std::vector<std::uint8_t> raw;
        bool ok = !c.fail_lost && !c.fail_refused && !gpu_err && c.buffer.valid();
        if (ok) {
            const void* mapped = device_.map(c.buffer);
            if (mapped != nullptr) raw = copy_packed_readback_rows(mapped, c.width, c.height, c.pitch, c.bpp);
            else ok = false;
            device_.unmap(c.buffer);
        }
        if (c.buffer.valid()) device_.destroy(c.buffer);
        if (!ok) {
            if (c.fail_lost) warn_readback_failure("graphics device lost: " + lost_msg);
            else if (c.fail_refused) warn_readback_failure("graphics device refused submission while readback was in flight");
            else if (gpu_err) warn_readback_failure("graphics device reported a GPU error before readback completed");
            else warn_readback_failure("could not map readback buffer");
        }
        const std::lock_guard lock(texture_readbacks_mutex_);
        if (const auto it = texture_readbacks_.find(c.id); it != texture_readbacks_.end()) {
            if (ok) {
                it->second.rgba8 = std::move(raw);
                it->second.state = TextureReadbackState::Ready;
            } else {
                it->second.state = TextureReadbackState::Failed;
            }
        }
    }
    const std::lock_guard lock(texture_readbacks_mutex_);
    bool any_active = !retired_texture_readbacks_.empty();
    for (const auto& [id, slot] : texture_readbacks_) {
        if (slot.state == TextureReadbackState::InFlight || slot.state == TextureReadbackState::Staged) { any_active = true; break; }
    }
    texture_readbacks_active_.store(any_active, std::memory_order_release);
}

std::int32_t Renderer::take_texture_readback(std::uint64_t request, std::uint32_t& out_width, std::uint32_t& out_height, std::vector<std::uint8_t>& out_rgba8) {
    out_width = 0; out_height = 0; out_rgba8.clear();
    if (request == 0) return -1;
    std::vector<std::uint8_t> raw;
    std::uint32_t w = 0, h = 0;
    r::Format gpu_fmt = r::Format::RGBA16Float;
    TextureFormat tex_fmt = TextureFormat::RGBA8;
    bool premul = false, srgb = false, needs_unpack = false, ok = false;
    {
        const std::lock_guard lock(texture_readbacks_mutex_);
        const auto it = texture_readbacks_.find(request);
        if (it == texture_readbacks_.end()) return -1;
        if (it->second.state == TextureReadbackState::Staged || it->second.state == TextureReadbackState::InFlight) return 0;
        ok = it->second.state == TextureReadbackState::Ready;
        if (ok) {
            w = it->second.width;
            h = it->second.height;
            gpu_fmt = it->second.gpu_format;
            tex_fmt = it->second.tex_format;
            premul = it->second.premultiplied;
            srgb = it->second.encode_srgb;
            needs_unpack = it->second.raw_needs_unpack;
            raw = std::move(it->second.rgba8);
        }
        texture_readbacks_.erase(it);
    }
    if (!ok) return -1;
    out_width = w;
    out_height = h;
    out_rgba8 = needs_unpack ? unpack_gpu_readback_rgba8(raw, w, h, gpu_fmt, tex_fmt, premul, srgb) : std::move(raw);
    return 1;
}

std::int32_t Renderer::poll_texture_readback(std::uint64_t request, std::uint32_t& out_width, std::uint32_t& out_height, std::vector<std::uint8_t>& out_rgba8) {
    if (texture_readbacks_active_.load(std::memory_order_acquire)) pump_texture_readbacks();
    return take_texture_readback(request, out_width, out_height, out_rgba8);
}

void Renderer::clear_texture_readbacks(bool wait_for_gpu) {
    staged_texture_draws_.erase(
        std::remove_if(staged_texture_draws_.begin(), staged_texture_draws_.end(), [](const StagedTextureDraw& d) { return d.is_readback; }),
        staged_texture_draws_.end());
    {
        const std::lock_guard lock(texture_readbacks_mutex_);
        for (auto& [id, slot] : texture_readbacks_) {
            if (slot.cmd != nullptr || slot.buffer.valid())
                retired_texture_readbacks_.push_back(RetiredTextureReadback{slot.buffer, slot.cmd, slot.fence});
        }
        texture_readbacks_.clear();
    }
    const std::uint64_t done = device_.completed_value(r::QueueType::Graphics);
    release_retired_readbacks(done, wait_for_gpu);
    const std::lock_guard lock(texture_readbacks_mutex_);
    texture_readbacks_active_.store(!retired_texture_readbacks_.empty(), std::memory_order_release);
}

std::size_t Renderer::pending_texture_readbacks() const noexcept {
    const std::lock_guard lock(texture_readbacks_mutex_);
    return texture_readbacks_.size();
}

core::json::Value texture_formats_json() {
    core::json::Array formats;
    for (const auto& layout : texture_layouts) {
        core::json::Object row;
        row.emplace_back("format", std::string(layout.name));
        row.emplace_back("bytes_per_texel", static_cast<std::int64_t>(layout.bytes));
        row.emplace_back("channels", static_cast<std::int64_t>(layout.channels));
        formats.emplace_back(std::move(row));
    }
    return core::json::Value(std::move(formats));
}

bool render_texture_info(std::string_view file, core::json::Value& info, std::string& error) {
    std::uint32_t width = 0, height = 0;
    TextureFormat format{};
    const bool stored = file.ends_with(".texture");
    if (stored) {
        assets::TextureFile head;
        if (!assets::read_texture_file_header(file, head, error)) return false;
        if (head.kind != assets::TextureFile::Kind::Texture2D) { error = "expected a 2D texture"; return false; }
        width = head.width;
        height = head.height;
        format = head.texel_format();
    } else {
        std::string text;
        core::json::ParseError pe;
        core::json::Value asset;
        if (file.empty() || !platform::read_text(file, text) || !core::json::parse(text, asset, pe)) {
            error = "cannot read render texture JSON";
            return false;
        }
        if (!parse_render_texture_asset(asset, width, height, error, &format)) return false;
    }
    const auto layout = texture_layout(format);
    core::json::Object row;
    row.emplace_back("width", static_cast<std::int64_t>(width));
    row.emplace_back("height", static_cast<std::int64_t>(height));
    row.emplace_back("format", std::string(layout.name));
    const auto bytes = !stored && layout.channels == 4 ? 8u : layout.bytes;
    row.emplace_back(stored ? "bytes_per_texel" : "target_bytes_per_texel", static_cast<std::int64_t>(bytes));
    row.emplace_back(stored ? "texel_bytes" : "target_bytes", static_cast<std::int64_t>(width) * height * bytes);
    row.emplace_back("summary", std::to_string(width) + " x " + std::to_string(height) + " " + std::string(layout.name) +
        ", " + std::to_string(bytes) + " bytes per texel before device fallback");
    info = core::json::Value(std::move(row));
    return true;
}

core::json::Value texture_draw_api_json() {
    auto arr = [](std::initializer_list<const char*> items) {
        core::json::Array a;
        for (const char* s : items) a.emplace_back(std::string(s));
        return core::json::Value(std::move(a));
    };
    core::json::Object o;
    o.emplace_back("formats", texture_formats_json());
    o.emplace_back("operations", arr({"clear", "brush", "stamp"}));
    o.emplace_back("blend_modes", arr({"alpha", "additive", "erase", "max", "multiply", "replace", "min"}));
    o.emplace_back("mask_channels", arr({"alpha", "red", "luma", "inverted_alpha", "inverted_red"}));
    o.emplace_back("targets", arr({"RuntimeTexture", "RenderTexture"}));
    o.emplace_back("abi_functions", arr({"texture_draw", "texture_readback", "texture_readback_request", "texture_readback_poll"}));
    o.emplace_back("csharp_types", arr({"TextureBlendMode", "TextureMaskChannel", "TextureClipRect", "TextureStrokePoint", "TextureBrush", "TextureStamp", "TextureDrawOp", "TextureDraw", "TextureDrawBatch", "TextureReadbackRequest", "TextureReadbackAwaiter"}));
    o.emplace_back("scenes", arr({"brush", "max", "min", "mask", "stamp", "clip"}));
    return core::json::Value(std::move(o));
}

namespace {

int cmd_texture(std::span<const std::string_view> args) {
    const bool json = !args.empty() && args.back() == "--json";
    if (json) args = args.first(args.size() - 1);
    if (args.size() == 1 && args[0] == "formats") {
        if (json) std::printf("%s\n", core::json::write(texture_formats_json()).c_str());
        else for (const auto& f : texture_layouts) std::printf("%s %u bytes per texel\n", f.name.data(), f.bytes);
        return 0;
    }
    if (args.size() == 2 && args[0] == "info") {
        core::json::Value info;
        std::string error;
        if (!render_texture_info(args[1], info, error)) { std::printf("%s\n", error.c_str()); return 1; }
        std::printf("%s\n", json ? core::json::write(info).c_str() : info.find("summary")->as_string().c_str());
        return 0;
    }
    std::printf("usage: jage texture formats | info <file> [--json]\n");
    return 2;
}

int cmd_texture_draw(std::span<const std::string_view> args) {
    if (const auto part = core::command_part("texture-draw", args)) return part(args);
    if (args.empty()) {
        std::printf("usage: jage texture-draw api [--json]\n");
        return 2;
    }
    if (args[0] == "api") {
        bool as_json = false;
        for (std::size_t i = 1; i < args.size(); ++i) if (args[i] == "--json") as_json = true;
        if (as_json) {
            std::printf("%s\n", core::json::write(texture_draw_api_json()).c_str());
            return 0;
        }
        std::printf("operations: clear, brush, stamp\n"
                    "blend_modes: alpha, additive, erase, max, multiply, replace, min\n"
                    "mask_channels: alpha, red, luma, inverted_alpha, inverted_red\n"
                    "targets: RuntimeTexture, RenderTexture\n"
                    "abi: texture_draw, texture_readback\n"
                    "csharp: TextureDraw, TextureDrawBatch, TextureBrush, TextureStamp, TextureClipRect, TextureStrokePoint, TextureDrawOp, TextureBlendMode, TextureMaskChannel\n");
        return 0;
    }
    return 2;
}
}  // namespace

}  // namespace jage::renderer

JAGE_COMMAND("texture", "renderer", "list packed runtime formats or inspect a 2D texture or render texture asset", "formats | info <file> [--json]", &jage::renderer::cmd_texture, None, {.flags = "json"});
JAGE_COMMAND("texture-draw", "renderer",
             "list the draw-into-texture API", "api [--json]",
             &jage::renderer::cmd_texture_draw, None,
             {.flags = "json"});
