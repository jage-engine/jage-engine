#pragma once
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "jage/core/lifetime.hpp"
#include "jage/rendergraph/graph.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/shaders/target.hpp"
#include "jage/splash/splash.hpp"

// The GPU splash: the `evaluate` frame through the render graph; the blurs run once per background image.
namespace jage::splash {

struct PresenterStats {
    std::uint32_t composite_passes = 0, blur_passes = 0, loading_passes = 0;
    std::uint32_t colour_passes = 0;     // frames of the background colour alone, before the stages were there
    std::uint32_t textures = 0;          // images uploaded at init
};

class Presenter {
public:
    explicit Presenter(rhi::Device& device);
    ~Presenter();
    Presenter(const Presenter&) = delete;
    Presenter& operator=(const Presenter&) = delete;

    // Compiles the two splash shaders (through the shader cache), uploads the images; no other subsystem is touched.
    [[nodiscard]] bool init(const SplashSettings& settings, const SplashImages& images, std::string& error);
    // The same for a thread that draws frames into a target of `format`: a stage no store holds is compiled beside them, and until then
    // record draws the background colour.
    [[nodiscard]] bool init_beside(const SplashSettings& settings, const SplashImages& images, rhi::Format format, std::string& error);
    [[nodiscard]] bool stages_pending() const noexcept { return programs_build_.pending(); }
    [[nodiscard]] bool ready() const noexcept { return ready_; }
    // Declares the passes into `graph`; `scene` (optional) feeds the final fade, `scene_linear` marks linear values.
    void record(rendergraph::Graph& graph, rendergraph::TextureId target, rhi::Format target_format, const FrameParams& frame, rendergraph::TextureId scene = {}, bool scene_linear = false);
    // One frame into an offscreen RGBA8 target read back top-down; `scene_rgba`: display-encoded scene for the fade.
    [[nodiscard]] bool render_to_image(const FrameParams& frame, std::vector<std::uint8_t>& out, std::string& error, const std::vector<std::uint8_t>* scene_rgba = nullptr);
    // The loading pass: its two stages, its and the composite's pipeline of `format` and the loading image. The player calls
    // it after its first frame; record does when a frame asks for the pass first.
    [[nodiscard]] bool prepare_loading(rhi::Format format, std::string& error);
    // The same made beside the frames when the device's programs are (rhi::set_lazy_pipelines_off_frame): the frames go without the pass until then.
    void prepare_loading_beside(rhi::Format format);
    // Why the loading pass, or a stage init_beside compiled, was not made; it stays out of the frames. Empty: it is there or still comes.
    [[nodiscard]] const std::string& loading_error() const noexcept JAGE_LIFETIMEBOUND { return loading_error_; }
    // The loading image read after init, before prepare_loading uploads it.
    void set_loading_source(const assets::Image& image);
    // The status line's image as StatusLine drew it; an empty image takes the line away.
    void set_status(const assets::Image& image);
    // Replaces the engine logo's texture (a window resized to another drawing); the caller waits for the device first.
    void set_engine_logo(const assets::Image& image, const LogoStrip& strip = {});
    // The logos' textures go: a presenter kept for loading screens in play draws none.
    void release_logos();
    [[nodiscard]] const PresenterStats& stats() const noexcept JAGE_LIFETIMEBOUND { return stats_; }
    struct Program;  // a compiled vertex and fragment stage (presenter.cpp)

private:
    struct Image { rhi::TextureHandle texture; rhi::ResourceState state = rhi::ResourceState::Common; std::uint32_t width = 0, height = 0; };
    [[nodiscard]] bool start(const SplashSettings& settings, const SplashImages& images, bool beside, rhi::Format format, std::string& error);
    [[nodiscard]] bool build_programs(bool blurs, std::string& error);
    [[nodiscard]] rhi::PipelineHandle composite_pipeline(rhi::Format format);
    void upload(const assets::Image& source, Image& out, const char* name);
    [[nodiscard]] bool build_loading(Program& out, std::string& error);
    void record_loading(rendergraph::Graph& graph, rendergraph::TextureId target, rhi::Format target_format, const FrameParams& frame);
    rendergraph::TextureId import(rendergraph::Graph& g, Image& image, const char* name);
    rhi::Device& dev_;
    SplashSettings settings_;
    std::unique_ptr<Program> blur_, composite_, loading_;
    std::map<rhi::Format, rhi::PipelineHandle> loading_pipelines_;
    assets::Image loading_source_;  // until prepare_loading uploads it
    Image loading_image_, status_;
    rhi::PipelineHandle blur_pipeline_;
    std::map<rhi::Format, rhi::PipelineHandle> composite_pipelines_;
    rhi::SamplerHandle linear_, point_;
    std::vector<Image> logos_;
    std::uint32_t strip_row_ = 0;
    Image engine_, strip_, background_[2], blur_temp_[2], blurred_[2];
    bool blur_done_[2] = {false, false};
    bool ready_ = false;
    PresenterStats stats_;
    std::string loading_error_, coming_error_;
    std::unique_ptr<Program> loading_coming_;  // loading_build_'s until it is done, then prepare_loading takes it
    rhi::PipelineHandle coming_pipeline_;
    rhi::Format coming_format_{};
    rhi::PipelineHandle coming_composite_;  // programs_build_'s, as the blur's and the composite's stages and programs_error_ are until it is done
    rhi::Format coming_composite_format_{};
    std::string programs_error_;
    rhi::OffFrameBuild programs_build_, loading_build_;  // the last members: their destructors wait before what they write goes
};

// The splash's six shader stages compiled for `target` into `directory`, as a player's layout ships them in
// <shader library>/splash/precompiled: Presenter::init reads a stage there before it asks the shader cache or a compiler.
[[nodiscard]] bool precompile_stages(shaders::Target target, std::string_view directory, std::string& error);
// Every stage asked of the compiler for `device`'s own shader target, the one its presenter draws with: what a shader census records.
void census_stages(const rhi::Device& device);

}  // namespace jage::splash
