#pragma once
#include <array>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "jage/core/lifetime.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/ui/canvas.hpp"
#include "jage/ui/device_textures.hpp"
#include "jage/ui/painter.hpp"

namespace jage::shaders { struct CompileResult; }

// The canvas renderer on the RHI: font atlases (R8) and images (RGBA8) bind bindlessly, one draw per batch; it blends in display encoding.
namespace jage::ui {

class CanvasRenderer {
public:
    CanvasRenderer(rhi::Device& device, rhi::Format target_format = rhi::Format::RGBA8Unorm);
    ~CanvasRenderer();
    [[nodiscard]] bool valid() const noexcept { return pipeline_.valid() && (resolve_.valid() || !stores_linear(format_)); }
    [[nodiscard]] const std::string& error() const noexcept JAGE_LIFETIMEBOUND { return error_; }
    // Remembers a font set for sync_fonts and hands its pages and prebuilt atlases to the device's UI textures, one texture each for every canvas.
    void register_fonts(FontSet& fonts);
    // Hands the glyph pages that changed since to the device's UI textures (rectangle copies): call it after painting and before recording.
    void sync_fonts();
    // Requests the pixels of a key not known yet through the device's UI textures; shown once its upload was recorded.
    void register_image(std::uint64_t key, std::uint32_t width, std::uint32_t height, std::span<const std::uint8_t> rgba);
    // New pixels for a key (or a first request): the key keeps its last texture until the new one is recorded.
    void update_image(std::uint64_t key, std::uint32_t width, std::uint32_t height, std::span<const std::uint8_t> rgba);
    // The UI textures this canvas draws images from: its own until shared with the device's other canvases and documents.
    void share_textures(std::shared_ptr<DeviceTextures> textures) { if (textures) images_ = std::move(textures); }
    [[nodiscard]] DeviceTextures& textures() noexcept JAGE_LIFETIMEBOUND { return *images_; }
    [[nodiscard]] const std::shared_ptr<DeviceTextures>& shared_textures() const noexcept JAGE_LIFETIMEBOUND { return images_; }
    // A draw of an image whose first texture is not recorded yet: skipped, its box, border and children drawn.
    [[nodiscard]] std::size_t skipped_images() const noexcept { return skipped_images_; }
    // A texture another owner keeps (a camera's render texture) drawn under a key; an invalid handle drops the key.
    void set_external_image(std::uint64_t key, rhi::TextureHandle texture);
    // A key whose owner has no picture yet: its draws are skipped until one is set, and no error texture shows.
    void await_external_image(std::uint64_t key) { externals_[key] = {}; }
    // A target of `format` stores linear colour (a float or an sRGB format): a canvas made for it draws through render_linear.
    [[nodiscard]] static bool stores_linear(rhi::Format format) noexcept;
    // Builds the finite UI canvas and linear resolve pipelines during census so replay_pipelines creates them at load.
    static void census_pipelines(rhi::Device& device);
    // Records the list into `target` (a texture of the canvas's linear format, in `state` and left in it) outside a render pass, over its colour or
    // over `clear` (straight, display-encoded as on the screen); the target holds linear colour premultiplied by alpha.
    bool render_linear(const DrawList& list, rhi::CommandList& cl, rhi::TextureHandle target, rhi::ResourceState state, std::uint32_t layout_width, std::uint32_t layout_height, const Color* clear = nullptr);
    // Graph passes can draw and resolve separately. A missing background uses the given display colour.
    [[nodiscard]] rhi::PipelineHandle resolve_pipeline(rhi::Format format);
    void resolve_linear(rhi::CommandList& list, rhi::PipelineHandle pipeline, rhi::TextureHandle scratch, rhi::TextureHandle behind, Color clear) const;
    // Records the draw list into an open render pass of `cl` for a viewport of width x height pixels.
    void render(const DrawList& list, rhi::CommandList& cl, std::uint32_t width, std::uint32_t height) { render(list, cl, width, height, width, height); }
    // a list laid out at layout_width x layout_height stretched over a target of target_width x target_height pixels (a scaled panel)
    void render(const DrawList& list, rhi::CommandList& cl, std::uint32_t layout_width, std::uint32_t layout_height, std::uint32_t target_width, std::uint32_t target_height);
    void begin_frame();
    // The textures a linear target's draws keep, by size and format: a scratch per size, a copy of the target per size and format.
    [[nodiscard]] std::size_t pooled_textures() const noexcept { return pool_.size(); }
    [[nodiscard]] std::size_t draws() const noexcept { return draws_; }
    // The bytes of the vertex and index streams of every frame slot: they start small and double when a frame's list needs more.
    [[nodiscard]] std::uint64_t stream_bytes() const noexcept { return stream_sizes_[0] + stream_sizes_[1] + stream_sizes_[2]; }

private:
    static constexpr std::uint32_t kFrames = 3;
    bool build();
    bool build_resolve();
    rhi::TextureHandle unknown_texture(std::uint64_t key);  // the error texture, reported once per key
    std::uint32_t external_index(std::uint64_t key, rhi::TextureHandle texture);
    struct Pooled { rhi::TextureHandle texture; rhi::ResourceState state = rhi::ResourceState::Common; std::uint64_t used = 0; };
    Pooled* pooled(std::uint32_t width, std::uint32_t height, rhi::Format format, bool behind);
    bool reserve(std::uint64_t bytes);
    rhi::BufferHandle stream(std::span<const std::uint8_t> bytes, std::uint64_t& offset);
    rhi::Device& dev_;
    rhi::Format format_;
    std::vector<std::shared_ptr<const shaders::CompileResult>> compiled_;  // the binding names below are theirs
    std::unique_ptr<rhi::ShaderObject> vs_, fs_, full_vs_, resolve_fs_;
    std::vector<rhi::ShaderBinding> vs_bindings_, fs_bindings_, full_vs_bindings_, resolve_fs_bindings_;
    rhi::PipelineHandle pipeline_, resolve_;
    std::map<rhi::Format, rhi::LazyPipeline> target_resolves_;
    std::map<std::array<std::uint32_t, 4>, Pooled> pool_;  // width, height, format, 0 the panel in display encoding / 1 the target's copy
    std::uint64_t frames_ = 0;
    rhi::SamplerHandle sampler_;
    rhi::TextureHandle white_, clear_, error_texture_;  // key 0's texture; an image on its way in a batch with plain quads; a key no texture is known under (magenta)
    std::set<std::uint64_t> warned_keys_;       // the unknown keys already reported
    std::map<std::uint64_t, rhi::TextureHandle> externals_;  // others' textures
    std::map<std::uint64_t, Pooled> gradient_ramps_;  // cached 256x1 RGBA8 gradient ramps
    std::map<std::uint64_t, std::pair<rhi::TextureHandle, std::uint32_t>> external_aliases_;  // texture slots: an external's texture and its global alias
    std::shared_ptr<DeviceTextures> images_;
    std::size_t skipped_images_ = 0;
    std::vector<rhi::TextureHandle> used_;  // the images one render declares, kept between frames
    std::vector<FontSet*> font_sets_;
    rhi::BufferHandle streams_[kFrames];
    std::uint64_t cursor_[kFrames] = {0, 0, 0};
    std::uint64_t stream_size_ = 0;
    std::uint64_t stream_sizes_[kFrames] = {0, 0, 0};  // a frame's buffer grows when a frame's lists need more
    std::uint32_t frame_ = 0;
    std::size_t draws_ = 0;
    std::string error_;
};

// Renders a document to RGBA8 pixels (rows top-down) offscreen; fonts and images from the painter, `textures` the screen's (none: its own).
// `scale` is pixels per layout unit: the document lays out at width / scale x height / scale (a Retina window's points at scale 2).
using UploadHook = std::function<void(CanvasRenderer&)>;  // registers images the painter resolved (thumbnails) before the draw
[[nodiscard]] bool render_document_to_image(rhi::Device& device, Document& doc, Painter& painter, std::uint32_t width, std::uint32_t height, std::vector<std::uint8_t>& out, std::string& error, const Color& clear = Color::rgba(0.17f, 0.17f, 0.17f, 1), const UploadHook& upload = nullptr, float scale = 1, std::shared_ptr<DeviceTextures> textures = nullptr);
// The layout size in points of `pixels` at `scale` pixels per point, rounded: the canvas maps it onto all of the pixels.
[[nodiscard]] std::uint32_t layout_extent(std::uint32_t pixels, float scale) noexcept;

}  // namespace jage::ui
