#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/core/lifetime.hpp"
#include "jage/platform/thread.hpp"
#include "jage/rendergraph/graph.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/splash/presenter.hpp"
#include "jage/splash/splash.hpp"

// Boot: the splash presents from the first frame while a loader thread loads the engine and the first scene.
namespace jage::splash {

struct BootReport {
    std::int64_t start_ns = 0;             // Boot::start entered (platform, window and device exist)
    std::int64_t first_present_ns = -1;    // the first splash frame was submitted and presented
    std::int64_t load_started_ns = -1, load_finished_ns = -1;
    std::int64_t prepared_ns = -1;         // the scene's GPU objects exist: the scene counts as ready
    std::int64_t fade_started_ns = -1, done_ns = -1;
    std::uint32_t frames = 0;
    bool load_ok = true;
    std::string error;
    [[nodiscard]] core::json::Value to_json() const;  // milliseconds after start_ns
};

struct BootDesc {
    SplashSettings settings;
    SplashImages images;
    std::function<std::int64_t()> clock;                          // monotonic nanoseconds; empty: platform::monotonic_ns
    // loader thread: engine subsystems and the first scene; waits observe `cancel`; failure is false with `error` set
    std::function<bool(std::string& error, const std::atomic<bool>& cancel)> load;
    std::function<bool(std::string& error)> prepare;              // main thread, once after `load`: GPU objects of the scene; same error contract
    std::function<void(rendergraph::Graph& graph, rendergraph::TextureId target, std::uint32_t width, std::uint32_t height)> render_scene;  // main thread, from the final fade on
    std::size_t loader_stack_bytes = platform::kJobWorkerStackBytes;  // the loader thread's stack; a size the system refuses fails start_*
    rhi::Format scene_format = rhi::Format::RGBA8Unorm;           // the transient texture render_scene draws into
    bool scene_linear = false;                                    // it holds linear values (encoded to sRGB in the blend)
};

class Boot {
public:
    Boot(rhi::Device& device, BootDesc desc);
    ~Boot();
    Boot(const Boot&) = delete;
    Boot& operator=(const Boot&) = delete;

    // Initialises the presenter, presents the first splash frame, then starts the loader thread.
    [[nodiscard]] bool start_swapchain(rhi::SwapchainHandle swapchain, std::uint32_t width, std::uint32_t height, rhi::Format format, std::string& error);
    // Offscreen variant (headless runs, tests): every frame is read back into `pixels()`.
    [[nodiscard]] bool start_offscreen(std::uint32_t width, std::uint32_t height, std::string& error);
    // One presented frame. Returns false on a failed load or render (error set).
    [[nodiscard]] bool frame(std::string& error);
    void resize(std::uint32_t width, std::uint32_t height);
    [[nodiscard]] bool finished() const noexcept { return finished_; }
    [[nodiscard]] bool loaded() const noexcept { return load_done_.load(); }
    void cancel() noexcept { cancel_.store(true); }   // asks the loader to stop; the destructor does it too
    [[nodiscard]] const BootReport& report() const noexcept JAGE_LIFETIMEBOUND { return report_; }
    [[nodiscard]] const FrameParams& last_frame() const noexcept JAGE_LIFETIMEBOUND { return last_; }
    [[nodiscard]] const std::vector<std::uint8_t>& pixels() const noexcept JAGE_LIFETIMEBOUND { return pixels_; }
    [[nodiscard]] const Timeline& timeline() const noexcept JAGE_LIFETIMEBOUND { return timeline_; }

private:
    [[nodiscard]] bool begin(std::string& error);
    void run_loader();                                   // the loader thread's body
    [[nodiscard]] bool run_prepare(std::string& error);  // desc_.prepare, with a game's exception caught where there are exceptions
    [[nodiscard]] std::int64_t now() const;
    rhi::Device& dev_;
    BootDesc desc_;
    Presenter presenter_;
    Timeline timeline_;
    ImageSizes sizes_;
    std::unique_ptr<rendergraph::Graph> graph_;
    rhi::SwapchainHandle swapchain_;
    rhi::Format format_ = rhi::Format::BGRA8Unorm;
    rhi::TextureHandle offscreen_;
    rhi::ResourceState offscreen_state_ = rhi::ResourceState::Common;
    rhi::BufferHandle readback_;
    std::uint32_t width_ = 0, height_ = 0;
    std::int64_t t0_ = -1;
    double scene_ready_ = -1;
    bool prepared_ = false, finished_ = false;
    platform::ThreadHandle loader_;
    std::atomic<bool> load_done_{false};
    std::atomic<bool> cancel_{false};
    bool load_result_ = true;
    std::string load_error_;
    FrameParams last_;
    std::vector<std::uint8_t> pixels_;
    BootReport report_;
};

}  // namespace jage::splash
