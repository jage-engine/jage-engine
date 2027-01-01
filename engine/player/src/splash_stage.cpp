// The splash before the game's first frame (manual 16, "The player's start") and the loading screen over it.
#include "splash_stage.hpp"

#include <algorithm>
#include <cmath>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <utility>

#include "ui_hold.hpp"
#include "startup.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/profiler.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"

namespace jage::player {
namespace r = rhi;
namespace rg = rendergraph;

namespace {
constexpr std::int64_t kStillNs = 100'000'000;  // a loading screen's picture stands no longer
}  // namespace

// The status line is drawn off the frame's thread: the font is megabytes to read, and no frame waits for it.
struct SplashStage::Status {
    std::mutex mutex;
    std::condition_variable wake;
    platform::ThreadHandle thread;
    std::string font;                    // the font file; empty: the engine's default
    std::string wanted;                  // the line asked for last
    std::uint32_t height = 0, max_width = 0;
    bool pending = false, stop = false;
    assets::Image image;                 // the line drawn last
    std::uint64_t version = 0;           // counts the lines drawn
    std::string issue;                   // why no line draws

    static void run(void* self) {
        platform::set_current_thread_name("jage-status");
        Status& s = *static_cast<Status*>(self);
        splash::StatusLine line;
        bool opened = false, failed = false;
        for (;;) {
            std::string text;
            std::uint32_t height = 0, max_width = 0;
            {
                std::unique_lock lock(s.mutex);
                s.wake.wait(lock, [&s] { return s.pending || s.stop; });
                if (s.stop) return;
                s.pending = false;
                text = s.wanted;
                height = s.height;
                max_width = s.max_width;
            }
            assets::Image image;
            std::string error;
            if (!text.empty() && !failed) {
                if (!opened) {
                    opened = line.open(s.font, error);
                    failed = !opened;
                }
                if (opened) (void)line.render(text, height, max_width, image);
            }
            const std::lock_guard lock(s.mutex);
            if (!error.empty()) s.issue = error;
            s.image = std::move(image);
            ++s.version;
        }
    }
};

void SplashStage::present_frame(void* self) {
    SplashStage& s = *static_cast<SplashStage*>(self);
    if (s.paused_.load(std::memory_order_relaxed)) {
        if (!s.lockstep_) platform::sleep_ns(8'000'000);
        return;
    }
    s.feed_(s.feed_user_);
    std::string error;
    if (!s.frame(error)) {
        core::emit(core::Severity::Error, "player", "splash: " + error);
        platform::sleep_ns(8'000'000);
    } else if (!s.lockstep_ && !s.paced()) {
        platform::sleep_ns(2'000'000);
    }
}

bool SplashStage::present_on_thread(Feed feed, void* user, bool lockstep) {
    if (!device_ || !thread_.idle() || feed == nullptr) return false;
    feed_ = feed;
    feed_user_ = user;
    lockstep_ = lockstep;
    return thread_.start(&SplashStage::present_frame, this, lockstep);
}

SplashStage::SplashStage() = default;

SplashStage::~SplashStage() {
    stop_thread();
    if (status_) {
        {
            const std::lock_guard lock(status_->mutex);
            status_->stop = true;
        }
        status_->wake.notify_one();
        platform::join_thread(status_->thread);
    }
    fade_.reset();
    if (device_) hand_over();
}

void SplashStage::read_settings(scene::Project& project, std::string_view profile) {
    folder_ = std::string(project.folder());
    const core::json::Value* profile_settings = nullptr;
    for (const scene::Profile& p : project.profiles())
        if (p.name == profile) profile_settings = &p.settings;
    splash::SplashSettings read;
    if (splash::settings_from_json(splash::project_splash_json(project.settings(), profile_settings), read, issues_)) settings_ = read;
}

void SplashStage::background(float rgb[3]) const {
    const std::array<double, 3> c = splash::background_rgb(settings_);
    for (std::size_t i = 0; i < 3; ++i) rgb[i] = static_cast<float>(c[i]);
}

void SplashStage::project_background(scene::Project& project, std::string_view profile, float rgb[3]) {
    SplashStage stage;
    stage.read_settings(project, profile);
    stage.background(rgb);
}

bool SplashStage::open(platform::WindowId window, std::uint32_t width, std::uint32_t height, std::uint32_t fixed_hz, std::uint32_t vsync, bool beside, std::string& error) {
    JAGE_PROFILE_ZONE("player.splash.open", "player");
    width_ = width;
    height_ = height;
    fixed_hz_ = fixed_hz;
    // the loading image waits for prepare_fade: the start never draws it
    images_ = splash::load_images(settings_, folder_, std::min(width, height), issues_, false);
    startup::mark("splash_images_loaded");
    // its pipelines in a cache of their own: the first frame loads no archive of the game's
    cache_ = platform::join(r::pipeline_cache_root(), "splash");
    r::DeviceDesc dd;
    dd.name = "jage-splash";
    dd.validation = validation_;
    dd.pipeline_cache_directory = cache_;
    device_ = r::create_device(dd);
    if (!device_ || device_->capabilities().backend == r::Backend::Null) {
        error = r::no_native_device_message();
        refusal_ = r::device_refusal();
        return false;
    }
    on_d3d12_software_ = device_->capabilities().backend == r::Backend::D3D12 && device_->capabilities().software;
    startup::mark("splash_device_created");
    format_ = target_format(*device_);
    window_ = window;
    vsync_ = std::max(1u, vsync);  // the splash never runs unpaced
    if (window != 0) {
        // a window whose surface is not there yet (Android before INIT_WINDOW) gets its swapchain with the first frame that finds one
        if (platform::native_surface(window).layer_or_hwnd != nullptr && !open_swapchain()) { error = "the swapchain of the game window did not open"; return false; }
    } else {
        r::TextureDesc td;
        td.width = width;
        td.height = height;
        td.format = format_;
        td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::CopySource;
        td.name = "splash-offscreen";
        offscreen_ = device_->create_texture(td);
        if (!offscreen_.valid()) { error = "the offscreen target did not open"; return false; }
    }
    presenter_ = std::make_unique<splash::Presenter>(*device_);
    if (beside) lazy_pipelines_.reset(device_.get());
    if (!(beside ? presenter_->init_beside(settings_, images_, format_, error) : presenter_->init(settings_, images_, error))) return false;
    startup::mark("splash_ready");
    const std::vector<bool> present = images_.present();
    timeline_ = splash::build_timeline(settings_, &present);
    sizes_ = images_.sizes();
    graph_ = std::make_unique<rg::Graph>(*device_);
    return frame(error);
}

void SplashStage::prepare_loading(bool beside) {
    if (on_d3d12_software_) return;
    if (presenter_ && beside) {
        lazy_pipelines_.reset(device_.get());
        presenter_->prepare_loading_beside(format_);
        return;
    }
    std::string error;
    if (presenter_ && !presenter_->prepare_loading(format_, error)) { loading_failed_ = true; issues_.push_back("splash: " + error); }
}

void SplashStage::feed(double progress, std::string_view status) {
    // the start draws the calm line under the logo with its progress eased, a loading screen in play the line under its bar
    const bool start = !done_;
    if (start) {
        progress_ = splash::ease_progress(progress_, progress, last_.time - eased_at_);
        eased_at_ = last_.time;
    } else {
        progress_ = progress;
    }
    if (!(start ? settings_.start_status : settings_.loading_text) || status_failed_) return;
    const splash::LoadingLayout layout = splash::loading_layout(width_, height_);
    const auto height = static_cast<std::uint32_t>(start ? layout.start_text_height : layout.text_height), max_width = static_cast<std::uint32_t>(layout.text_max_width);
    if (status != status_text_ || (status_ && (status_->height != height || status_->max_width != max_width))) {
        status_text_ = std::string(status);
        if (!status_) {
            if (status.empty()) return;
            status_ = std::make_unique<Status>();
            status_->font = splash::status_font_file(settings_, folder_);
            if (!platform::start_thread_with_stack(platform::ThreadKind::Work, std::size_t{1} << 20, &Status::run, status_.get(), status_->thread)) {
                issues_.emplace_back("splash: the status line's thread did not start");
                status_.reset();
                status_failed_ = true;
                return;
            }
        }
        {
            const std::lock_guard lock(status_->mutex);
            status_->wanted = status_text_;
            status_->height = height;
            status_->max_width = max_width;
            status_->pending = true;
        }
        status_->wake.notify_one();
    }
    take_status();
}

// a line the thread drew since the last frame goes to the presenter that draws now
void SplashStage::take_status() {
    if (!status_) return;
    bool changed = false;
    {
        const std::lock_guard lock(status_->mutex);
        if (status_->version != status_version_) {
            status_version_ = status_->version;
            status_image_ = status_->image;
            changed = true;
            if (status_image_.width > 0) ++loading_.status_lines;
            if (!status_->issue.empty()) {
                issues_.push_back("splash: no status line: " + status_->issue);
                status_->issue.clear();
            }
        }
    }
    splash::Presenter* p = handed_ ? fade_.get() : presenter_.get();
    if (p == nullptr || !(changed || (handed_ && !status_on_fade_))) return;
    p->set_status(status_image_);
    status_on_fade_ = handed_;
}

void SplashStage::fill_loading(splash::FrameParams& f) const {
    f.loading.progress = progress_;
    f.loading.text_width = status_image_.width;
    f.loading.text_height = status_image_.height;
}

void SplashStage::stood(std::int64_t ns) {
    if (ns <= loading_.longest_still_ns) return;
    loading_.longest_still_ns = ns;
    loading_.longest_still_words = status_text_;
}

// the loading screen's numbers: which pictures went out, and for how long one stood
void SplashStage::presented(const splash::FrameParams& f, bool loading) {
    if (!loading) {
        moving_.store(true, std::memory_order_relaxed);
        picture_since_ = -1;
        return;
    }
    const splash::LoadingParts parts = splash::loading_parts(settings_, f, loading_image_read_.load(std::memory_order_acquire), status_image_.width > 0);
    if (parts.any() && !loading_.shown) {
        loading_.shown = true;
        startup::mark("loading_screen_shown");
    }
    // what the composite and the loading pass draw this frame from
    const double drawn[] = {f.background_scale, f.scene_weight, f.logo.visible ? f.logo.alpha : -1.0, f.logo.rect.x0, f.logo.rect.x1, f.engine.visible ? f.engine.alpha : -1.0, parts.visible,
                            parts.indicator ? parts.head_cos : 0.0, parts.indicator ? parts.head_sin : 0.0, parts.bar ? std::floor(parts.progress * parts.layout.bar.width()) : -1.0, parts.text ? static_cast<double>(status_version_) : -1.0,
                            static_cast<double>(f.width), static_cast<double>(f.height)};
    const std::uint64_t picture = core::fnv1a64(std::string_view(reinterpret_cast<const char*>(drawn), sizeof drawn));
    const std::int64_t now = platform::monotonic_ns();
    ++loading_.frames;
    moving_.store(parts.indicator || picture_since_ < 0 || picture != picture_ || now - picture_since_ < kStillNs, std::memory_order_relaxed);
    if (picture_since_ >= 0 && picture == picture_) {
        if (now - picture_since_ > kStillNs) ++loading_.static_frames;
        stood(now - picture_since_);
        return;
    }
    if (picture_since_ >= 0) stood(now - picture_since_);
    picture_ = picture;
    picture_since_ = now;
}

double SplashStage::advance() {
    if (fixed_hz_ != 0) return static_cast<double>(frames_) / static_cast<double>(fixed_hz_);
    if (t0_ < 0 && presenter_->stages_pending()) return 0;  // the logos begin with the first picture that draws them
    const std::int64_t now = platform::monotonic_ns();
    if (t0_ < 0) t0_ = now;
    return static_cast<double>(now - t0_) / 1e9;
}

bool SplashStage::open_swapchain() {
    r::SwapchainDesc sd;
    sd.surface = platform::native_surface(window_);
    if (sd.surface.layer_or_hwnd == nullptr) return false;
    sd.width = width_;
    sd.height = height_;
    sd.format = format_;
    sd.vsync_count = vsync_;
    sd.pre_rotate = false;  // a few seconds at the start: the compositor turns the splash, the game's frames are drawn turned
    swapchain_ = device_->create_swapchain(sd);
    return swapchain_.valid();
}

void SplashStage::drop_swapchain(void* self) {
    SplashStage& s = *static_cast<SplashStage*>(self);
    if (!s.device_ || !s.swapchain_.valid()) return;
    s.device_->wait_idle();
    s.device_->destroy_swapchain(s.swapchain_);
    s.swapchain_ = {};
}

void SplashStage::surface_lost() { thread_.surface_lost(&SplashStage::drop_swapchain, this); }

splash::FrameParams SplashStage::drawn_frame() const {
    splash::FrameParams f = last_;
    if (on_d3d12_software_) f.loading.alpha = 0;
    return f;
}

void SplashStage::note_line(const splash::Presenter& presenter, std::uint32_t passes_before) {
    if (line_drawn_ || presenter.stats().loading_passes == passes_before) return;
    line_drawn_ = true;
    startup::mark("loading_line_drawn");
}

bool SplashStage::frame(std::string& error) {
    JAGE_PROFILE_ZONE("player.splash.frame", "player");
    if (!device_ || !presenter_) { error = "the splash is not open"; return false; }
    if (window_ != 0 && !swapchain_.valid() && !open_swapchain()) {
        if (fixed_hz_ == 0) platform::sleep_ns(8'000'000);  // no surface: no frame until it is back, and no busy loop
        return true;
    }
    const double at = advance();
    if (logos_end_asked_.load(std::memory_order_relaxed)) splash::end_logos(timeline_, at);
    last_ = splash::evaluate(timeline_, settings_, sizes_, at, -1, width_, height_);
    fill_loading(last_);
    device_->begin_frame();
    graph_->begin();
    rg::TextureId target;
    r::Format format = format_;
    if (swapchain_.valid()) {
        const r::TextureHandle image = device_->acquire_image(swapchain_);
        if (!image.valid()) {
            // no image now (a surface without a size, a swapchain being built): the next frame tries again, without a busy loop
            device_->end_frame();
            if (fixed_hz_ == 0) platform::sleep_ns(8'000'000);
            return true;
        }
        target = graph_->import_texture(image, r::ResourceState::Present, "splash-swapchain");
        const r::TextureDesc desc = device_->texture_desc(image);
        format = desc.format;
        if (desc.width != width_ || desc.height != height_) {
            // the image has the surface's size, which a window opened without one learns only here
            width_ = desc.width;
            height_ = desc.height;
            last_ = splash::evaluate(timeline_, settings_, sizes_, last_.time, -1, width_, height_);
            fill_loading(last_);
        }
    } else {
        target = graph_->import_texture(offscreen_, offscreen_state_, "splash-offscreen");
    }
    const std::uint32_t lines = presenter_->stats().loading_passes;
    presenter_->record(*graph_, target, format, drawn_frame());
    if (!presenter_->loading_error().empty() && !std::exchange(loading_failed_, true)) issues_.push_back("splash: " + presenter_->loading_error());
    graph_->export_resource(target, swapchain_.valid() ? r::ResourceState::Present : r::ResourceState::CopySource);
    if (!graph_->compile()) { device_->end_frame(); error = "the splash frame graph did not compile"; return false; }
    graph_->execute();
    if (swapchain_.valid()) device_->present(swapchain_);
    else offscreen_state_ = r::ResourceState::CopySource;
    device_->end_frame();
    if (frames_++ == 0) startup::mark("first_frame_presented");  // not before a window has its surface
    // the first picture may be the background colour alone
    if (!logo_drawn_ && presenter_->stats().composite_passes > 0 && ((last_.logo.visible && last_.logo.alpha > 0) || (last_.engine.visible && last_.engine.alpha > 0))) {
        logo_drawn_ = true;
        startup::mark("logos_drawn");
    }
    pictures_.fetch_add(1, std::memory_order_relaxed);
    if (swapchain_.valid()) {
        const std::int64_t now = platform::monotonic_ns();
        if (presented_ns_ != 0) interval_ns_.store(now - presented_ns_, std::memory_order_relaxed);
        presented_ns_ = now;
    }
    if (!logos_over_.load(std::memory_order_relaxed) && last_.time >= splash::logos_end(timeline_)) {
        startup::mark("logos_done");
        logos_over_.store(true, std::memory_order_release);
    }
    note_line(*presenter_, lines);
    presented(last_, last_.loading.alpha > 0);
    return true;
}

bool SplashStage::read_picture(std::vector<std::uint8_t>& rgba, std::uint32_t& width, std::uint32_t& height, std::string& error) {
    if (!device_ || !presenter_ || frames_ == 0 || thread_.running()) { error = "the splash shows none"; return false; }
    if (!presenter_->render_to_image(drawn_frame(), rgba, error)) return false;
    width = last_.width;
    height = last_.height;
    return true;
}

void SplashStage::resize(std::uint32_t width, std::uint32_t height) {
    if (!device_ || width == 0 || height == 0 || (width == width_ && height == height_)) return;
    device_->wait_idle();
    if (graph_) graph_->trim(0);
    if (swapchain_.valid()) {
        device_->resize_swapchain(swapchain_, width, height);
    } else if (offscreen_.valid()) {
        // an offscreen splash draws into a target of the new size
        r::TextureDesc td;
        td.width = width;
        td.height = height;
        td.format = format_;
        td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::CopySource;
        td.name = "splash-offscreen";
        device_->destroy(offscreen_);
        offscreen_ = device_->create_texture(td);
        offscreen_state_ = r::ResourceState::Common;
    }
    width_ = width;
    height_ = height;
    // a window that had no size at open (Android before its surface) gets the drawing its size draws
    assets::Image engine;
    splash::LogoStrip strip;
    std::string error;
    if (presenter_ && settings_.show_engine_logo && splash::engine_logo_for(settings_, std::min(width, height), engine, error, &strip) && engine.height != images_.engine.height) {
        const std::lock_guard lock(images_mutex_);
        images_.engine = std::move(engine);
        images_.strip = std::move(strip);
        presenter_->set_engine_logo(images_.engine, images_.strip);
        sizes_ = images_.sizes();
    }
}

bool SplashStage::prepare_fade(r::Device& device, bool hdr, std::string& error) {
    fade_ = std::make_unique<splash::Presenter>(device);
    {
        const std::lock_guard lock(images_mutex_);  // resize may swap the engine logo meanwhile
        if (!fade_->init(settings_, images_, error)) return false;
    }
    // only a loading screen in play draws the loading image, and only this presenter draws one
    assets::Image loading;
    if (splash::load_loading_image(settings_, folder_, loading, fade_issues_)) {
        fade_->set_loading_source(loading);
        loading_image_read_.store(true, std::memory_order_release);
    }
    if (!fade_->prepare_loading(target_format(device), error)) return false;
    if (!hdr || !device.capabilities().hdr_targets || !device.supports_format(r::Format::RGBA16Float, r::TextureUsage::RenderTarget)) return true;
    return fade_->prepare_loading(r::Format::RGBA16Float, error);
}

void SplashStage::warm_fade(rg::Graph& graph, rg::TextureId target, r::Format format, rg::TextureId scene, std::uint32_t width, std::uint32_t height) {
    if (!fade_) return;
    // half through the final fade with the loading screen up: the composite reads the scene and the loading pass draws
    splash::ImageSizes sizes;
    {
        const std::lock_guard lock(images_mutex_);
        sizes = sizes_;
    }
    splash::FrameParams f = splash::evaluate(timeline_, settings_, sizes, timeline_.total + 1.0, timeline_.total + 1.0 - 0.5 * splash::kFinalFadeSeconds, width, height);
    f.loading.progress = 0.5;
    f.loading.start = false;  // the in-play variant: ring, bar and image, so the loading pass of this format stands for scene loads too
    fade_->record(graph, target, format, f, scene, false);
}

void SplashStage::hand_over() {
    if (!device_) return;
    device_->wait_idle();
    presenter_.reset();
    lazy_pipelines_.reset();
    if (graph_) graph_->release();
    graph_.reset();
    if (offscreen_.valid()) device_->destroy(offscreen_);
    if (swapchain_.valid()) device_->destroy_swapchain(swapchain_);
    offscreen_ = {};
    swapchain_ = {};
    device_->wait_idle();
    device_.reset();
    handed_ = true;
    status_on_fade_ = false;
    if (!fade_) done_ = true;
}

void SplashStage::release() {
    // the fade starts with the frame recorded next
    if (scene_ready_ >= 0) return;
    scene_ready_ = fixed_hz_ != 0 ? static_cast<double>(frames_) / static_cast<double>(fixed_hz_) : std::max(last_.time, static_cast<double>(platform::monotonic_ns() - t0_) / 1e9);
    // a hold let go while its cover still came in: the fade goes on from where the cover was
    uncover_from_ = cover_from_ > 0 ? last_.scene_weight : 0;
    cover_from_ = 0;
}

void SplashStage::hold_fade() {
    if (!fading()) return;
    cover_from_ = last_.scene_weight;
    cover_t0_ = std::max(advance(), scene_ready_);
    scene_ready_ = -1;
}

void SplashStage::finish_start() {
    if (!fade_) return;
    fade_->release_logos();
    for (assets::Image& logo : images_.logos) logo.pixels = {};
    images_.engine.pixels = {};
    images_.strip.image.pixels = {};
    images_.background.pixels = {};
    images_.background_portrait.pixels = {};
    picture_since_ = -1;
}

void SplashStage::play_wanted(bool wanted) {
    play_wanted_ = wanted;
    if (!wanted || play_covering() || !handed_ || !done_ || !fade_) return;
    play_from_ = play_ == Play::Out ? last_.scene_weight : 1.0;
    play_ = Play::In;
    play_t0_ = platform::monotonic_ns();
    play_frames_ = 0;
    play_out_ = 0;
}

double SplashStage::play_time() const {
    if (fixed_hz_ != 0) return static_cast<double>(play_frames_) / static_cast<double>(fixed_hz_);
    return static_cast<double>(platform::monotonic_ns() - play_t0_) / 1e9;
}

void SplashStage::record_fade(rg::Graph& graph, rg::TextureId target, r::Format format, rg::TextureId scene, std::uint32_t width, std::uint32_t height, std::int64_t first_input_ns) {
    if (!fade_) return;
    width_ = width;
    height_ = height;
    if (!done_) {
        const double t = std::max(advance(), scene_ready_);
        const double ready = splash_fade_start(scene_ready_, first_input_ns, t0_, fixed_hz_, t);
        last_ = splash::evaluate(timeline_, settings_, sizes_, t, ready, width, height);
        if (scene_ready_ < 0 && cover_from_ > 0) {
            // a fade held again: the scene goes under the cover as the loading screen in play comes in
            const double u = (t - cover_t0_) / splash::kLoadingFadeSeconds;
            last_.scene_weight = cover_scene_weight(cover_from_, u);
            if (u >= 1.0) cover_from_ = 0;
        } else if (uncover_from_ > 0) {
            if (last_.scene_weight >= uncover_from_) uncover_from_ = 0;
            else last_.scene_weight = uncover_from_;
        }
        if (weight_seen_) loading_.largest_weight_step = std::max(loading_.largest_weight_step, std::abs(last_.scene_weight - weight_was_));
        weight_seen_ = true;
        weight_was_ = last_.scene_weight;
        fill_loading(last_);
        const std::uint32_t lines = fade_->stats().loading_passes;
        fade_->record(graph, target, format, drawn_frame(), scene, false);
        note_line(*fade_, lines);
        ++frames_;
        presented(last_, last_.loading.alpha > 0 && last_.fade_start < 0);
        if (last_.phase == splash::Phase::Done) done_ = true;
        return;
    }
    if (play_ == Play::None) return;
    // a loading screen in play: the background fades over the frame, covers it while the load runs and fades out as the splash does
    const double t = play_time();
    splash::FrameParams f;
    f.width = width;
    f.height = height;
    f.portrait = height > width;
    f.time = timeline_.total + t;
    f.phase = splash::Phase::Holding;
    f.background_time = timeline_.total;
    f.background_scale = timeline_.shown ? splash::background_scale(timeline_.total, timeline_.total, splash::background_zoom_rate(settings_)) : 1.0;
    f.loading.alpha = 1;
    f.loading.time = t;
    if (play_ == Play::In) {
        f.scene_weight = cover_scene_weight(play_from_, t / splash::kLoadingFadeSeconds);
        if (t >= splash::kLoadingFadeSeconds) play_ = Play::Covered;
    } else if (play_ == Play::Covered) {
        if (!play_wanted_) {
            play_ = Play::Out;
            play_out_ = t;
        }
    } else {
        const double u = (t - play_out_) / splash::kFinalFadeSeconds;
        f.phase = splash::Phase::Fading;
        f.scene_weight = splash::final_fade_weight(u);
        if (u >= 1.0) play_ = Play::None;
    }
    fill_loading(f);
    fade_->record(graph, target, format, f, scene, false);
    ++play_frames_;
    ++loading_.play_frames;
    presented(f, play_covering());
    last_ = f;
}

}  // namespace jage::player
