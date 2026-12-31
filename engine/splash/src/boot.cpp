// The boot sequence: first frame first, the loader behind it, the logo sequence, the final fade.
#include "jage/splash/boot.hpp"

#include <cstring>
#include <exception>

#include "jage/core/diagnostics.hpp"
#include "jage/core/exceptions.hpp"
#include "jage/core/profiler.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"

namespace jage::splash {
namespace r = jage::rhi;
namespace rg = jage::rendergraph;

core::json::Value BootReport::to_json() const {
    core::json::Object o;
    auto ms = [&](const char* key, std::int64_t ns) { o.emplace_back(key, ns < 0 ? core::json::Value(nullptr) : core::json::Value(static_cast<double>(ns - start_ns) / 1e6)); };
    ms("first_present_ms", first_present_ns);
    ms("load_started_ms", load_started_ns);
    ms("load_finished_ms", load_finished_ns);
    ms("prepared_ms", prepared_ns);
    ms("fade_started_ms", fade_started_ns);
    ms("done_ms", done_ns);
    o.emplace_back("frames", core::json::Value(static_cast<std::int64_t>(frames)));
    o.emplace_back("load_ok", core::json::Value(load_ok));
    if (!error.empty()) o.emplace_back("error", core::json::Value(error));
    return core::json::Value(std::move(o));
}

Boot::Boot(r::Device& device, BootDesc desc) : dev_(device), desc_(std::move(desc)), presenter_(device) {}

Boot::~Boot() {
    cancel_.store(true);  // a loader still waiting returns instead of holding the join
    platform::join_thread(loader_);
    dev_.wait_idle();
    if (graph_) graph_->release();
    if (offscreen_.valid()) dev_.destroy(offscreen_);
    if (readback_.valid()) dev_.destroy(readback_);
}

std::int64_t Boot::now() const { return desc_.clock ? desc_.clock() : platform::monotonic_ns(); }

bool Boot::begin(std::string& error) {
    report_.start_ns = now();
    if (!presenter_.init(desc_.settings, desc_.images, error)) return false;
    const std::vector<bool> present = desc_.images.present();
    timeline_ = build_timeline(desc_.settings, &present);
    sizes_ = desc_.images.sizes();
    graph_ = std::make_unique<rg::Graph>(dev_);
    // the first frame goes out before anything else of the engine starts
    if (!frame(error)) return false;
    report_.first_present_ns = now();
    core::emit(core::Severity::Info, "splash", "first frame presented");
    if (desc_.load) {
        report_.load_started_ns = now();
        // the loader's thread comes from the platform layer: a thread that cannot start is an error return, not an exception
        if (!platform::start_thread_with_stack(platform::ThreadKind::Work, desc_.loader_stack_bytes, [](void* self) { static_cast<Boot*>(self)->run_loader(); }, this, loader_)) {
            report_.load_ok = false;
            report_.error = "the loader thread could not start";
            error = "first scene failed to load: " + report_.error;
            core::emit(core::Severity::Error, "splash", error);
            return false;
        }
    } else {
        load_done_.store(true);
    }
    return true;
}

void Boot::run_loader() {
    JAGE_PROFILE_ZONE("splash.load", "splash");
    std::string e;
    bool ok = false;
#if JAGE_HAS_EXCEPTIONS
    // a game's callback may throw in a build with exceptions; JAGE code does not
    try {
        ok = desc_.load(e, cancel_);
    } catch (const std::exception& ex) {
        e = std::string("exception: ") + ex.what();
    } catch (...) {
        e = "exception of an unknown type";
    }
#else
    ok = desc_.load(e, cancel_);
#endif
    if (!ok && e.empty()) e = cancel_.load() ? "cancelled" : "load returned false";
    load_result_ = ok;
    load_error_ = std::move(e);
    load_done_.store(true);
}

bool Boot::run_prepare(std::string& e) {
    if (!desc_.prepare) return true;
#if JAGE_HAS_EXCEPTIONS
    try {
        return desc_.prepare(e);
    } catch (const std::exception& ex) {
        e = std::string("exception: ") + ex.what();
        return false;
    } catch (...) {
        e = "exception of an unknown type";
        return false;
    }
#else
    return desc_.prepare(e);
#endif
}

bool Boot::start_swapchain(r::SwapchainHandle swapchain, std::uint32_t width, std::uint32_t height, r::Format format, std::string& error) {
    swapchain_ = swapchain;
    width_ = width;
    height_ = height;
    format_ = format;
    return begin(error);
}

bool Boot::start_offscreen(std::uint32_t width, std::uint32_t height, std::string& error) {
    width_ = width;
    height_ = height;
    format_ = r::Format::RGBA8Unorm;
    r::TextureDesc td;
    td.width = width;
    td.height = height;
    td.format = format_;
    td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::CopySource;
    td.name = "boot-offscreen";
    offscreen_ = dev_.create_texture(td);
    r::BufferDesc rb;
    rb.size = static_cast<std::uint64_t>(r::texture_copy_pitch(width * 4)) * height;
    rb.memory = r::MemoryKind::Readback;
    rb.usage = r::BufferUsage::CopyDest;
    rb.name = "boot-readback";
    readback_ = dev_.create_buffer(rb);
    return begin(error);
}

void Boot::resize(std::uint32_t width, std::uint32_t height) {
    if (swapchain_.valid() && width > 0 && height > 0 && (width != width_ || height != height_)) {
        dev_.wait_idle();
        dev_.resize_swapchain(swapchain_, width, height);
        width_ = width;
        height_ = height;
    }
}

bool Boot::frame(std::string& error) {
    JAGE_PROFILE_ZONE("splash.frame", "splash");
    const std::int64_t ns = now();
    if (t0_ < 0) t0_ = ns;
    const double t = static_cast<double>(ns - t0_) / 1e9;
    if (load_done_.load() && report_.load_finished_ns < 0 && report_.first_present_ns >= 0) {
        platform::join_thread(loader_);
        report_.load_finished_ns = ns;
        report_.load_ok = load_result_;
        if (!load_result_) { report_.error = load_error_; error = "first scene failed to load: " + load_error_; core::emit(core::Severity::Error, "splash", error); return false; }
    }
    if (report_.load_finished_ns >= 0 && !prepared_) {
        // the scene's GPU objects on the main thread; the splash frame of this call goes out after it
        std::string e;
        const bool prepared_ok = run_prepare(e);
        if (!prepared_ok) { report_.load_ok = false; report_.error = e; error = "first scene failed to prepare: " + e; core::emit(core::Severity::Error, "splash", error); return false; }
        prepared_ = true;
        report_.prepared_ns = now();
        scene_ready_ = static_cast<double>(report_.prepared_ns - t0_) / 1e9;
        core::emit(core::Severity::Info, "splash", "first scene ready");
    }
    last_ = evaluate(timeline_, desc_.settings, sizes_, t, scene_ready_, width_, height_);
    if ((last_.phase == Phase::Fading || last_.phase == Phase::Done) && report_.fade_started_ns < 0) report_.fade_started_ns = ns;
    dev_.begin_frame();
    graph_->begin();
    r::TextureHandle image;
    rg::TextureId target;
    if (swapchain_.valid()) {
        image = dev_.acquire_image(swapchain_);
        if (!image.valid()) { dev_.end_frame(); error = "swapchain image unavailable"; return false; }
        target = graph_->import_texture(image, r::ResourceState::Present, "boot-swapchain");
    } else {
        target = graph_->import_texture(offscreen_, offscreen_state_, "boot-offscreen");
    }
    rg::TextureId scene;
    if (prepared_ && last_.scene_weight > 0 && desc_.render_scene) {
        r::TextureDesc sd;
        sd.width = width_;
        sd.height = height_;
        sd.format = desc_.scene_format;
        sd.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::Bindless | r::TextureUsage::CopyDest;
        sd.name = "boot-scene";
        scene = graph_->create_texture(sd);
        desc_.render_scene(*graph_, scene, width_, height_);
    }
    presenter_.record(*graph_, target, format_, last_, scene, desc_.scene_linear);
    graph_->export_resource(target, swapchain_.valid() ? r::ResourceState::Present : r::ResourceState::CopySource);
    if (!graph_->compile()) { dev_.end_frame(); error = "splash frame graph did not compile"; return false; }
    graph_->execute();
    if (swapchain_.valid()) {
        dev_.present(swapchain_);
    } else {
        offscreen_state_ = r::ResourceState::CopySource;
        dev_.wait_idle();
        r::CommandList* cl = dev_.create_command_list(r::QueueType::Graphics, "boot-readback");
        cl->begin();
        r::TextureRegion all;
        const std::uint32_t row = width_ * 4, pitch = r::texture_copy_pitch(row);
        cl->copy_texture_to_buffer(offscreen_, all, readback_, 0, pitch);
        cl->end();
        r::CommandList* lists[] = {cl};
        dev_.wait(r::QueueType::Graphics, dev_.submit(r::QueueType::Graphics, lists));
        pixels_.resize(static_cast<std::size_t>(width_) * height_ * 4);
        const void* mapped = dev_.map(readback_);
        if (mapped != nullptr) for (std::uint32_t y = 0; y < height_; ++y) std::memcpy(pixels_.data() + static_cast<std::size_t>(y) * row, static_cast<const std::uint8_t*>(mapped) + static_cast<std::size_t>(y) * pitch, row);
        dev_.unmap(readback_);
        dev_.destroy_command_list(cl);
        for (std::size_t i = 3; i < pixels_.size(); i += 4) pixels_[i] = 255;
    }
    dev_.end_frame();
    core::mark_frame();
    ++report_.frames;
    if (last_.phase == Phase::Done && !finished_) {
        finished_ = true;
        report_.done_ns = now();
        core::emit(core::Severity::Info, "splash", "splash finished, the first scene is shown");
    }
    return true;
}

}  // namespace jage::splash
