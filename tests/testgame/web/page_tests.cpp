// The browser platform layer in a real page (manual 04, "Web"): the canvas window, DOM events through stand-ins, the presenter, fetch, Web Audio.
#include <emscripten/em_asm.h>

#include <atomic>
#include <cstdio>
#include <string>
#include <vector>

#include "jage/audio/voice.hpp"
#include "jage/framework/storage.hpp"
#include "jage/audio/device.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"
#include "jage/platform/web.hpp"
#include "jage/platform/window.hpp"

namespace jage::audio {
void link_webaudio() noexcept;  // the registration Engine::start makes, here without an engine
}

namespace p = jage::platform;

namespace {

int g_failed = 0;

void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "pass" : "FAIL", what);
    if (!ok) ++g_failed;
}

std::vector<p::Event> events_for(double seconds) {
    std::vector<p::Event> all, frame;
    const std::int64_t end = p::monotonic_ns() + static_cast<std::int64_t>(seconds * 1e9);
    while (p::monotonic_ns() < end) {
        (void)p::poll_events(frame);
        all.insert(all.end(), frame.begin(), frame.end());
        p::sleep_ns(5'000'000);
    }
    return all;
}

const p::Event* find(const std::vector<p::Event>& events, p::EventType type) {
    for (const p::Event& e : events)
        if (e.type == type) return &e;
    return nullptr;
}

struct Frames {
    std::atomic<int> count{0};
    std::atomic<bool> on_canvas_thread{false};
};

bool presenter_frame(double, void* user) {
    auto& f = *static_cast<Frames*>(user);
    return f.count.fetch_add(1) + 1 < 10;
}

void presenter_thread(void* user) {
    auto& f = *static_cast<Frames*>(user);
    // the canvas came with the thread: the page's OffscreenCanvas is this worker's
    f.on_canvas_thread.store(EM_ASM_INT({ return typeof OffscreenCanvas !== 'undefined' && typeof GL !== 'undefined' && Object.keys(GL.offscreenCanvases).length > 0 ? 1 : 0; }) != 0);
    (void)p::web::run_presenter(&presenter_frame, user);
}

struct Tone {
    std::atomic<std::uint64_t> frames{0};
};

void render(void* user, float* out, std::uint32_t frames, std::uint32_t channels, std::int64_t) {
    static_cast<Tone*>(user)->frames.fetch_add(frames);
    for (std::uint32_t i = 0; i < frames * channels; ++i) out[i] = 0.0f;
}

// a game's saves and key values as the framework keeps them, whose commit is Ok only when the page's folder is written
void game_saves(bool after) {
    using R = jage::framework::PlatformResult;
    jage::framework::Storage files;
    jage::framework::KeyValueStore values(files, "settings");
    jage::framework::Bytes data;
    if (!after) {
        check(files.write("local", "slot", "data", {4, 7, 11}) == R::Ok && !files.dirty(), "a game's save is Ok once the browser holds it");
        check(values.load() == R::Ok && values.set("volume", "low") && values.save() == R::Ok && !files.dirty(), "a game's key values are Ok once the browser holds them");
        return;
    }
    check(files.read("local", "slot", "data", data) == R::Ok && data == jage::framework::Bytes{4, 7, 11}, "the game's save reads back after the reload");
    const jage::core::json::Value* volume = values.load() == R::Ok ? values.get("volume") : nullptr;
    check(volume != nullptr && volume->as_string() == "low", "the game's key values read back after the reload");
}

const std::vector<std::uint8_t> kSlot = {'s', 'a', 'v', 'e', 0, 1, 2, 3, 255};
constexpr int kReload = 77;  // page_tests.html opens the page again with --after-reload

// the second start of the page: what the first saved came back from the origin private file system
int after_reload() {
    p::set_application_name("jage-page-tests");
    const std::string root = p::persistent_data_path();
    std::vector<std::uint8_t> slot;
    check(root == "/persistent/jage-page-tests", "the persistent data path is in the persistent folder");
    check(p::read_file(root + "/saves/slot1.bin", slot) && slot == kSlot, "the save file written before the reload reads back after it");
    check(p::preference("score").value_or("") == "4711", "the preference saved before the reload reads back after it");
    game_saves(true);
    std::printf("web page tests after reload: %d failed\n", g_failed);
    return g_failed == 0 ? 0 : 1;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc > 1 && std::string(argv[1]) == "--after-reload") return after_reload();
    check(p::web::host_info().host == p::web::Host::Worker && p::web::host_info().cross_origin_isolated, "the engine's main runs on a worker of an isolated page");
    check(p::init() && p::has_display(), "init finds the canvas");
    const p::WindowId w = p::create_window({});
    check(w != 0, "the canvas is the window");
    std::uint32_t fw = 0, fh = 0;
    p::framebuffer_size(w, fw, fh);
    const float ratio = p::dpi_scale(w);
    std::printf("framebuffer %ux%u ratio %.2f\n", fw, fh, static_cast<double>(ratio));
    check(ratio == 2.0f && fw == 640 && fh == 400, "the drawing buffer is the canvas's CSS box of 320x200 times the device pixel ratio of 2");
    (void)events_for(0.1);

    // stand-ins: the page's main thread dispatches the events a user would cause
    MAIN_THREAD_EM_ASM({ jageStandIns(); });
    const std::vector<p::Event> got = events_for(1.0);
    const p::Event* down = find(got, p::EventType::KeyDown);
    check(down != nullptr && down->key == p::Key::W && down->native_key == 87, "keydown KeyW arrives as Key::W");
    check(find(got, p::EventType::KeyUp) != nullptr, "keyup arrives");
    const p::Event* text = find(got, p::EventType::Text);
    check(text != nullptr && text->codepoint == 'w', "the key's text arrives as the code point w");
    const p::Event* md = find(got, p::EventType::MouseDown);
    check(md != nullptr && md->button == p::MouseButton::Right && md->x == 30.0f && md->y == 40.0f, "mousedown button 2 at 30,40 is the right button at 30,40");
    check(find(got, p::EventType::MouseUp) != nullptr, "mouseup on the window arrives");
    const p::Event* wheel = find(got, p::EventType::MouseScroll);
    check(wheel != nullptr && wheel->y == -1.0f, "a wheel notch down is a scroll of -1");
    const p::Event* touch = find(got, p::EventType::TouchBegan);
    check(touch != nullptr && touch->touch == 7 && touch->x == 50.0f && touch->y == 60.0f, "touchstart of finger 7 at 50,60");
    const p::Event* resize = find(got, p::EventType::WindowResize);
    check(resize != nullptr && resize->width == 320 && resize->height == 400, "a resize to 160 CSS pixels wide is 320 pixels at ratio 2");
    check(find(got, p::EventType::WindowMinimize) != nullptr && find(got, p::EventType::WindowBlur) != nullptr && !p::window_focused(w),
          "a hidden tab minimises the window and takes its focus, so the player holds the game");

    Frames frames;
    p::ThreadHandle presenter{};
    check(p::web::start_canvas_thread(&presenter_thread, &frames, presenter), "the presenter's thread starts with the canvas");
    p::join_thread(presenter);
    check(frames.count.load() == 10, "run_presenter calls the frame once a display frame until it returns false");
    check(frames.on_canvas_thread.load(), "the presenter's thread owns the canvas");

    std::vector<std::byte> bytes;
    std::string error;
    const bool fetched = p::web::fetch_bytes("page_tests.html", bytes, error);
    check(fetched && bytes.size() > 100 && static_cast<char>(bytes[0]) == '<', "a file of the page's origin is fetched into memory");
    check(p::web::fetch_to_file("page_tests.html", "/packs/game/page.bin", error), "a fetched file is written to the in-memory file system");
    std::FILE* f = std::fopen("/packs/game/page.bin", "rb");
    std::size_t read = 0;
    if (f != nullptr) {
        std::vector<char> back(bytes.size() + 1);
        read = std::fread(back.data(), 1, back.size(), f);
        std::fclose(f);
    }
    check(read == bytes.size(), "the engine's file calls read the fetched pack back");
    check(!p::web::fetch_bytes("no-such-pack.bin", bytes, error) && error.find("404") != std::string::npos, "a missing pack is an error that names the answer");

    check(jage::audio::microphones().empty() && !jage::audio::open_microphone(""), "the web player offers playback without capture");
    jage::audio::link_webaudio();
    Tone tone;
    jage::audio::DeviceDesc desc;
    desc.backend = "webaudio";
    std::unique_ptr<jage::audio::Device> device = jage::audio::open_device(desc, &render, &tone, error);
    if (device == nullptr) std::printf("webaudio: %s\n", error.c_str());
    check(device != nullptr, "the Web Audio device opens");
    if (device != nullptr) {
        check(device->start(error), "the Web Audio device starts");
        p::sleep_ns(1'000'000'000);
        const jage::audio::DeviceInfo info = device->info();
        const std::uint64_t pulled = tone.frames.load();
        std::printf("webaudio %s %u Hz, %llu frames in 1 s\n", info.backend.c_str(), info.rate, static_cast<unsigned long long>(pulled));
        check(info.backend == "webaudio" && info.rate == 48000, "the context runs at the mixer's 48 kHz");
        check(pulled >= 24000 && pulled <= 60000, "the worklet consumes the rendered frames at the context's rate");
        device->stop();
        device.reset();
        device = jage::audio::open_device(desc, &render, &tone, error);
        check(device && device->start(error), "a new output opens while the old context closes");
        device.reset();
    }
    p::set_application_name("jage-page-tests");
    const std::string root = p::persistent_data_path();
    check(root == "/persistent/jage-page-tests", "the persistent data path is in the persistent folder");
    check(p::create_directories(root + "/saves") && p::write_file(root + "/saves/slot1.bin", kSlot), "a save file is written through the engine's file calls");
    p::set_preference("score", "4711");
    check(p::save_preferences(), "the preferences are saved");
    game_saves(false);
    // the tab is hidden (the stand-ins' state): its flush starts, flush_persistent waits for it and one more
    MAIN_THREAD_EM_ASM({ document.dispatchEvent(new Event('visibilitychange')); });
    check(p::web::flush_persistent(10.0), "the persistent folder is written to the origin private file system");
    p::destroy_window(w);
    p::shutdown();
    std::printf("web page tests: %d failed\n", g_failed);
    return g_failed == 0 ? kReload : 1;
}
