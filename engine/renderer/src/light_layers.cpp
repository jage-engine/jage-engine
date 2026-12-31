// source: own, manual 15 "Light cookies"

// The texture arrays the lamps' cookies and IES profiles are read from (manual 15, "Light cookies"): a layer per texture in use, drawn from that texture.
#include <algorithm>
#include <bit>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "shader_internal.hpp"
#include "jage/assets/light_profile.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/renderer/light_functions.hpp"
#include "jage/renderer/renderer.hpp"

namespace jage::renderer {
namespace r = rhi;
namespace rg = rendergraph;

namespace {
constexpr const char* kShader = "light_layer.slang";
constexpr const char* kEntry = "fsLightLayer";
constexpr std::uint64_t kLayerKept = 64;  // cameras drawn since its last use after which a layer is free
constexpr std::uint64_t kNeverDrawn = ~0ull;  // a source revision no texture has
constexpr std::uint32_t kMostReads = 16;  // a texel's reads along a side, where the source has no level small enough

// LightLayerPush in light_layer.slang
struct Push {
    std::uint32_t source, sampler, across, down;
    float width, height, level, pad;
};
static_assert(sizeof(Push) == 32, "Push mirrors LightLayerPush");

std::uint64_t bytes_of(const LightArrayShape& s, std::uint64_t texel) noexcept {
    std::uint64_t texels = 0;
    for (std::uint32_t l = 0; l < s.levels; ++l) texels += static_cast<std::uint64_t>(std::max(1u, s.width >> l)) * std::max(1u, s.height >> l);
    return texels * s.layers * texel;
}
LightArrayShape cookie_shape(std::uint32_t side, std::uint32_t layers) noexcept { return {side, side, static_cast<std::uint32_t>(std::bit_width(side)), layers}; }
std::uint32_t layers_for(std::uint32_t count) noexcept { return std::min(std::bit_ceil(std::clamp(count, 1u, kLightArrayLayers)), kLightArrayLayers); }
}  // namespace

LightArrayShape light_cookie_shape(std::uint32_t longest, std::uint32_t count) noexcept {
    LightArrayShape s = cookie_shape(std::bit_ceil(std::clamp(longest, 1u, kLightCookieMaxSide)), layers_for(count));
    while (s.width > 1 && bytes_of(s, 1) > kLightArrayBytes) s = cookie_shape(s.width / 2, s.layers);
    return s;
}

LightArrayShape light_profile_shape(std::uint32_t columns, std::uint32_t count) noexcept {
    LightArrayShape s{columns > 1 ? assets::kLightProfileColumns : 1u, assets::kLightProfileRows, 1, layers_for(count)};
    while (s.layers > 1 && bytes_of(s, 2) > kLightArrayBytes) s.layers /= 2;
    return s;
}

std::uint32_t light_layer_first_level(std::uint32_t side, std::uint32_t longest) noexcept {
    const std::uint32_t own = std::bit_ceil(std::max(longest, 1u));
    return own < side ? static_cast<std::uint32_t>(std::countr_zero(side) - std::countr_zero(own)) : 0u;
}

LightLevelRead light_level_read(std::uint32_t source_width, std::uint32_t source_height, std::uint32_t source_levels, std::uint32_t width, std::uint32_t height) noexcept {
    LightLevelRead out;
    const auto side = [](std::uint32_t whole, std::uint32_t level) { return std::max(1u, whole >> level); };
    while (out.level + 1 < source_levels && side(source_width, out.level + 1) >= width && side(source_height, out.level + 1) >= height) ++out.level;
    const std::uint32_t w = side(source_width, out.level), h = side(source_height, out.level);
    out.across = std::clamp((w + width - 1) / width, 1u, kMostReads);
    out.down = std::clamp((h + height - 1) / height, 1u, kMostReads);
    out.exact = (w == width || w == 1) && (h == height || h == 1);
    return out;
}

bool Renderer::light_layers_ready() {
    if (!light_layers_) light_layers_ = std::make_unique<LightLayers>();
    LightLayers& s = *light_layers_;
    if (s.pipelines[1].valid()) return true;
    if (s.failed) return false;
    std::string error;
    bool ok = build_shader(device_, fullscreen_vertex_file(kShader), "vsMain", r::ShaderStage::Vertex, s.vs, error) && build_shader(device_, kShader, kEntry, r::ShaderStage::Fragment, s.fs, error);
    for (int i = 0; i < 2 && ok; ++i) {
        r::GraphicsPipelineDesc pd;
        pd.vertex = s.vs.object.get();
        pd.fragment = s.fs.object.get();
        pd.raster.cull = r::CullMode::None;
        pd.color_formats[0] = i == 0 ? r::Format::R8Unorm : r::Format::R16Float;
        pd.depth_format = r::Format::Unknown;
        pd.samples = 1;
        pd.name = i == 0 ? "light-cookie-layer" : "light-profile-layer";
        s.pipelines[i] = device_.create_graphics_pipeline(pd);
        ok = s.pipelines[i].valid();
        if (!ok) error = std::string(pd.name) + " did not build";
    }
    s.failed = !ok;
    if (!ok) core::emit(core::Severity::Error, "renderer", "the lamps' cookies and IES profiles do not draw: " + error);
    return ok;
}

void Renderer::ask_light_layers() {
    if (light_functions_capable(device_)) (void)ask_fullscreen(kShader, kEntry);
}

std::uint32_t Renderer::want_light_layer(LightArray& a, const LightSource& source) {
    if (source.index == 0) return kNoLightLayer;
    for (std::size_t i = 0; i < a.wanted.size(); ++i) if (a.wanted[i].index == source.index) return static_cast<std::uint32_t>(i);
    a.wanted.push_back(source);
    return static_cast<std::uint32_t>(a.wanted.size() - 1);
}

// Gives each wanted texture its layer; the array grows to what the lights of the last cameras use.
void Renderer::settle_light_layers(LightArray& a, bool cookies, std::uint64_t serial) {
    using LightSlot = LightArray::Slot;
    a.layers.assign(a.wanted.size(), kNoLightLayer);
    if (a.wanted.empty()) return;
    const auto kept = [serial](const LightSlot& s) { return s.used != 0 && serial - s.used <= kLayerKept; };
    const auto find = [&a](const LightSource& w) { return std::ranges::find_if(a.slots, [&w](const LightSlot& s) { return s.used != 0 && s.source.index == w.index; }); };
    std::uint32_t count = 0, longest = 1;
    const auto measure = [&](const LightSource& s) { ++count; longest = std::max(longest, cookies ? std::max(s.width, s.height) : s.width); };
    for (const LightSlot& s : a.slots) if (kept(s) && std::ranges::none_of(a.wanted, [&s](const LightSource& w) { return w.index == s.source.index; })) measure(s.source);
    for (const LightSource& w : a.wanted) measure(w);
    LightArrayShape shape = cookies ? light_cookie_shape(longest, count) : light_profile_shape(longest, count);
    shape.layers = std::min(shape.layers, device_.capabilities().max_texture_layers);
    if (!a.refused && (!a.texture.valid() || shape.layers > a.shape.layers || shape.width > a.shape.width)) {
        r::TextureDesc td;
        td.type = r::TextureType::Texture2DArray;
        td.width = shape.width; td.height = shape.height;
        td.mips = shape.levels; td.layers = shape.layers;
        td.format = cookies ? r::Format::R8Unorm : r::Format::R16Float;
        td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::Bindless;
        td.residency = r::BindlessResidency::Global;
        td.name = cookies ? "light-cookies" : "light-profiles";
        const r::TextureHandle made = device_.create_texture(td);
        const std::uint32_t index = made.valid() ? device_.bindless_index(made) : r::kInvalidBindless;
        if (index == r::kInvalidBindless || index > 0xFFFFu) {
            if (made.valid()) device_.destroy(made);
            core::emit(core::Severity::Error, "renderer", std::string(td.name) + ": no texture of " + std::to_string(shape.width) + " x " + std::to_string(shape.height) + " x " + std::to_string(shape.layers) + "; their lamps shine plain");
            a.refused = true;
        } else {
            if (a.texture.valid()) device_.destroy(a.texture);
            a.texture = made; a.index = index; a.shape = shape;
            a.state = r::ResourceState::Common;
            std::erase_if(a.slots, [&](const LightSlot& s) { return !kept(s); });
            a.slots.resize(shape.layers);
            for (LightSlot& s : a.slots) { s.due = false; s.source.revision = kNeverDrawn; }  // the new array holds nothing yet
        }
    }
    if (!a.texture.valid()) return;
    for (LightSlot& s : a.slots) if (std::ranges::any_of(a.wanted, [&s](const LightSource& w) { return s.used != 0 && w.index == s.source.index; })) s.used = serial;
    for (std::size_t i = 0; i < a.wanted.size(); ++i) {
        const LightSource& w = a.wanted[i];
        auto at = find(w);
        if (at == a.slots.end()) {
            at = std::ranges::min_element(a.slots, {}, &LightSlot::used);
            if (at->used == serial) continue;  // every layer is this camera's: the lamp shines without this texture
            *at = LightSlot{};
            at->source.revision = kNeverDrawn;
        }
        // an index keeps its layer; another texture behind it (a level streamed in, a slot used again) is drawn anew
        at->due = at->due || w.live || at->source.revision != w.revision || at->source.texture != w.texture;
        at->source = w;
        at->used = serial;
        a.layers[i] = static_cast<std::uint32_t>(at - a.slots.begin());
    }
}

// The layers that changed, a pass a level: before every pass of the camera that reads them.
void Renderer::add_light_layer_passes(rg::Graph& graph) {
    light_layer_reads_.clear();
    if (!light_layers_) return;
    LightLayers& s = *light_layers_;
    for (LightArray* const a : {&s.cookies, &s.profiles}) {
        if (!a->texture.valid() || a->wanted.empty()) continue;
        const bool cookies = a == &s.cookies;
        const rg::TextureId target = graph.import_texture(a->texture, a->state, cookies ? "light-cookies" : "light-profiles");
        for (std::size_t i = 0; i < a->slots.size(); ++i) {
            LightArray::Slot& slot = a->slots[i];
            if (!std::exchange(slot.due, false)) continue;
            const LightSource& from = slot.source;
            for (std::uint32_t level = cookies ? light_layer_first_level(a->shape.width, std::max(from.width, from.height)) : 0u; level < a->shape.levels; ++level) {
                const std::uint32_t width = std::max(1u, a->shape.width >> level), height = std::max(1u, a->shape.height >> level);
                const LightLevelRead read = light_level_read(from.width, from.height, from.levels, width, height);
                const Push push{from.index, sampler_index(!read.exact, false), read.across, read.down, static_cast<float>(width), static_cast<float>(height), static_cast<float>(read.level), 0};
                rg::PassDesc p;
                p.name = cookies ? "light-cookie-layer" : "light-profile-layer";
                rg::PassAttachment c;
                c.texture = target;
                c.load = r::LoadOp::DontCare;
                c.mip = level;
                c.layer = static_cast<std::uint32_t>(i);
                p.colors = {c};
                p.execute = [pipeline = s.pipelines[cookies ? 0 : 1], push, width, height](rg::PassContext& ctx) {
                    ctx.list.set_viewport(r::Viewport{0, 0, static_cast<float>(width), static_cast<float>(height), 0, 1});
                    ctx.list.set_scissor(r::Rect{0, 0, width, height});
                    ctx.list.set_pipeline(pipeline);
                    ctx.list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&push), sizeof push));
                    ctx.list.draw(3, 1, 0, 0);
                };
                (void)graph.add_pass(std::move(p));
            }
            ++stats_.light_layers_drawn;
        }
        graph.export_resource(target, r::ResourceState::ShaderRead);
        a->state = r::ResourceState::ShaderRead;
        light_layer_reads_.push_back(rg::ResourceUse{target, rg::Access::ShaderRead});
    }
}

void Renderer::drop_light_arrays() {
    if (!light_layers_) return;
    for (LightArray* const a : {&light_layers_->cookies, &light_layers_->profiles}) {
        if (a->texture.valid()) device_.destroy(a->texture);
        *a = LightArray{};
    }
}

void Renderer::release_light_layers() {
    if (!light_layers_) return;
    drop_light_arrays();
    for (const r::PipelineHandle p : light_layers_->pipelines) if (p.valid()) device_.destroy(p);
    light_layers_.reset();
}

}  // namespace jage::renderer
