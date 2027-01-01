#pragma once
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "jage/platform/window.hpp"
#include "jage/rendergraph/graph.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/project.hpp"
#include "jage/splash/presenter.hpp"
#include "jage/splash/splash.hpp"
#include "splash_thread.hpp"

// The splash before the game's first frame (manual 16, "The player's start"): a device of its own on the main thread while
// the game loads, on a thread of its own while the game's first frames run hidden, then the fade on the game's device.
namespace jage::player {

// The format of the window's frames and of the targets standing in for them: what the platform's surfaces offer, RGBA8 where the device draws no BGRA8.
[[nodiscard]] inline rhi::Format target_format(const rhi::Device& device) noexcept {
#if defined(__ANDROID__)
    (void)device;
    return rhi::Format::RGBA8Unorm;
#else
    return device.supports_format(rhi::Format::BGRA8Unorm, rhi::TextureUsage::RenderTarget) ? rhi::Format::BGRA8Unorm : rhi::Format::RGBA8Unorm;
#endif
}

// The loading screen in numbers (manual 26, "Loading screen"): from the logos' end to the fade's start.
struct LoadingStats {
    bool shown = false;
    std::uint64_t frames = 0;         // frames presented while loading
    std::uint64_t static_frames = 0;  // of them: the picture of the frame before, which then stood for more than 100 ms
    std::int64_t longest_still_ns = 0;  // the longest time one picture stood
    std::string longest_still_words;    // the status line's words then
    std::uint64_t play_frames = 0;    // game frames under a loading screen a scene load asked for
    std::uint64_t status_lines = 0;   // status lines drawn and handed to a presenter
    double largest_weight_step = 0;   // the largest change of the scene's weight between two frames of the start's fade
};

class SplashStage {
public:
    SplashStage();
    ~SplashStage();
    SplashStage(const SplashStage&) = delete;
    SplashStage& operator=(const SplashStage&) = delete;

    // The project's splash setting of the profile; what does not read is an issue and the defaults stay.
    void read_settings(scene::Project& project, std::string_view profile);
    // The fill a window shows before its first present: the background colour as the composite draws it.
    void background(float rgb[3]) const;
    // The same colour from a project's splash settings without a stage: a hold without the splash clears to it.
    static void project_background(scene::Project& project, std::string_view profile, float rgb[3]);
    // Before open: the own device under the platform validation layer, as the game's (--validation).
    void set_validation(bool on) noexcept { validation_ = on; }
    // Main thread: the images, the own device, the swapchain of `window` (0: an offscreen target) and the first frame. `beside`: a stage no
    // store holds is compiled beside the frames, which draw the background colour until then.
    [[nodiscard]] bool open(platform::WindowId window, std::uint32_t width, std::uint32_t height, std::uint32_t fixed_hz, std::uint32_t vsync, bool beside, std::string& error);
    // Why open() got no graphics device, for a person; empty for every other failure.
    [[nodiscard]] const rhi::DeviceRefusal& refusal() const noexcept { return refusal_; }
    // Main thread, the first frame out: the loading pass of the own device, so the frame that shows it first builds nothing.
    void prepare_loading(bool beside);  // beside: on the lazy pipelines' worker, the frames go on without the start's lines until they are made
    // Main thread, before a frame: the bar (below 0: none) and the status line the loading screen shows from now on.
    void feed(double progress, std::string_view status);
    // Main thread, while the game loads: one more frame on the own device (paced by the swapchain where there is one).
    [[nodiscard]] bool frame(std::string& error);
    // Main thread, the splash's thread stopped: the picture presented last once more, as RGBA8 rows top-down.
    [[nodiscard]] bool read_picture(std::vector<std::uint8_t>& rgba, std::uint32_t& width, std::uint32_t& height, std::string& error);
    void resize(std::uint32_t width, std::uint32_t height);
    [[nodiscard]] bool logos_done() const noexcept { return logos_over_.load(std::memory_order_acquire); }  // the logos ran out (any thread)
    void end_logos() noexcept { logos_end_asked_.store(true, std::memory_order_relaxed); }  // any thread: the next frame is their last
    [[nodiscard]] bool paced() const noexcept { return swapchain_.valid(); }
    // Main thread, the game loaded: the splash presents on its thread `jage-splash`, `feed` before each frame, while the game's
    // frames run hidden; lockstep (a fixed-rate run): one frame for each tick().
    using Feed = void (*)(void* user);
    [[nodiscard]] bool present_on_thread(Feed feed, void* user, bool lockstep);
    // The window's thread pumps its messages while it waits for the splash's thread, which may be inside a present.
    using Pump = SplashThread::Pump;
    void tick(Pump pump = nullptr, void* user = nullptr) { thread_.tick(pump, user); }         // main thread, lockstep: the splash's frame for the game frame that ran, waited for
    void stop_thread(Pump pump = nullptr, void* user = nullptr) { thread_.stop(pump, user); }  // main thread: that thread presents no more and is joined
    [[nodiscard]] bool presenting() const noexcept { return thread_.running(); }
    // Main thread, also from inside a pump of tick or stop_thread: the window's surface goes (Android); the thread's frame in flight
    // ends first, and a frame opens a swapchain again once the surface is back.
    void surface_lost();
    void set_paused(bool paused) noexcept { paused_.store(paused, std::memory_order_relaxed); }  // minimised: no frames
    [[nodiscard]] std::uint64_t pictures() const noexcept { return pictures_.load(std::memory_order_relaxed); }  // frames presented (any thread)
    [[nodiscard]] std::int64_t present_interval_ns() const noexcept { return interval_ns_.load(std::memory_order_relaxed); }  // the swapchain's pace, 0 unpaced
    // Loader thread, when the game is loaded: the presenter of the fade on the game's device.
    [[nodiscard]] bool prepare_fade(rhi::Device& device, bool hdr, std::string& error);
    // Loader thread, after prepare_fade: the fade's composite and loading pass over `scene` into `target`, so their pipelines stand before the handover.
    void warm_fade(rendergraph::Graph& graph, rendergraph::TextureId target, rhi::Format format, rendergraph::TextureId scene, std::uint32_t width, std::uint32_t height);
    // Main thread, the loader joined: the own swapchain and device are released; the fade starts with the next game frame.
    void hand_over();
    // The splash or a loading screen is over the game's frames: they go through record_fade.
    [[nodiscard]] bool covering() const noexcept { return handed_ && (!done_ || play_ != Play::None); }
    // Until release() the fade's frames show the splash alone: a game holds it while it builds its world (Application.HoldSplash).
    [[nodiscard]] bool held() const noexcept { return handed_ && scene_ready_ < 0; }
    void release();
    // In the start's fade, a scene load that asked for the loading screen: the cover comes back from where the fade is and holds.
    [[nodiscard]] bool fading() const noexcept { return handed_ && !done_ && scene_ready_ >= 0; }
    void hold_fade();
    [[nodiscard]] bool done() const noexcept { return done_; }
    // The start's fade is through: the logos go, and the stage waits for a scene load that asks for the loading screen.
    void finish_start();
    // Main thread, each game frame after the start: whether a scene load wants the loading screen over the frames.
    void play_wanted(bool wanted);
    [[nodiscard]] bool play_covering() const noexcept { return play_ == Play::In || play_ == Play::Covered; }
    // A game frame under the splash or a loading screen: the composite over `scene` (display-encoded) into `target`.
    void record_fade(rendergraph::Graph& graph, rendergraph::TextureId target, rhi::Format format, rendergraph::TextureId scene, std::uint32_t width, std::uint32_t height, std::int64_t first_input_ns);
    [[nodiscard]] const std::vector<std::string>& issues() const noexcept JAGE_LIFETIMEBOUND { return issues_; }
    [[nodiscard]] const std::vector<std::string>& fade_issues() const noexcept JAGE_LIFETIMEBOUND { return fade_issues_; }  // after the loader's join
    [[nodiscard]] std::uint32_t frames() const noexcept { return frames_; }
    [[nodiscard]] const LoadingStats& loading() const noexcept JAGE_LIFETIMEBOUND { return loading_; }
    [[nodiscard]] std::string loading_status(std::string_view game, std::string_view engine) const { return splash::loading_status(settings_, game, engine); }
    [[nodiscard]] bool loading_audio() const noexcept { return settings_.loading_audio; }  // the project lets the game's audio play under the screen
    [[nodiscard]] bool moving() const noexcept { return moving_.load(std::memory_order_relaxed); }
    [[nodiscard]] bool loading_up() const noexcept { return picture_since_ >= 0; }  // the frame presented last showed the loading screen

private:
    enum class Play : std::uint8_t { None, In, Covered, Out };
    struct Status;  // the status line's thread
    static void present_frame(void* self);  // one frame of the splash's own thread
    static void drop_swapchain(void* self);
    [[nodiscard]] double advance();
    [[nodiscard]] splash::FrameParams drawn_frame() const;  // last_ as the start draws it, behind the splash and in its fade
    void note_line(const splash::Presenter& presenter, std::uint32_t passes_before);  // the mark of the first picture with the loading line
    [[nodiscard]] double play_time() const;
    void fill_loading(splash::FrameParams& frame) const;
    void take_status();
    bool open_swapchain();
    void stood(std::int64_t ns);
    void presented(const splash::FrameParams& frame, bool loading);
    splash::SplashSettings settings_;
    splash::SplashImages images_;
    splash::Timeline timeline_;
    splash::ImageSizes sizes_;
    splash::FrameParams last_;
    std::vector<std::string> issues_, fade_issues_;  // the main thread's, the loader thread's
    std::mutex images_mutex_;                        // images_ between a resize and the loader's prepare_fade
    std::atomic<bool> loading_image_read_{false};    // the loading image of the loading screen in play read
    std::string folder_, cache_;  // the device keeps a view of its cache directory
    std::unique_ptr<rhi::Device> device_;
    rhi::LazyPipelineRequest lazy_pipelines_;
    std::unique_ptr<rendergraph::Graph> graph_;
    std::unique_ptr<splash::Presenter> presenter_, fade_;
    rhi::SwapchainHandle swapchain_;
    platform::WindowId window_ = 0;
    std::uint32_t vsync_ = 1;
    rhi::DeviceRefusal refusal_;
    rhi::Format format_ = rhi::Format::Unknown;  // target_format of the splash's device
    rhi::TextureHandle offscreen_;
    rhi::ResourceState offscreen_state_ = rhi::ResourceState::Common;
    std::uint32_t width_ = 0, height_ = 0, fixed_hz_ = 0, frames_ = 0;
    std::int64_t t0_ = -1;
    double scene_ready_ = -1;
    double cover_from_ = 0, cover_t0_ = 0;  // hold_fade: the scene's weight the cover comes back from, and since when
    double uncover_from_ = 0;               // release during that: the weight the fade goes on from
    double weight_was_ = 0;                 // the scene's weight of the start's frame before
    bool weight_seen_ = false;
    bool validation_ = false;
    bool logo_drawn_ = false, line_drawn_ = false;
    bool on_d3d12_software_ = false;  // the device of open is D3D12's software adapter: the start goes without the loading line, its fade too
    bool handed_ = false, done_ = false;
    // the loading screen: what it shows, the status line's image, the pictures presented
    double progress_ = -1;
    double eased_at_ = 0;  // the splash time the start line's progress was eased to
    std::string status_text_;
    std::unique_ptr<Status> status_;
    bool status_failed_ = false;  // the status line's thread did not start: no line from now on
    // the splash's own thread while the game's frames run hidden, and what it feeds each frame from
    SplashThread thread_;
    Feed feed_ = nullptr;
    void* feed_user_ = nullptr;
    bool lockstep_ = false;
    std::atomic<bool> logos_over_{false}, logos_end_asked_{false}, paused_{false};
    std::atomic<std::uint64_t> pictures_{0};
    std::atomic<std::int64_t> interval_ns_{0};
    std::int64_t presented_ns_ = 0;
    assets::Image status_image_;
    std::uint64_t status_version_ = 0;
    bool loading_failed_ = false;  // said once
    bool status_on_fade_ = false;  // the fade's presenter holds the image
    LoadingStats loading_;
    std::atomic<bool> moving_{true};
    std::uint64_t picture_ = 0;        // the last presented picture's signature
    std::int64_t picture_since_ = -1;  // when it first stood, -1 outside the loading screen
    // a loading screen in play
    Play play_ = Play::None;
    bool play_wanted_ = false;
    std::int64_t play_t0_ = 0;
    std::uint32_t play_frames_ = 0;
    double play_from_ = 1.0;
    double play_out_ = 0;
};

}  // namespace jage::player
