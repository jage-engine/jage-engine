// Android window system: the activity's one window over native_app_glue, its lifecycle, touch and keys (manual 04, "Android").
#include <android/api-level.h>
#include <android/choreographer.h>
#include <android/configuration.h>
#include <android/input.h>
#include <android/keycodes.h>
#include <android/looper.h>
#include <android/native_activity.h>
#include <android/native_window.h>
#include <android/window.h>
#include <android_native_app_glue.h>
#include <dlfcn.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <string>
#include <thread>
#include <chrono>

#include "android_internal.hpp"
#include "android_translate.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/saturate.hpp"
#include "jage/platform/haptics.hpp"
#include "jage/platform/java.hpp"
#include "jage/platform/app_icon.hpp"
#include "jage/platform/app_menu.hpp"
#include "jage/platform/backend.hpp"
#include "jage/platform/java.hpp"
#include "jage/platform/time.hpp"
#include "jage/platform/display_rate.hpp"
#include "jage/platform/window.hpp"

namespace jage::platform {
namespace android {
namespace {

#define JAGE_ANDROID_KEY_ASSERT(name, code, key) static_assert(AKEYCODE_##name == (code), "AKEYCODE_" #name);
JAGE_ANDROID_KEYS(JAGE_ANDROID_KEY_ASSERT)
#undef JAGE_ANDROID_KEY_ASSERT

static_assert(static_cast<int>(Command::InputChanged) == APP_CMD_INPUT_CHANGED);
static_assert(static_cast<int>(Command::InitWindow) == APP_CMD_INIT_WINDOW);
static_assert(static_cast<int>(Command::TermWindow) == APP_CMD_TERM_WINDOW);
static_assert(static_cast<int>(Command::WindowResized) == APP_CMD_WINDOW_RESIZED);
static_assert(static_cast<int>(Command::WindowRedrawNeeded) == APP_CMD_WINDOW_REDRAW_NEEDED);
static_assert(static_cast<int>(Command::ContentRectChanged) == APP_CMD_CONTENT_RECT_CHANGED);
static_assert(static_cast<int>(Command::GainedFocus) == APP_CMD_GAINED_FOCUS);
static_assert(static_cast<int>(Command::LostFocus) == APP_CMD_LOST_FOCUS);
static_assert(static_cast<int>(Command::ConfigChanged) == APP_CMD_CONFIG_CHANGED);
static_assert(static_cast<int>(Command::LowMemory) == APP_CMD_LOW_MEMORY);
static_assert(static_cast<int>(Command::Start) == APP_CMD_START);
static_assert(static_cast<int>(Command::Resume) == APP_CMD_RESUME);
static_assert(static_cast<int>(Command::SaveState) == APP_CMD_SAVE_STATE);
static_assert(static_cast<int>(Command::Pause) == APP_CMD_PAUSE);
static_assert(static_cast<int>(Command::Stop) == APP_CMD_STOP);
static_assert(static_cast<int>(Command::Destroy) == APP_CMD_DESTROY);
static_assert(kKeyActionDown == AKEY_EVENT_ACTION_DOWN && kKeyActionUp == AKEY_EVENT_ACTION_UP);
static_assert(kMetaShift == AMETA_SHIFT_ON && kMetaAlt == AMETA_ALT_ON && kMetaCtrl == AMETA_CTRL_ON && kMetaMeta == AMETA_META_ON);
static_assert(kMotionActionMask == AMOTION_EVENT_ACTION_MASK && kMotionPointerIndexMask == AMOTION_EVENT_ACTION_POINTER_INDEX_MASK);
static_assert(kMotionPointerIndexShift == AMOTION_EVENT_ACTION_POINTER_INDEX_SHIFT);
static_assert(kMotionDown == AMOTION_EVENT_ACTION_DOWN && kMotionUp == AMOTION_EVENT_ACTION_UP && kMotionMove == AMOTION_EVENT_ACTION_MOVE);
static_assert(kMotionCancel == AMOTION_EVENT_ACTION_CANCEL && kMotionPointerDown == AMOTION_EVENT_ACTION_POINTER_DOWN && kMotionPointerUp == AMOTION_EVENT_ACTION_POINTER_UP);
static_assert(kMotionHoverMove == AMOTION_EVENT_ACTION_HOVER_MOVE && kMotionHoverEnter == AMOTION_EVENT_ACTION_HOVER_ENTER && kMotionHoverExit == AMOTION_EVENT_ACTION_HOVER_EXIT);
static_assert(kAxisOrientation == AMOTION_EVENT_AXIS_ORIENTATION && kAxisTilt == AMOTION_EVENT_AXIS_TILT);
static_assert(kToolTypeUnknown == AMOTION_EVENT_TOOL_TYPE_UNKNOWN && kToolTypeFinger == AMOTION_EVENT_TOOL_TYPE_FINGER && kToolTypeStylus == AMOTION_EVENT_TOOL_TYPE_STYLUS && kToolTypeMouse == AMOTION_EVENT_TOOL_TYPE_MOUSE && kToolTypeEraser == AMOTION_EVENT_TOOL_TYPE_ERASER);
static_assert(kButtonStylusPrimary == AMOTION_EVENT_BUTTON_STYLUS_PRIMARY && kButtonStylusSecondary == AMOTION_EVENT_BUTTON_STYLUS_SECONDARY);
static_assert(kSourceTouchscreen == AINPUT_SOURCE_TOUCHSCREEN && kSourceStylus == AINPUT_SOURCE_STYLUS);
static_assert(kDensityDefault == ACONFIGURATION_DENSITY_DEFAULT && kDensityMedium == ACONFIGURATION_DENSITY_MEDIUM);
static_assert(kDensityAny == ACONFIGURATION_DENSITY_ANY && kDensityNone == ACONFIGURATION_DENSITY_NONE);
static_assert(kKeycodeVolumeUp == AKEYCODE_VOLUME_UP && kKeycodeVolumeDown == AKEYCODE_VOLUME_DOWN && kKeycodeVolumeMute == AKEYCODE_VOLUME_MUTE);
static_assert(kKeycodeBack == AKEYCODE_BACK);

constexpr WindowId kWindow = 1;
constexpr std::size_t kMaxPointers = 32;  // Android pointer ids are 0 to 31

struct Display {
    AChoreographer* choreographer = nullptr;
    std::int64_t refresh_ns = 0, period_ns = 0;  // the refresh rate callback's period, the period the ticks measure
    std::int64_t tick_ns = 0, delay_ns = 0;      // the newest callback's tick and how long after it the callback ran
    std::int64_t anchor_ns = 0, frame_tick_ns = 0;
    int predicted = 0;
    bool posted = false, measured = false, refresh_registered = false;
};

// One activity's glue and window, made by its android_main; the choreographer is its thread's
struct Instance {
    android_app* app = nullptr;
    Activity activity;          // the lifecycle the window's thread applies the commands to
    PublishedLifecycle shared;  // what every other thread reads
    std::atomic<ANativeWindow*> surface{nullptr};  // the window a swapchain may use, read by the splash's thread
    Display display;
};

struct Process {
    std::atomic<Instance*> running{nullptr};
    ActivityTurns turns;
    bool window_created = false;
    std::string files, cache, external;
};

Process& process() {
    static Process p;
    return p;
}

constinit thread_local Instance* t_own = nullptr;

// The activity whose game runs; between two games an empty one
Instance& state() {
    static Instance none;
    Instance* in = process().running.load(std::memory_order_acquire);
    return in != nullptr ? *in : none;
}

Instance& instance_of(const android_app* a) { return *static_cast<Instance*>(a->userData); }

void surface_size(const android_app* a, std::uint32_t& width, std::uint32_t& height) {
    width = height = 0;
    if (a->window == nullptr) return;
    width = static_cast<std::uint32_t>(std::max(0, ANativeWindow_getWidth(a->window)));
    height = static_cast<std::uint32_t>(std::max(0, ANativeWindow_getHeight(a->window)));
}

// the glue refreshes its configuration before APP_CMD_CONFIG_CHANGED reaches the app
float density_scale(const android_app* a) {
    return a->config != nullptr ? dpi_scale_from_density(AConfiguration_getDensity(a->config)) : 1.0f;
}

void display_size(const android_app* a, Lifecycle& life) {
    if (a->config != nullptr) apply_display(life, AConfiguration_getScreenWidthDp(a->config), AConfiguration_getScreenHeightDp(a->config));
}

void refresh_display_rate_from_java() noexcept;

void on_command(android_app* a, std::int32_t cmd) {
    if (cmd < 0 || cmd > static_cast<std::int32_t>(Command::Destroy)) return;
    const auto command = static_cast<Command>(cmd);
    Instance& in = instance_of(a);
    const bool running = in.activity.running;
    if (command == Command::TermWindow) {
        in.surface.store(nullptr, std::memory_order_release);  // no swapchain starts on it now
        if (running) backend::surface_lost(kWindow);           // the glue clears the window when this returns
    }
    std::uint32_t width = 0, height = 0;
    if (command != Command::TermWindow) surface_size(a, width, height);
    std::vector<Event> events;
    apply_activity_command(in.activity, command, width, height, density_scale(a), kWindow, events);
    display_size(a, in.activity.life);
    in.shared.publish(in.activity.life);
    in.surface.store(in.activity.life.surface ? a->window : nullptr, std::memory_order_release);
    if (!running) return;  // a later activity's commands wait in its own state until its game begins
    backend::set_application_suspended(!in.activity.life.resumed);
    if (command == Command::LostFocus || command == Command::Pause || command == Command::Stop || command == Command::Destroy)
        backend::window_deactivated(kWindow);
    if (command == Command::ConfigChanged) refresh_display_rate_from_java();
    for (const Event& e : events) backend::queue_event(e);
}

std::int32_t on_input(android_app* a, AInputEvent* event) {
    if (!instance_of(a).activity.running) return 0;
    if (pad_input(event)) return 1;
    const std::int32_t type = AInputEvent_getType(event);
    if (type == AINPUT_EVENT_TYPE_KEY) {
        KeyInput in;
        in.action = AKeyEvent_getAction(event);
        in.keycode = AKeyEvent_getKeyCode(event);
        in.meta = AKeyEvent_getMetaState(event);
        in.repeat = AKeyEvent_getRepeatCount(event);
        if (in.keycode == kKeycodeBack && back_by_callback()) return 1;
        Event e;
        if (!translate_key(in, kWindow, e)) return 0;
        backend::queue_event(e);
        return key_goes_on_to_the_system(in.keycode) ? 0 : 1;
    }
    if (type == AINPUT_EVENT_TYPE_MOTION) {
        static std::vector<Event> events;
        events.clear();
        PointerSample pointers[kMaxPointers];
        const std::size_t count = std::min(AMotionEvent_getPointerCount(event), kMaxPointers);
        for (std::size_t i = 0; i < count; ++i) {
            pointers[i].id = AMotionEvent_getPointerId(event, i);
            pointers[i].x = AMotionEvent_getX(event, i);
            pointers[i].y = AMotionEvent_getY(event, i);
            pointers[i].pressure = AMotionEvent_getPressure(event, i);
            pointers[i].tool_type = AMotionEvent_getToolType(event, i);
            pointers[i].touch_major = AMotionEvent_getTouchMajor(event, i);
            pointers[i].touch_minor = AMotionEvent_getTouchMinor(event, i);
            pointers[i].tilt = AMotionEvent_getAxisValue(event, AMOTION_EVENT_AXIS_TILT, i);
            pointers[i].orientation = AMotionEvent_getAxisValue(event, AMOTION_EVENT_AXIS_ORIENTATION, i);
        }
        const std::int32_t action = AMotionEvent_getAction(event);
        const std::int32_t source = AInputEvent_getSource(event);
        const std::int32_t buttons = AMotionEvent_getButtonState(event);
        const float scale = instance_of(a).activity.life.scale;
        if ((action & AMOTION_EVENT_ACTION_MASK) == AMOTION_EVENT_ACTION_MOVE && count > 0) {
            const std::size_t history = AMotionEvent_getHistorySize(event);
            PointerSample slice[kMaxPointers];
            for (std::size_t h = 0; h < history; ++h) {
                for (std::size_t i = 0; i < count; ++i) {
                    slice[i].id = pointers[i].id;
                    slice[i].x = AMotionEvent_getHistoricalX(event, i, h);
                    slice[i].y = AMotionEvent_getHistoricalY(event, i, h);
                    slice[i].pressure = AMotionEvent_getHistoricalPressure(event, i, h);
                    slice[i].tool_type = pointers[i].tool_type;
                    slice[i].touch_major = AMotionEvent_getHistoricalTouchMajor(event, i, h);
                    slice[i].touch_minor = AMotionEvent_getHistoricalTouchMinor(event, i, h);
                    slice[i].tilt = AMotionEvent_getHistoricalAxisValue(event, AMOTION_EVENT_AXIS_TILT, i, h);
                    slice[i].orientation = AMotionEvent_getHistoricalAxisValue(event, AMOTION_EVENT_AXIS_ORIENTATION, i, h);
                }
                MotionInput hist_in;
                hist_in.action = kMotionMove;
                hist_in.source = source;
                hist_in.pointers = std::span<const PointerSample>(slice, count);
                hist_in.scale = scale;
                hist_in.button_state = buttons;
                if (!translate_motion(hist_in, kWindow, events)) return 0;
            }
        }
        MotionInput in;
        in.action = action;
        in.source = source;
        in.pointers = std::span<const PointerSample>(pointers, count);
        in.scale = scale;
        in.button_state = buttons;
        if (!translate_motion(in, kWindow, events)) return 0;
        for (const Event& e : events) backend::queue_event(e);
        return 1;
    }
    return 0;
}

void native_wait(double timeout_seconds) {
    const double ms = std::ceil(timeout_seconds * 1000.0);
    pump(ms >= 2147483647.0 ? -1 : static_cast<int>(ms));
}

void native_wake() noexcept {
    if (android_app* a = state().app) ALooper_wake(a->looper);
}

// The display's ticks: a choreographer callback every kPredictedFrames + 1 frames, the frames between start on its cadence.
constexpr int kPredictedFrames = 30;

using PostFrameCallback64Fn = void (*)(AChoreographer*, AChoreographer_frameCallback64, void*);
using RegisterRefreshRateFn = void (*)(AChoreographer*, AChoreographer_refreshRateCallback, void*);

struct ChoreographerApi {
    PostFrameCallback64Fn post64 = nullptr;
    RegisterRefreshRateFn register_refresh = nullptr, unregister_refresh = nullptr;
};

const ChoreographerApi& choreographer_api() noexcept {
    static const ChoreographerApi api = [] {
        ChoreographerApi a;
        const int level = android_get_device_api_level();
        if (level >= 29) a.post64 = reinterpret_cast<PostFrameCallback64Fn>(::dlsym(RTLD_DEFAULT, "AChoreographer_postFrameCallback64"));
        if (level >= 30) {
            a.register_refresh = reinterpret_cast<RegisterRefreshRateFn>(::dlsym(RTLD_DEFAULT, "AChoreographer_registerRefreshRateCallback"));
            a.unregister_refresh = reinterpret_cast<RegisterRefreshRateFn>(::dlsym(RTLD_DEFAULT, "AChoreographer_unregisterRefreshRateCallback"));
        }
        return a;
    }();
    return api;
}

Display& display() { return state().display; }

void on_tick_at(std::int64_t frame_time_ns, std::int64_t now_ns, void* data) {
    Display& d = *static_cast<Display*>(data);
    d.tick_ns = frame_time_ns;
    d.delay_ns = std::max<std::int64_t>(0, now_ns - frame_time_ns);
    d.posted = false;
}

void on_tick(std::int64_t frame_time_ns, void* data) {
    on_tick_at(frame_time_ns, monotonic_ns(), data);
}

void on_tick32(long frame_time_ns, void* data) {
    const std::int64_t now = monotonic_ns();
    on_tick_at(unwrap_tick(frame_time_ns, now), now, data);
}

void on_refresh(std::int64_t period_ns, void* data) {
    Display& d = *static_cast<Display*>(data);
    if (period_ns == d.refresh_ns) return;
    d.refresh_ns = d.period_ns = period_ns;
    d.anchor_ns = 0;  // a new rate: two callbacks measure it before frames start between them
    d.measured = false;
}

// Below API 30: query Activity.getWindowManager().getDefaultDisplay().getRefreshRate() through platform::java.
std::int64_t query_display_refresh_ns() noexcept {
    namespace jv = jage::platform::java;
    if (!jv::available()) return 0;
    jv::Handle act = 0, act_cls = 0, wm_cls = 0, disp_cls = 0;
    if (jv::activity(act) != jv::Status::Ok) return 0;
    const jv::Ref act_ref(act);
    if (jv::find_class("android.app.Activity", act_cls) != jv::Status::Ok) return 0;
    const jv::Ref act_cls_ref(act_cls);
    jv::Member get_wm = 0;
    if (jv::find_member(act_cls, jv::MemberKind::Method, "getWindowManager", "()Landroid/view/WindowManager;", get_wm) != jv::Status::Ok) return 0;
    jv::Result wm_res;
    if (jv::call(get_wm, act, {}, wm_res) != jv::Status::Ok || wm_res.is_null()) return 0;
    const jv::Ref wm_ref(wm_res.as_object());
    if (jv::find_class("android.view.WindowManager", wm_cls) != jv::Status::Ok) return 0;
    const jv::Ref wm_cls_ref(wm_cls);
    jv::Member get_disp = 0;
    if (jv::find_member(wm_cls, jv::MemberKind::Method, "getDefaultDisplay", "()Landroid/view/Display;", get_disp) != jv::Status::Ok) return 0;
    jv::Result disp_res;
    if (jv::call(get_disp, wm_ref.get(), {}, disp_res) != jv::Status::Ok || disp_res.is_null()) return 0;
    const jv::Ref disp_ref(disp_res.as_object());
    if (jv::find_class("android.view.Display", disp_cls) != jv::Status::Ok) return 0;
    const jv::Ref disp_cls_ref(disp_cls);
    jv::Member get_rate = 0;
    if (jv::find_member(disp_cls, jv::MemberKind::Method, "getRefreshRate", "()F", get_rate) != jv::Status::Ok) return 0;
    jv::Result rate_res;
    if (jv::call(get_rate, disp_ref.get(), {}, rate_res) != jv::Status::Ok) return 0;
    return period_ns_from_refresh_hz(static_cast<float>(rate_res.as_real()));
}

void refresh_display_rate_from_java() noexcept {
    if (choreographer_api().register_refresh != nullptr) return;
    if (const std::int64_t period = query_display_refresh_ns(); period > 0) on_refresh(period, &display());
}

}  // namespace

std::int64_t pace_to_display(int vblanks) noexcept {
    Display& d = display();
    if (state().app == nullptr) return 0;
    const ChoreographerApi& api = choreographer_api();
    if (d.choreographer == nullptr) {
        d.choreographer = AChoreographer_getInstance();
        if (d.choreographer == nullptr) return 0;
        if (api.register_refresh != nullptr) {
            api.register_refresh(d.choreographer, &on_refresh, &d);
            d.refresh_registered = true;
        }
        else refresh_display_rate_from_java();
    }
    const std::int64_t start = monotonic_ns();
    // after a gap (a pause, the screen off) the display's phase may have moved: a callback finds it again
    const bool recent = start - d.frame_tick_ns < 8 * vblanks * d.period_ns;
    if (d.measured && d.predicted < kPredictedFrames && recent) {
        const std::int64_t tick = predicted_tick(d.frame_tick_ns, d.period_ns, vblanks, start, d.delay_ns);
        if (tick + d.delay_ns > start) sleep_ns(tick + d.delay_ns - start);
        d.frame_tick_ns = tick;
        ++d.predicted;
        return monotonic_ns() - start;
    }
    // a display that stops ticking (off, the activity hidden) ends the wait after three refreshes at 20 Hz per vblank
    const std::int64_t give_up = start + static_cast<std::int64_t>(vblanks) * 150'000'000;
    while (!tick_starts_frame(d.tick_ns, d.frame_tick_ns, d.period_ns, vblanks)) {
        if (!d.posted) {
            d.posted = true;
            if (api.post64 != nullptr) api.post64(d.choreographer, &on_tick, &d);
            else AChoreographer_postFrameCallback(d.choreographer, &on_tick32, &d);
        }
        const std::int64_t now = monotonic_ns();
        if (now >= give_up) return now - start;
        pump(static_cast<int>((give_up - now + 999'999) / 1'000'000));
    }
    // the nominal period may be a percent off the panel's: a first span of a few periods measures it, the later ones refine it
    const int span = d.measured ? 2 * (kPredictedFrames + 1) : 4;
    if (d.anchor_ns != 0 && d.tick_ns - d.anchor_ns < span * vblanks * d.period_ns) {
        d.period_ns = measured_period(d.anchor_ns, d.tick_ns, d.period_ns);
        d.measured = d.period_ns > 0;
    }
    d.anchor_ns = d.frame_tick_ns = d.tick_ns;
    d.predicted = 0;
    return monotonic_ns() - start;
}

android_app* app() noexcept { return state().app; }

void attach(android_app* a) {
    auto* in = new Instance;
    in->app = a;
    in->activity.life.scale = density_scale(a);
    display_size(a, in->activity.life);
    in->shared.publish(in->activity.life);
    t_own = in;
    a->userData = in;
    a->onAppCmd = &on_command;
    a->onInputEvent = &on_input;
    process().turns.arrive(in);
}

bool await_turn() {
    Instance& in = *t_own;
    for (bool told = false; !process().turns.holds(&in);) {
        if (in.app->destroyRequested != 0) return false;
        if (!told) core::emit(core::Severity::Info, "platform", "an earlier activity's game still runs in this process: this activity's game begins when it has ended");
        told = true;
        pump(20);
    }
    if (in.app->destroyRequested != 0) return false;
    begin_game(in.activity);
    process().running.store(&in, std::memory_order_release);
    backend::set_application_suspended(!in.activity.life.resumed);
    backend::set_native_wait(&native_wait, &native_wake);
    return true;
}

void announce_display() {
    const android_app* a = state().app;
    const std::int32_t density = a != nullptr && a->config != nullptr ? AConfiguration_getDensity(a->config) : 0;
    core::emit(core::Severity::Info, "platform", "display density " + std::to_string(density) + " dpi: " + std::to_string(state().activity.life.scale) + " pixels per point");
}

void detach() {
    Instance* in = t_own;
    if (in == nullptr) return;
    if (in->display.refresh_registered && choreographer_api().unregister_refresh != nullptr) choreographer_api().unregister_refresh(in->display.choreographer, &on_refresh, &in->display);
    Instance* self = in;
    if (process().running.compare_exchange_strong(self, nullptr, std::memory_order_acq_rel)) backend::set_native_wait(nullptr, nullptr);
    in->app->onAppCmd = nullptr;
    in->app->onInputEvent = nullptr;
    in->app->userData = nullptr;
    t_own = nullptr;
    process().turns.leave(in);
    delete in;
}

void pump(int timeout_ms) {
    if (t_own == nullptr && state().app == nullptr) return;
    int timeout = timeout_ms;
    for (;;) {
        android_poll_source* source = nullptr;
        const int ident = ALooper_pollOnce(timeout, nullptr, nullptr, reinterpret_cast<void**>(&source));
        if (source != nullptr) source->process(source->app, source);
        if (ident < 0 && ident != ALOOPER_POLL_CALLBACK) break;  // timed out, woken or failed
        timeout = 0;  // every return may be a wake: after the first only what is pending runs
    }
    if (t_own == nullptr || t_own->activity.running) deliver_backs(kWindow);
}

// The activity's thread stands in onStart and onResume until this thread has read each, and makes the window only after them.
void await_resume() {
    const std::int64_t give_up = monotonic_ns() + 100'000'000;  // a launch behind the lock screen resumes nothing
    for (std::int64_t now = monotonic_ns(); !state().activity.life.resumed && state().app != nullptr && state().app->destroyRequested == 0 && now < give_up; now = monotonic_ns())
        pump(static_cast<int>((give_up - now + 999'999) / 1'000'000));
}

const std::string& files_directory() noexcept { return process().files; }
const std::string& cache_directory() noexcept { return process().cache; }
void set_directories(std::string files, std::string cache) {
    process().files = std::move(files);
    process().cache = std::move(cache);
}
const std::string& external_directory() noexcept { return process().external; }
void set_external_directory(std::string external) { process().external = std::move(external); }

}  // namespace android

namespace {
android::Instance& st() { return android::state(); }
bool ours(WindowId id) { return id == android::kWindow && android::process().window_created; }
}  // namespace

bool init() { return st().app != nullptr; }
bool apply_app_icon() { return false; }  // the APK's launcher icon is the shell's resource
std::size_t app_icon_representations() noexcept { return 0; }
std::vector<AppMenuItem> application_menu_items(std::string_view) { return {}; }
AppIdentity app_identity() { return {}; }
void shutdown() noexcept {
    backend::release_all_secure_input();
    android::shutdown_pads();
}
bool has_display() noexcept { return st().app != nullptr; }

WindowId create_window(const WindowDesc& desc) {
    if (backend::host_refused(desc)) return 0;
    if (st().app == nullptr || android::process().window_created) return 0;  // one window: the activity's
    android::process().window_created = true;
    android::pump(0);  // what the activity's thread waits for meanwhile
    if (Event e; android::initial_event(st().activity.life, android::kWindow, e)) backend::queue_event(e);
    return android::kWindow;
}

bool window_hosted(WindowId) noexcept { return false; }

void destroy_window(WindowId id) noexcept {
    if (!ours(id)) return;
    backend::release_window_cursor(id);
    backend::release_window_secure_input(id);
    android::process().window_created = false;
}

void set_window_title(WindowId, std::string_view) {}
void set_window_size(WindowId, std::uint32_t, std::uint32_t) {}  // the system sizes the activity's window
void set_window_position(WindowId, std::int32_t, std::int32_t) {}

void framebuffer_size(WindowId id, std::uint32_t& w, std::uint32_t& h) noexcept {
    const android::Lifecycle l = st().shared.read();
    w = ours(id) ? l.width : 0;
    h = ours(id) ? l.height : 0;
}

float dpi_scale(WindowId) noexcept { return st().shared.read().scale; }

NativeSurface native_surface(WindowId id) noexcept {
    NativeSurface s;
    if (ours(id)) s.layer_or_hwnd = st().surface.load(std::memory_order_acquire);  // ANativeWindow
    return s;
}

void show_window(WindowId, bool) {}

bool window_state(WindowId id, WindowState& out) {
    if (!ours(id)) return false;
    const android::Lifecycle l = st().shared.read();
    out = WindowState{};
    out.visible = l.visible();
    out.key = l.focused;
    out.app_active = l.resumed;
    out.occluded = !l.visible();
    out.width = static_cast<std::uint32_t>(jage::core::saturate_cast<long>(std::round(static_cast<float>(l.width) / l.scale)));
    out.height = static_cast<std::uint32_t>(jage::core::saturate_cast<long>(std::round(static_cast<float>(l.height) / l.scale)));
    out.scale = l.scale;
    android::apply_shell_view(android::current_shell_view(), l, out);
    out.display = "built-in";
    return true;
}

void set_window_background(WindowId, float, float, float) {}  // before the first frame the shell's window background shows
void focus_window(WindowId) {}
bool window_focused(WindowId id) noexcept { return ours(id) && st().shared.read().focused; }
void set_window_mode(WindowId, WindowMode, std::uint32_t, std::uint32_t) {}
WindowMode window_mode(WindowId) noexcept { return WindowMode::FullScreenWindow; }

double display_refresh_hz(WindowId id) noexcept {
    if (!ours(id)) return 0;
    const auto period = android::display().period_ns;
    return period > 0 ? 1e9 / static_cast<double>(period) : 0;
}

std::vector<DisplayResolution> display_resolutions(WindowId id) {
    const android::Lifecycle l = st().shared.read();
    if (!ours(id) || l.width == 0 || l.height == 0) return {};
    return {DisplayResolution{l.width, l.height, 0.0f}};
}
std::vector<DisplayInfo> displays() {
    const android::Lifecycle l = st().shared.read();
    if (l.width == 0 || l.height == 0 || !(l.scale > 0.0f)) return {};
    return {DisplayInfo{"built-in", 0, 0, static_cast<std::uint32_t>(jage::core::saturate_cast<long>(std::round(static_cast<float>(l.width) / l.scale))),
                        static_cast<std::uint32_t>(jage::core::saturate_cast<long>(std::round(static_cast<float>(l.height) / l.scale))), l.scale, true}};
}

std::size_t poll_events(std::vector<Event>& out) {
    android::poll_pads();  // before the pump: the pads of a start take their slots by the device list, not by who sends first
    android::pump(0);
    (void)java::deliver_callbacks();  // the Frame callbacks Java recorded since the last poll (section "Java callbacks")
    return backend::drain_events(out);
}

void mouse_position(WindowId id, float& x, float& y) noexcept { if (!backend::injected_mouse_position(id, x, y)) x = y = 0; }
std::string key_label(Key k) { return backend::english_key_label(k); }
std::string keyboard_layout() { return {}; }
void set_cursor_visible(bool) {}
void set_cursor_captured(WindowId id, bool captured) { backend::note_cursor_captured(id, captured); }
void set_gamepad_rumble(std::uint32_t index, float low, float high) {
    backend::filter_gamepad_rumble(index, low, high);
    android::set_pad_rumble(index, low, high);
}
bool clipboard_text(std::string&) { return false; }
void set_clipboard_text(std::string_view) {}
bool set_clipboard_picture(const ClipboardPicture&, std::string& error) { error = "this system's clipboard takes no pictures from JAGE"; return false; }

namespace backend {

DialogOutcome native_open_file(const FileDialogDesc&, std::vector<std::string>&) { return DialogOutcome::Unavailable; }
DialogOutcome native_save_file(const FileDialogDesc&, std::string&) { return DialogOutcome::Unavailable; }
DialogOutcome native_pick_folder(const FileDialogDesc&, std::string&) { return DialogOutcome::Unavailable; }
// the shell's jageMessageBox: an alert with one button; the glue's thread keeps pumping until it is dismissed, so the activity's callbacks run
bool native_message_box(const MessageBoxDesc& desc, bool, MessageResult& result) {
    if (desc.buttons != MessageButtons::Ok) return false;
    java::Handle activity = 0, cls = 0;
    java::Member box = 0, open = 0;
    bool shown = java::activity(activity) == java::Status::Ok && java::class_of(activity, cls) == java::Status::Ok &&
                 java::find_member(cls, java::MemberKind::Method, "jageMessageBox", "(Ljava/lang/String;Ljava/lang/String;)V", box) == java::Status::Ok &&
                 java::find_member(cls, java::MemberKind::Method, "jageMessageBoxOpen", "()Z", open) == java::Status::Ok;
    if (shown) {
        const java::Value args[] = {java::Value::string(desc.title), java::Value::string(desc.text)};
        java::Result unused;
        shown = java::call(box, activity, args, unused) == java::Status::Ok;
    }
    android_app* a = android::app();
    const bool glue_thread = a != nullptr && a->looper != nullptr && ALooper_forThread() == a->looper;
    for (java::Result still; shown;) {
        if (java::call(open, activity, {}, still) != java::Status::Ok || !still.as_bool()) break;
        if (a != nullptr && a->destroyRequested != 0) break;
        if (glue_thread) android::pump(100);
        else std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    java::release(cls);
    java::release(activity);
    if (shown) result = MessageResult::Ok;
    return shown;
}
bool native_post_pointer(WindowId, EventType, MouseButton, float, float) { return false; }
void native_confine_cursor(WindowId, bool) {}
void native_set_cursor_shape(WindowId, CursorShape) {}
bool native_cursor_hidden() noexcept { return false; }
bool native_cursor_matches_shape(WindowId) noexcept { return true; }
void native_set_secure_input(WindowId, bool enabled) {
    android_app* a = android::app();
    if (a == nullptr || a->activity == nullptr) return;
    constexpr auto flag = static_cast<std::uint32_t>(AWINDOW_FLAG_SECURE);
    ANativeActivity_setWindowFlags(a->activity, enabled ? flag : 0u, enabled ? 0u : flag);
}

CapabilityInfo native_capability(Capability c) {
    switch (c) {
        case Capability::Touch: return st().app != nullptr ? CapabilityInfo{true, "android-input", ""} : CapabilityInfo{false, "null", "no activity"};
        case Capability::MotionSensors: return {false, "null", "the Android layer reads no sensors; the device pose comes from the AR session"};
        case Capability::Haptics:
            if (haptics::system_availability().available) return {true, "vibrator", ""};
            if (android::pads_have_vibrators()) return {true, "gamepad-vibrator", ""};
            return {false, "null", "no vibrator the game may drive: the device has none or player.haptics is false (haptics::availability says which)"};
        case Capability::FileDialogs: return {false, "null", "Android has no native file dialog for a native activity"};
        default: return {false, "null", "unknown capability"};
    }
}

}  // namespace backend
}  // namespace jage::platform
