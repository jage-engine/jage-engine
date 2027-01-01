#pragma once
#include <deque>

#include "jage/editor/viewport.hpp"
#include "jage/shaders/compiler.hpp"

namespace jage::editor {

// The id pass's shaders and pipelines on one renderer, shared by the passes that read its store.
class IdPrograms {
public:
    explicit IdPrograms(rhi::Device& device);
    ~IdPrograms();
    IdPrograms(const IdPrograms&) = delete;
    IdPrograms& operator=(const IdPrograms&) = delete;

    // The shaders and an unpacked mesh's pipelines, once: on the thread that starts the renderer, or at the first pass.
    bool make(std::string& error);
    // `stencil`: a packed sprite mask state the draw tests or writes on the pass's stencil plane; `events`: a mask's push or pop (no id).
    // Not valid: the lazy pipelines' worker still makes it (`waits`), or the device refused it.
    [[nodiscard]] rhi::PipelineHandle pipeline(renderer::Renderer* renderer, std::uint32_t layout, bool sprite, bool stencil_target, std::uint32_t stencil, bool events, bool ground, bool& waits);
    void finish() const;  // waits for the ones the worker makes
    [[nodiscard]] std::array<std::uint32_t, 2> slots(bool sprite) const noexcept { return sprite ? sprite_slots_ : slots_; }  // gStore, gSelected

private:
    struct Made;
    rhi::Device* device_;
    std::deque<shaders::CompileResult> compiled_;  // binding names and code outlive the shader objects
    std::unique_ptr<rhi::ShaderObject> vs_, fs_, fs_ground_, sprite_vs_, sprite_fs_;  // sprite runs: alpha-tested against their page
    std::vector<rhi::ShaderBinding> vs_bindings_, fs_bindings_, fs_ground_bindings_, sprite_vs_bindings_, sprite_fs_bindings_;
    std::array<std::uint32_t, 2> slots_{}, sprite_slots_{};
    std::map<std::array<std::uint32_t, 3>, std::unique_ptr<Made>> pipelines_;  // by layout, stencil state and flags
    bool made_ = false, failed_ = false;
};

// What the scene view draws with besides its renderer, on that renderer's device.
struct ViewPrograms {
    explicit ViewPrograms(rhi::Device& device) : ids(device), device_(&device) {}
    ~ViewPrograms();
    ViewPrograms(const ViewPrograms&) = delete;
    ViewPrograms& operator=(const ViewPrograms&) = delete;

    void make(renderer::Renderer& renderer);  // all of them with their pipelines, on the thread that starts the renderer
    bool make_overlay(std::string& error);

    bool make_gizmos(std::string& error);
    rhi::PipelineHandle gizmo, gizmo_wire, gizmo_id;
    std::uint32_t primitive_slot = 0, pose_slot = 0;
    struct Geometry { rhi::BufferHandle handle; std::uint64_t turn = 0; };
    std::unordered_map<std::uint64_t, Geometry> gizmo_buffers;
    std::uint64_t gizmo_turn = 0;
    std::shared_ptr<struct SceneLabels> labels;
    IdPrograms ids;
    rhi::PipelineHandle overlay;
    std::uint32_t overlay_slot = 0;

private:
    rhi::Device* device_;
    std::deque<shaders::CompileResult> compiled_;
    std::array<std::unique_ptr<rhi::ShaderObject>, 3> gizmo_shaders_;
    std::array<std::vector<rhi::ShaderBinding>, 3> gizmo_bindings_;
    bool gizmo_failed_ = false;
    std::unique_ptr<rhi::ShaderObject> overlay_vs_, overlay_fs_;
    std::vector<rhi::ShaderBinding> overlay_vs_bindings_, overlay_fs_bindings_;
};

// Each view owns the targets of the renderer whose store it reads.
class IdPass {
public:
    IdPass(rhi::Device& device, renderer::Renderer& renderer, std::shared_ptr<IdPrograms> programs) : programs_(std::move(programs)), device_(&device), renderer_(&renderer) {}
    ~IdPass();
    IdPass(const IdPass&) = delete;
    IdPass& operator=(const IdPass&) = delete;

    bool resize(std::uint32_t width, std::uint32_t height, std::string& error);
    void drop_targets();
    void record(renderer::FeatureFrame& frame, std::span<const std::uint64_t> outlined, std::span<const std::uint64_t> locked,
                bool partial, bool overlays, rendergraph::TextureId ground, const float* scale, ViewportStats& stats, std::string& error, Session* why = nullptr);
    // The nearer of this pass's depth and the ground's into `cover_tex_`; none when it does not draw.
    rendergraph::TextureId record_cover(rendergraph::Graph& graph, rendergraph::TextureId ground, const float* ground_scale);
    bool read(std::uint32_t x, std::uint32_t y, std::uint32_t& w, std::uint32_t& h, std::vector<std::uint32_t>& ids, std::string& error);
    bool read_words(rhi::TextureHandle texture, rhi::ResourceState state, std::uint32_t x, std::uint32_t y, std::uint32_t& w, std::uint32_t& h, std::vector<std::uint32_t>& words, std::string& error);

    rhi::TextureHandle ids_, depth_tex_, cover_tex_;
    rhi::ResourceState ids_state_ = rhi::ResourceState::Common, depth_state_ = rhi::ResourceState::Common, cover_state_ = rhi::ResourceState::Common;
    rendergraph::TextureId mask_, depth_, ids_id_;
    std::shared_ptr<IdPrograms> programs_;
    std::shared_ptr<struct WhyRead> observation_;
    bool waits_ = false;  // the last pass left out draws whose pipeline was being made

private:
    rhi::Device* device_;
    renderer::Renderer* renderer_;
    std::uint32_t width_ = 0, height_ = 0;
    std::vector<std::uint32_t> id_slots_;      // the selected entities' store slots the last id pass outlined; an id is a slot plus one
};

CommandResult apply_pick(Session& s, const std::vector<scene::LocalId>& hits, std::string_view mode,
                         const SelectionMark* before = nullptr, const std::string& document = {});
}  // namespace jage::editor
