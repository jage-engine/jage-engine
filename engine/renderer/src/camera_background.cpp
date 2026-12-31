// source: own, manual 15 "Camera background"

// The camera background (manual 15, "Camera background"): the first draw of the frame's first forward pass.
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <functional>
#include <span>
#include <string>

#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/renderer/renderer.hpp"
#include "shader_internal.hpp"

namespace jage::renderer {
namespace r = rhi;
namespace rg = rendergraph;

namespace {
std::atomic<CameraBackgroundSource> g_background_source{nullptr};
std::atomic<LightScaleSource> g_light_source{nullptr};

struct BackgroundPush {
    std::uint32_t source = 0, sampler = 0, pad0 = 0, pad1 = 0;
    float uv[8] = {};
};
static_assert(sizeof(BackgroundPush) == 48);
}  // namespace

CameraBackgroundSource register_camera_background_source(CameraBackgroundSource source) { return g_background_source.exchange(source); }
void register_light_scale_source(LightScaleSource source) { g_light_source.store(source); }

bool Renderer::camera_background_given(ecs::World& world, std::uint64_t camera) {
    const CameraBackgroundSource source = g_background_source.load();
    CameraBackground bg;
    return source != nullptr && source(world, ecs::Entity::from_id(camera), bg) && bg.width > 0 && bg.height > 0;
}

void Renderer::prepare_light_scale(ecs::World& world) {
    light_scale_ = {};
    const LightScaleSource source = g_light_source.load();
    LightScale s;
    if (source == nullptr || capturing_ || secondary_ || !source(world, ecs::Entity::from_id(camera_.entity), s)) return;
    for (float& c : s.rgb) c = std::isfinite(c) ? std::clamp(c, 0.0f, 64.0f) : 1.0f;
    s.on = true;
    light_scale_ = s;
}

void Renderer::release_camera_background() {
    background_.external = {};
    if (!background_.imported) return;
    device_.release_external_images();
    background_.imported = false;
    ++background_stats_.releases;
}

// The uploaded image's pipeline in the forward pass's layout: the colour takes it, velocity and linear depth keep their clear.
r::PipelineHandle Renderer::background_pipeline(std::uint32_t samples) { return background_pipeline(samples, device_.capabilities().independent_blend ? forward_form_ : kFormColor, !frame_scene_hdr_); }

r::PipelineHandle Renderer::background_pipeline(std::uint32_t samples, std::uint8_t form, bool ldr) {
    const std::uint8_t eff_form = ldr ? kFormColor : form;
    if (!device_.capabilities().independent_blend && eff_form != kFormColor) return {};
    const std::tuple<std::uint32_t, std::uint8_t, bool> key{samples, eff_form, ldr};
    const auto it = background_pipelines_.find(key);
    if (it != background_pipelines_.end()) {
        if (!it->second.valid() && warming_) if (const auto p = pending_background_.find(key); p != pending_background_.end() && take_made(p->second, it->second)) pending_background_.erase(p);
        return it->second;
    }
    if (pipeline_maker_ != nullptr && !warming_ && !capture_waits()) return {};
    std::string error;
    if (!background_vs_) {
        auto vs = std::make_unique<Shader>(), fs = std::make_unique<Shader>();
        if (!build_shader(device_, fullscreen_vertex_file("camera_background.slang"), "vsMain", r::ShaderStage::Vertex, *vs, error) ||
            !build_shader(device_, "camera_background.slang", "fsBackground", r::ShaderStage::Fragment, *fs, error)) {
            core::emit(core::Severity::Error, "renderer", "camera background: " + error);
            return background_pipelines_[key] = {};
        }
        background_vs_ = std::move(vs);
        background_fs_ = std::move(fs);
    }
    r::GraphicsPipelineDesc pd;
    pd.vertex = background_vs_->object.get();
    pd.fragment = background_fs_->object.get();
    pd.raster.cull = r::CullMode::None;
    pd.color_count = eff_form == kFormMotion ? 3 : eff_form == kFormDepth ? 2 : 1;
    pd.color_formats[0] = ldr ? r::Format::RGBA8Srgb : r::Format::RGBA16Float;
    pd.color_formats[1] = eff_form == kFormDepth ? r::Format::R32Float : motion_format(samples);
    pd.color_formats[2] = r::Format::R32Float;
    pd.blend[1].write_mask = pd.blend[2].write_mask = 0;
    pd.depth_format = scene_depth_format();
    pd.depth.test = false;
    pd.depth.write = false;
    pd.samples = samples;
    pd.name = "renderer-camera-background";
    const r::PipelineHandle p = make_pipeline(pd, pd.name, pending_background_[key]);
    if (pending_background_[key] == nullptr) pending_background_.erase(key);
    return background_pipelines_[key] = p;
}

Renderer::BackgroundDraw Renderer::prepare_camera_background(ecs::World& world, rg::Graph& graph, std::uint32_t samples) {
    JAGE_PROFILE_ZONE("camera-background", "renderer");
    BackgroundDraw draw;
    const CameraBackgroundSource source = g_background_source.load();
    CameraBackground bg;
    const bool given = source != nullptr && source(world, ecs::Entity::from_id(camera_.entity), bg) && bg.width > 0 && bg.height > 0 &&
                       (bg.platform_image != nullptr || bg.luminance.size() >= static_cast<std::size_t>(bg.width) * bg.height);
    if (!given) {
        release_camera_background();
        return draw;
    }
    if (bg.epoch != background_.epoch) {
        release_camera_background();
        background_.epoch = bg.epoch;
    }
    draw.uv = bg.uv;
    if (bg.platform_image != nullptr) {
        // the device's path: the camera buffer itself, sampled through its conversion inside the forward pass
        if (!device_.supports_external_images()) {
            core::emit(core::Severity::Error, "renderer", "camera background: the device imports no external frame images (" + std::string(r::backend_name(device_.capabilities().backend)) + ")");
            return draw;
        }
        r::ExternalImageInfo info;
        const r::TextureHandle image = device_.import_external_image(bg.platform_image, info);
        if (!image.valid()) return draw;
        background_.imported = true;
        background_stats_.image = info;
        if (bg.image != background_.image) ++background_stats_.converted;
        background_.image = bg.image;
        background_.external = image;
        draw.external = image;
    } else {
        if (!background_.texture.valid() || background_.width != bg.width || background_.height != bg.height) {
            if (background_.texture.valid()) device_.destroy(background_.texture);
            r::TextureDesc d;
            d.width = bg.width;
            d.height = bg.height;
            d.format = r::Format::RGBA8Srgb;
            d.usage = r::TextureUsage::Sampled | r::TextureUsage::Bindless | r::TextureUsage::CopyDest;
            d.name = "camera-background";
            background_ = BackgroundTarget{device_.create_texture(d), r::ResourceState::Common, bg.width, bg.height, 0, background_.epoch, background_.imported, false, {}};
            if (!background_.texture.valid()) return draw;
        }
        const bool warming = warming_;
        warming_ = true;
        draw.pipeline = background_pipeline(samples);
        if (const auto made = background_pipelines_.find({samples, kFormColor, !frame_scene_hdr_}); !draw.pipeline.valid() && forward_form_ != kFormColor && made != background_pipelines_.end() && made->second.valid()) {
            draw.pipeline = made->second;
            draw.colour_only = true;
        }
        warming_ = warming;
        draw.sampler = sampler_index(true, false);
        if (!draw.pipeline.valid()) return draw;
        draw.target = graph.import_texture(background_.texture, background_.state, "camera-background");
        if (bg.image != background_.image || !background_.written) {
            // the luminance as grey RGBA rows at the copy pitch
            const std::uint32_t pitch = r::texture_copy_pitch(bg.width * 4);
            background_rgba_.assign(static_cast<std::size_t>(pitch) * bg.height, 255);
            for (std::uint32_t y = 0; y < bg.height; ++y) {
                std::uint8_t* row = background_rgba_.data() + static_cast<std::size_t>(y) * pitch;
                for (std::uint32_t x = 0; x < bg.width; ++x) row[x * 4] = row[x * 4 + 1] = row[x * 4 + 2] = bg.luminance[static_cast<std::size_t>(y) * bg.width + x];
            }
            const r::BufferHandle staging = frame_buffer(background_rgba_, r::BufferUsage::CopySource, "camera-background-upload");
            rg::PassDesc p;
            p.name = "camera-background-upload";
            p.queue = r::QueueType::Copy;
            p.writes = {rg::ResourceUse{draw.target, rg::Access::CopyDest}};
            const rg::TextureId target = draw.target;
            p.execute = [staging, target, pitch](rg::PassContext& ctx) { ctx.list.copy_buffer_to_texture(staging, 0, pitch, ctx.texture(target), r::TextureRegion{}); };
            (void)graph.add_pass(std::move(p));
            ++background_stats_.uploaded;
            background_.written = true;
            background_.image = bg.image;
        }
        graph.export_resource(draw.target, r::ResourceState::ShaderRead);
        background_.state = r::ResourceState::ShaderRead;
    }
    draw.on = true;
    ++background_stats_.frames;
    background_stats_.last_image = bg.image;
    background_stats_.width = bg.width;
    background_stats_.height = bg.height;
    return draw;
}

void Renderer::draw_camera_background(rg::PassContext& ctx, const BackgroundDraw& bg) {
    if (bg.external.valid()) {
        (void)ctx.list.draw_external_image(bg.external, std::span<const float, 8>(bg.uv));
        return;
    }
    BackgroundPush push;
    push.source = device_.bindless_index(ctx.texture(bg.target));
    push.sampler = bg.sampler;
    std::copy(bg.uv.begin(), bg.uv.end(), push.uv);
    ctx.list.set_pipeline(bg.pipeline);
    ctx.list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&push), sizeof push));
    ctx.list.draw(3, 1, 0, 0);
}

}  // namespace jage::renderer

namespace jage::renderer {
namespace {
bool holds_encoded_bytes(r::Format f) noexcept { return f == r::Format::RGBA8Unorm || f == r::Format::BGRA8Unorm; }
}  // namespace

void Renderer::prepare_frame_background(r::Format format) {
    device_.prepare_external_image_draw(format, 1);
    std::string error;
    if (fullscreen_program("camera_background.slang", holds_encoded_bytes(format) ? "fsBackgroundEncoded" : "fsBackground", format, 1, Blend::None, error) == nullptr)
        core::emit(core::Severity::Error, "renderer", "camera background into the frame's target: " + error);
}

std::function<void(rg::PassContext&)> Renderer::frame_background(rg::PassDesc& pass, r::Format format) {
    const BackgroundDraw bg = deferred_background_;
    if (!bg.on) return {};
    if (bg.target.valid()) pass.reads.push_back(rg::ResourceUse{bg.target, rg::Access::ShaderRead});
    if (bg.external.valid()) {
        const r::TextureHandle image = bg.external;
        pass.prologue = [image](rg::PassContext& ctx) { (void)ctx.list.acquire_external_image(image); };
        pass.epilogue = [image](rg::PassContext& ctx) { ctx.list.release_external_image(image); };
        return [image, uv = bg.uv](rg::PassContext& ctx) { (void)ctx.list.draw_external_image(image, std::span<const float, 8>(uv)); };
    }
    std::string error;
    const PostProgram* program = fullscreen_program("camera_background.slang", holds_encoded_bytes(format) ? "fsBackgroundEncoded" : "fsBackground", format, 1, Blend::None, error);
    if (program == nullptr) { core::emit(core::Severity::Error, "renderer", "camera background into the frame's target: " + error); return {}; }
    const r::PipelineHandle pipeline = program->pipeline();
    return [this, bg, pipeline](rg::PassContext& ctx) {
        BackgroundPush push;
        push.source = device_.bindless_index(ctx.texture(bg.target));
        push.sampler = bg.sampler;
        std::copy(bg.uv.begin(), bg.uv.end(), push.uv);
        ctx.list.set_pipeline(pipeline);
        ctx.list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&push), sizeof push));
        ctx.list.draw(3, 1, 0, 0);
    };
}

}  // namespace jage::renderer
