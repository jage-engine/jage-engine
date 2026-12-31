// The UIKit side of iOS: UIApplicationMain, the scene with its window, view and CAMetalLayer, the engine thread, the display link (manual 04, "iOS").
#import <Foundation/Foundation.h>
#import <QuartzCore/CAMetalLayer.h>
#import <QuartzCore/QuartzCore.h>
#import <UIKit/UIKit.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <utility>
#include <vector>

#include "../macos/macos_internal.hpp"
#include "ios_internal.hpp"
#include "ios_pacing.hpp"
#include "ios_translate.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/saturate.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/backend.hpp"
#include "jage/platform/exit.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/ios.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"

// The game's entry, defined by the executable that calls run_application; a missing one ends the app with a logged error.
extern "C" __attribute__((weak)) int jage_ios_main(int argc, char** argv);

namespace jage::platform::ios {
namespace {

constexpr double kHoldWaitSeconds = 2.0;  // how long the main thread waits for the submissions in flight on entering the background
constexpr double kQuitWaitSeconds = 4.0;  // how long applicationWillTerminate: lets the engine thread end the game
// the main thread may be in one of the two waits above when the exit is handed to it: the bound outlasts both
constexpr double kExitHandOverSeconds = 6.0;

struct Display {
    std::mutex lock;
    std::condition_variable ticked;
    std::uint64_t ticks = 0;
    PaceState pace;
    double tick_hz = 60.0;    // the link's rate as its timestamps measure it
    double tick_s = 0.0;      // the newest tick's link timestamp, host seconds as a drawable's presentedTime
    double target_s = 0.0;    // the newest tick's targetTimestamp
    std::int64_t tick_ns = 0; // the newest tick on the monotonic clock
    std::uint64_t held = 0, unreported = 0;  // since the last report: ticks a start waited for the frame two back, presentations given up on
    std::int64_t held_reported_ns = 0;
    double wanted_hz = 0.0;   // the rate the engine thread asked for last
    bool running = false;     // the link ticks: a scene in the foreground
};

Display& display() {
    static Display d;
    return d;
}

struct Engine {
    std::mutex lock;
    std::condition_variable ended_cv;
    bool started = false, ended = false;
    ThreadHandle thread;
};

Engine& engine() {
    static Engine e;
    return e;
}

void queue(const std::vector<Event>& events) {
    for (const Event& e : events) backend::queue_event(e);
}

std::atomic<bool> g_keep_screen_on{false};
std::atomic<int> g_thermal{-1};

// Lines for the run's console: the player prints them with --frame-summary or --pacing-trace; each also goes to the diagnostics.
struct Notes {
    std::mutex lock;
    std::vector<std::string> lines;
};
Notes& notes() {
    static Notes n;
    return n;
}
void note(const std::string& line) {
    core::emit(core::Severity::Info, "platform", line);
    Notes& n = notes();
    const std::lock_guard guard(n.lock);
    if (n.lines.size() < 256) n.lines.push_back(line);
}
std::string at_seconds() {
    char text[32];
    std::snprintf(text, sizeof text, " at %.1f s", static_cast<double>(realtime_since_startup_ns()) / 1e9);
    return text;
}

// --pacing-trace: the last frames' pacing events in a ring, by frame serial
struct Trace {
    std::mutex lock;
    std::vector<TraceFrame> ring;
    std::uint64_t started = 0;  // frames started since the trace began
    std::int64_t current = -1;  // the serial of the frame running now
};
Trace& trace() {
    static Trace t;
    return t;
}
TraceFrame* traced(Trace& t, std::int64_t serial) {
    if (serial < 0 || t.ring.empty()) return nullptr;
    TraceFrame& f = t.ring[static_cast<std::size_t>(serial) % t.ring.size()];
    return f.serial == static_cast<std::uint64_t>(serial) ? &f : nullptr;
}
// the frame thread leaves pace_to_display: a frame starts after display tick `tick`; an unpaced one waited for none
void trace_frame_start(std::uint64_t tick, double tick_s, double target_s, bool unpaced = false) {
    Trace& t = trace();
    const std::lock_guard guard(t.lock);
    if (t.ring.empty()) return;
    const std::uint64_t serial = t.started++;
    TraceFrame& f = t.ring[serial % t.ring.size()];
    f = TraceFrame{};
    f.serial = serial;
    f.tick = tick;
    f.tick_s = tick_s;
    f.target_s = target_s;
    f.start_s = CACurrentMediaTime();
    f.unpaced = unpaced;
    t.current = static_cast<std::int64_t>(serial);
}

// The system's thermal state on the console: once at the scene's start, then each change; nothing else follows from it.
void watch_thermal_state() {
    if (g_thermal.load(std::memory_order_acquire) >= 0) return;
    const int state = static_cast<int>(NSProcessInfo.processInfo.thermalState);  // read before the observer, as the notification wants
    g_thermal.store(state, std::memory_order_release);
    note("thermal state at the start: " + std::string(thermal_state_name(state)) + at_seconds());
    [NSNotificationCenter.defaultCenter addObserverForName:NSProcessInfoThermalStateDidChangeNotification object:nil queue:nil usingBlock:^(NSNotification* change) {
        (void)change;
        const int now = static_cast<int>(NSProcessInfo.processInfo.thermalState);
        const int before = g_thermal.exchange(now, std::memory_order_acq_rel);
        if (before != now) note(thermal_change_line(before, now) + at_seconds());
    }];
}

// Main thread: the idle timer follows the request while the scene is in the foreground and is the system's again outside it.
void apply_idle_timer() {
    Lifecycle life;
    {
        Shared& s = shared();
        const std::lock_guard guard(s.lock);
        life = s.life;
    }
    const BOOL off = idle_timer_disabled(g_keep_screen_on.load(std::memory_order_acquire), life) ? YES : NO;
    UIApplication* app = UIApplication.sharedApplication;
    if (app == nil || app.idleTimerDisabled == off) return;
    app.idleTimerDisabled = off;
    core::emit(core::Severity::Info, "platform", off ? "the idle timer is off: the screen stays lit while the game is in front" : "the idle timer is the system's again");
}

// The lifecycle call on the main thread: the shared copy and its events under one lock, so the last event queued is the state;
// then the suspension and the GPU hold, refused for good when the scene ends in the background.
void apply(SceneCall call, std::uint32_t width = 0, std::uint32_t height = 0, float scale = 0.0f) {
    std::vector<Event> events;
    bool suspended = true, held = false, refused = false;
    {
        Shared& s = shared();
        const std::lock_guard guard(s.lock);
        apply_scene_call(s.life, call, width, height, scale, kWindow, events);
        suspended = s.life.suspended();
        held = s.life.gpu_held();
        refused = s.life.gpu_refused();
        if (s.life.ended) s.surface_gone = true;
        s.publish_focus();
        queue(events);
    }
    if (reapplies_idle_timer(call)) apply_idle_timer();
    backend::set_application_suspended(suspended);
    if (refused) {
        if (!gpu_work_refused()) core::emit(core::Severity::Info, "platform", "the app ends in the background: its GPU work is refused, the game's quit runs without it");
        backend::refuse_gpu_work();
        return;
    }
    if (!held && gpu_hold_requested()) {
        backend::request_gpu_hold(false);
        std::uint64_t waited = 0, through = 0;
        backend::last_gpu_hold(waited, through);
        core::emit(core::Severity::Info, "platform", "the app is back: the GPU hold ends, " + std::to_string(waited) + " submissions waited at it, " + std::to_string(through) + " went through while it held");
        return;
    }
    if (held && !gpu_hold_requested()) {
        backend::request_gpu_hold(true);
        display().ticked.notify_all();
        // a scene connects before it is in front: the request stands, and only leaving the screen waits for the submissions in flight
        if (call != SceneCall::DidEnterBackground) return;
        if (backend::wait_gpu_held(kHoldWaitSeconds)) core::emit(core::Severity::Info, "platform", "the app is in the background: the GPU hold stands, no submission reaches the GPU until it is back");
        else core::emit(core::Severity::Warning, "platform", "the app is in the background and a GPU submission did not end within 2 s");
    }
    if (call == SceneCall::MemoryWarning && gpu_hold_requested()) backend::wake_gpu_hold();  // the parked loop runs its memory handlers
}

std::string utf8(NSString* s) { return s != nil ? std::string(s.UTF8String) : std::string(); }

static_assert(kPhaseBegan == UITouchPhaseBegan && kPhaseMoved == UITouchPhaseMoved && kPhaseStationary == UITouchPhaseStationary);
static_assert(kPhaseEnded == UITouchPhaseEnded && kPhaseCancelled == UITouchPhaseCancelled);
static_assert(kPhaseRegionEntered == UITouchPhaseRegionEntered && kPhaseRegionMoved == UITouchPhaseRegionMoved && kPhaseRegionExited == UITouchPhaseRegionExited);
static_assert(kTouchDirect == UITouchTypeDirect && kTouchIndirect == UITouchTypeIndirect && kTouchPencil == UITouchTypePencil && kTouchIndirectPointer == UITouchTypeIndirectPointer);
static_assert(kButtonPrimary == UIEventButtonMaskPrimary && kButtonSecondary == UIEventButtonMaskSecondary);
static_assert(kModShift == UIKeyModifierShift && kModControl == UIKeyModifierControl && kModAlternate == UIKeyModifierAlternate && kModCommand == UIKeyModifierCommand);
static_assert(kInterfacePortrait == UIInterfaceOrientationPortrait && kInterfacePortraitUpsideDown == UIInterfaceOrientationPortraitUpsideDown);
static_assert(kInterfaceLandscapeLeft == UIInterfaceOrientationLandscapeLeft && kInterfaceLandscapeRight == UIInterfaceOrientationLandscapeRight);
static_assert(kMaskLandscapeLeft == UIInterfaceOrientationMaskLandscapeLeft && kMaskLandscapeRight == UIInterfaceOrientationMaskLandscapeRight);
static_assert(kMaskPortrait == UIInterfaceOrientationMaskPortrait && kMaskPortraitUpsideDown == UIInterfaceOrientationMaskPortraitUpsideDown);
static_assert(kMaskAll == UIInterfaceOrientationMaskAll);
#define JAGE_IOS_KEY_ASSERT(name, code, key) static_assert(UIKeyboardHIDUsage##name == (code), "UIKeyboardHIDUsage" #name);
JAGE_IOS_KEYS(JAGE_IOS_KEY_ASSERT)
#undef JAGE_IOS_KEY_ASSERT

// Main thread: UIKit's touches, presses and pointer gestures in their order; dropped while the game has no window.
TouchTranslator& touch_translator() {
    static TouchTranslator t;
    return t;
}

bool window_open() {
    Shared& s = shared();
    const std::lock_guard guard(s.lock);
    return s.window_created && !s.surface_gone;
}

void queue_input(const std::vector<Event>& events) {
    if (window_open()) queue(events);
}

// Without the game's window a touch takes no finger, and the end of one begun before still frees its finger.
void touches(NSSet<UITouch*>* set, UIEvent* event, UIView* view) {
    static std::vector<Event> events;
    events.clear();
    const bool open = window_open();
    const std::uint32_t buttons = static_cast<std::uint32_t>(event.buttonMask);
    const auto emit_sample = [&](std::uintptr_t id, UITouch* u, std::int32_t phase) {
        const CGPoint at = [u locationInView:view];
        TouchSample sample;
        sample.touch = id;
        sample.phase = phase;
        sample.type = static_cast<std::int32_t>(u.type);
        sample.x = static_cast<float>(at.x);
        sample.y = static_cast<float>(at.y);
        sample.force = static_cast<float>(u.force);
        sample.maximum_force = static_cast<float>(u.maximumPossibleForce);
        sample.buttons = buttons;
        sample.major_radius = static_cast<float>(u.majorRadius);
        if (u.type == UITouchTypePencil) {
            sample.altitude = static_cast<float>(u.altitudeAngle);
            sample.azimuth = static_cast<float>([u azimuthAngleInView:view]);
            sample.eraser = false;
        }
        touch_translator().translate(sample, kWindow, events);
    };
    for (UITouch* t in set) {
        if (t.phase == UITouchPhaseRegionEntered || t.phase == UITouchPhaseRegionMoved || t.phase == UITouchPhaseRegionExited) continue;
        if (!open && t.phase == UITouchPhaseBegan) continue;
        const auto id = reinterpret_cast<std::uintptr_t>((__bridge void*)t);
        if (t.phase == UITouchPhaseMoved && event != nil) {
            NSArray<UITouch*>* coalesced = [event coalescedTouchesForTouch:t];
            if (coalesced != nil && coalesced.count > 0) {
                for (UITouch* c in coalesced) emit_sample(id, c, kPhaseMoved);
                continue;
            }
        }
        emit_sample(id, t, static_cast<std::int32_t>(t.phase));
    }
    if (open) queue(events);
}

void hover(std::int32_t phase, CGPoint at) {
    static std::vector<Event> events;
    events.clear();
    touch_translator().hover(phase, static_cast<float>(at.x), static_cast<float>(at.y), kWindow, events);
    queue_input(events);
}

void pencil_hover(std::int32_t phase, CGPoint at, float altitude, float azimuth) {
    static std::vector<Event> events;
    events.clear();
    TouchSample sample;
    sample.phase = phase;
    sample.type = kTouchPencil;
    sample.x = static_cast<float>(at.x);
    sample.y = static_cast<float>(at.y);
    sample.altitude = altitude;
    sample.azimuth = azimuth;
    touch_translator().translate(sample, kWindow, events);
    queue_input(events);
}

void scroll(CGPoint delta) {
    std::vector<Event> events;
    TouchTranslator::scroll(static_cast<float>(delta.x), static_cast<float>(delta.y), kWindow, events);
    queue_input(events);
}

// UIPress with a key (iOS 13.4): a hardware keyboard's key down or up; the presses without a key (a remote's buttons) are returned for the responder chain.
NSSet<UIPress*>* presses(NSSet<UIPress*>* set, bool down) {
    std::vector<Event> events;
    NSMutableSet<UIPress*>* rest = [NSMutableSet set];
    for (UIPress* p in set) {
        if (p.key == nil) { [rest addObject:p]; continue; }
        Event e;
        if (translate_press(down, static_cast<std::uint32_t>(p.key.keyCode), static_cast<std::uint32_t>(p.key.modifierFlags), kWindow, e)) events.push_back(e);
    }
    queue_input(events);
    return rest;
}

// The view's safe area and the scene's orientation into the shared copy; a Mac window has no orientation.
void note_geometry(UIView* view) {
    const UIEdgeInsets in = view.safeAreaInsets;
    const SafeArea area = safe_area_in_view(static_cast<float>(in.top), static_cast<float>(in.left), static_cast<float>(in.bottom), static_cast<float>(in.right),
                                            static_cast<float>(view.bounds.size.width), static_cast<float>(view.bounds.size.height));
    ScreenOrientation orientation = ScreenOrientation::Unknown;
#if !JAGE_OS_CATALYST
    if (UIWindowScene* scene = view.window.windowScene; scene != nil) orientation = orientation_from_interface(static_cast<std::int32_t>(scene.effectiveGeometry.interfaceOrientation));
#endif
    Shared& s = shared();
    const std::lock_guard guard(s.lock);
    s.safe_area = area;
    s.orientation = orientation;
}

// The orientations of the bundle's Info.plist (written from player.orientations), the iPad's list first; both landscapes without one.
std::uint32_t supported_orientations() {
    static const std::uint32_t mask = [] {
        NSDictionary* info = NSBundle.mainBundle.infoDictionary;
        const bool pad = UIDevice.currentDevice.userInterfaceIdiom == UIUserInterfaceIdiomPad;
        id list = pad ? info[@"UISupportedInterfaceOrientations~ipad"] : nil;
        if (![list isKindOfClass:NSArray.class]) list = info[@"UISupportedInterfaceOrientations"];
        std::vector<std::string> names;
        if ([list isKindOfClass:NSArray.class])
            for (id n in static_cast<NSArray*>(list)) if ([n isKindOfClass:NSString.class]) names.push_back(utf8(static_cast<NSString*>(n)));
        std::vector<std::string_view> views(names.begin(), names.end());
        return orientation_mask(views);
    }();
    return mask;
}

// A windowless run on the Mac that never started UIKit's launch.
std::atomic<bool> g_sceneless{false};

// The console's sink after the game, on stdout: devicectl's --console bridges stdout only, and `jage build --launch` reads the exit line there.
void console_sink(const core::Diagnostic& d, void*) {
    if (d.severity < core::Severity::Info) return;
    std::fprintf(stdout, "%.*s: %.*s\n", static_cast<int>(d.subsystem.size()), d.subsystem.data(), static_cast<int>(d.message.size()), d.message.data());
    std::fflush(stdout);
}

void finish(int code) {
    {
        Engine& e = engine();
        const std::lock_guard guard(e.lock);
        e.ended = true;
    }
    engine().ended_cv.notify_all();
    // the player's log closed when main_entry returned; what remains of the diagnostics goes to the C streams
    std::fflush(nullptr);
    // UIKit's main thread ends the process; one the system did not launch as an app (simctl spawn) never runs its queue
    std::atomic<bool>* taken = new std::atomic<bool>(false);
    dispatch_async(dispatch_get_main_queue(), ^{
        taken->store(true);
        std::exit(code);
    });
    const std::int64_t until = monotonic_ns() + static_cast<std::int64_t>(kExitHandOverSeconds * 1e9);
    while (!taken->load() && monotonic_ns() < until) sleep_ns(10'000'000);
    if (!taken->load()) {
        core::emit(core::Severity::Info, "platform", "the main thread did not take the exit: the engine thread ends the process");
        std::fflush(nullptr);
        exit_now(code);
    }
    for (;;) sleep_ns(1'000'000'000);
}

void engine_main(void*) {
    set_current_thread_name("jage-engine");
    std::vector<std::string> args;
    @autoreleasepool {
        for (NSString* a in NSProcessInfo.processInfo.arguments) args.push_back(utf8(a));
        // a built game is the app's package: its layout in the bundle's resources, its code in the bundle's Frameworks (manual 04, "iOS")
        const std::string layout = utf8(NSBundle.mainBundle.resourcePath), frameworks = utf8(NSBundle.mainBundle.privateFrameworksPath);
        if (!layout.empty() && !frameworks.empty() && exists(join(layout, "manifest.json"))) set_package_roots({layout, frameworks, {}});
    }
    if (args.empty()) args.emplace_back("jage");
    std::vector<char*> argv;
    for (std::string& s : args) argv.push_back(s.data());
    argv.push_back(nullptr);
    int code = 1;
    if (jage_ios_main == nullptr) {
        core::emit(core::Severity::Fatal, "platform", "the executable defines no jage_ios_main (manual 04, \"iOS\")");
    } else {
        code = jage_ios_main(static_cast<int>(args.size()), argv.data());
        core::set_diagnostic_sink(&console_sink, nullptr);
        if (g_sceneless.load(std::memory_order_acquire)) core::emit(core::Severity::Info, "platform", "the run took no UIKit scene: it opened no window");
        // the launch's nonce, which the launching command passes, marks the line as this run's own
        const char* nonce = std::getenv("JAGE_LAUNCH_NONCE");
        std::fflush(nullptr);
        core::emit(core::Severity::Info, "platform", "jage_ios_main returned " + std::to_string(code) + (nonce != nullptr && *nonce != '\0' ? " (launch " + std::string(nonce) + ")" : std::string()));
    }
    finish(code);
}

void start_engine(const char* why) {
    Engine& e = engine();
    {
        const std::lock_guard guard(e.lock);
        if (e.started) return;
        e.started = true;
    }
    core::emit(core::Severity::Info, "platform", std::string("the engine thread starts: ") + why);
    if (!start_thread_with_stack(ThreadKind::Service, kJobWorkerStackBytes, &engine_main, nullptr, e.thread)) {
        core::emit(core::Severity::Fatal, "platform", "the engine thread did not start");
        exit_now(1);
    }
}

// A run that opens no window needs no scene: --offscreen, --headless, --batch-mode or JAGE_BATCH=1.
bool windowless(int argc, char** argv) {
    for (int i = 1; i < argc; ++i) {
        const std::string_view a = argv[i];
        if (a == "--") break;
        if (a == "--offscreen" || a == "--headless" || a == "--batch-mode") return true;
    }
    const char* batch = std::getenv("JAGE_BATCH");
    return batch != nullptr && std::string_view(batch) == "1";
}

}  // namespace

std::int64_t pace_to_display(std::int64_t frame_start_ns, int vblanks, int rate) noexcept {
    Display& d = display();
    const double max_hz = display_max_hz();
    const double hz = rate > 0 ? std::min(static_cast<double>(rate), max_hz) : max_hz / std::max(1, vblanks);
    const std::int64_t start = monotonic_ns();
    std::unique_lock guard(d.lock);
    if (hz != d.wanted_hz) {
        d.wanted_hz = hz;
        dispatch_async(dispatch_get_main_queue(), ^{ request_link_rate(hz); });
    }
    if (!d.running) {
        // no link ticks (no scene, the background): the frame's share of the rate on the clock
        guard.unlock();
        const std::int64_t due = frame_start_ns + static_cast<std::int64_t>(1e9 / hz);
        if (due > start && !gpu_hold_requested()) sleep_precise_ns(due - start);
        trace_frame_start(0, 0.0, 0.0);
        return monotonic_ns() - start;
    }
    const auto per = std::max<std::uint64_t>(1, core::saturate_cast<std::uint64_t>(std::round(d.tick_hz / hz)));
    if (frame_pacing() != FramePacing::QueueAware) {
        const std::uint64_t due = d.pace.frame_tick + per;
        if (d.ticks < due) {
            // a link that stops (the scene leaves the screen) ends the wait after three periods of the rate
            const auto give_up = std::chrono::steady_clock::now() + std::chrono::nanoseconds(static_cast<std::int64_t>(3e9 / hz));
            d.ticked.wait_until(guard, give_up, [&] { return d.ticks >= due || !d.running || gpu_hold_requested(); });
        }
        d.pace.frame_tick = d.ticks;
        trace_frame_start(d.ticks, d.tick_s, d.target_s);
        return monotonic_ns() - start;
    }
    const auto period = static_cast<std::int64_t>(1e9 / d.tick_hz);
    std::uint64_t due = start_tick(d.pace, PaceAsk{d.ticks, start - d.tick_ns, period, per});
    // presented handlers that never come (a drawable not presented) hold a start for eight ticks at most
    const std::uint64_t latest = due + 8;
    std::uint64_t held = 0;
    for (;;) {
        if (d.ticks < due) {
            // a link that stops (the scene leaves the screen) ends the wait after three periods of the rate
            const auto give_up = std::chrono::steady_clock::now() + std::chrono::nanoseconds(static_cast<std::int64_t>(3e9 / hz));
            if (!d.ticked.wait_until(guard, give_up, [&] { return d.ticks >= due || !d.running || gpu_hold_requested(); })) break;
        }
        if (!d.running || gpu_hold_requested() || !queued_behind_display(d.pace, due)) break;
        if (due == latest) {
            d.pace.shown = d.pace.handed;
            ++d.unreported;
            break;
        }
        ++due;
        ++held;
    }
    d.pace.frame_tick = d.ticks;
    trace_frame_start(d.ticks, d.tick_s, d.target_s);
    d.held += held;
    std::string report;
    const std::int64_t now = monotonic_ns();
    if ((held != 0 || d.unreported != 0) && now - d.held_reported_ns >= 1'000'000'000) {
        report = "frame pacing: " + std::to_string(d.held) + " display ticks held a frame start until the frame two back was on the screen";
        if (d.unreported != 0) report += ", " + std::to_string(d.unreported) + " presentations not reported within eight ticks";
        d.held = d.unreported = 0;
        d.held_reported_ns = now;
    }
    guard.unlock();
    if (!report.empty()) note(report + at_seconds());
    return now - start;
}

std::int64_t trace_next_drawable(const void* layer, int out) noexcept {
    {
        Shared& s = shared();
        const std::lock_guard guard(s.lock);
        if (layer == nullptr || layer != s.layer) return -1;
    }
    Trace& t = trace();
    const std::lock_guard guard(t.lock);
    TraceFrame* f = traced(t, t.current);
    if (f == nullptr || f->next_s > 0.0) return -1;
    f->next_s = CACurrentMediaTime();
    f->out = out;
    return t.current;
}

void trace_got_drawable(std::int64_t serial) noexcept {
    Trace& t = trace();
    const std::lock_guard guard(t.lock);
    if (TraceFrame* f = traced(t, serial)) f->got_s = CACurrentMediaTime();
}

void trace_commit(std::int64_t serial) noexcept {
    Trace& t = trace();
    const std::lock_guard guard(t.lock);
    if (TraceFrame* f = traced(t, serial)) f->commit_s = CACurrentMediaTime();
}

void trace_presented(std::int64_t serial, double presented_s) noexcept {
    Trace& t = trace();
    const std::lock_guard guard(t.lock);
    if (TraceFrame* f = traced(t, serial)) {
        f->presented_s = presented_s;
        f->handler_s = CACurrentMediaTime();
        f->reported = true;
    }
}

void set_pacing_trace(std::uint32_t frames) {
    Trace& t = trace();
    const std::lock_guard guard(t.lock);
    t.ring.assign(frames, TraceFrame{});
    t.started = 0;
    t.current = -1;
}

void trace_unpaced_frame() noexcept { trace_frame_start(0, 0.0, 0.0, true); }

std::vector<std::string> pacing_trace_lines() {
    Trace& t = trace();
    const std::lock_guard guard(t.lock);
    std::vector<std::string> out;
    if (t.ring.empty()) return out;
    const std::uint64_t first = t.started > t.ring.size() ? t.started - t.ring.size() : 0;
    std::uint64_t unpaced = 0;
    for (std::uint64_t s = first; s < t.started; ++s) if (t.ring[s % t.ring.size()].unpaced) ++unpaced;
    out.push_back(trace_header(first, t.started, unpaced, frame_pacing() == FramePacing::QueueAware));
#if TARGET_OS_SIMULATOR
    out.back() += "; shown and handler stay -: the simulator's MTLDrawable has no presented handler and no presentedTime";
#endif
    if (t.started == 0) return out;
    const TraceFrame& origin = t.ring[first % t.ring.size()];
    const double zero = origin.tick_s > 0.0 ? origin.tick_s : origin.start_s;
    for (std::uint64_t s = first; s < t.started; ++s) out.push_back(trace_line(t.ring[s % t.ring.size()], zero));
    return out;
}

std::vector<std::string> take_console_notes() {
    Notes& n = notes();
    const std::lock_guard guard(n.lock);
    return std::exchange(n.lines, {});
}

bool note_drawable_taken(const void* layer) noexcept {
    if (frame_pacing() != FramePacing::QueueAware) return false;
    {
        Shared& s = shared();
        const std::lock_guard guard(s.lock);
        if (layer == nullptr || layer != s.layer) return false;
    }
    Display& d = display();
    const std::lock_guard guard(d.lock);
    ++d.pace.handed;
    return true;
}

void note_drawable_presented(double presented_s) noexcept {
    Display& d = display();
    {
        const std::lock_guard guard(d.lock);
        if (d.pace.shown >= d.pace.handed) return;
        ++d.pace.shown;
        d.pace.shown_tick = presented_tick(d.ticks, d.tick_s, d.tick_hz > 0.0 ? 1.0 / d.tick_hz : 0.0, presented_s);
    }
    d.ticked.notify_all();
}

std::int64_t display_period_ns() noexcept {
    Display& d = display();
    const std::lock_guard guard(d.lock);
    return d.running && d.tick_hz > 0.0 ? core::saturate_cast<std::int64_t>(std::round(1e9 / d.tick_hz)) : 0;
}

}  // namespace jage::platform::ios

using jage::platform::ios::SceneCall;
namespace ios = jage::platform::ios;

@interface JageMetalView : UIView
- (void)hovered:(UIHoverGestureRecognizer*)g;
- (void)pencilHovered:(UIHoverGestureRecognizer*)g;
- (void)scrolled:(UIPanGestureRecognizer*)g;
@end

@implementation JageMetalView
+ (Class)layerClass { return CAMetalLayer.class; }

// The drawable follows the view's points, the display's scale and the window's drawable scale; UIKit scales the layer up to the screen.
- (void)layoutSubviews {
    [super layoutSubviews];
    const CGSize points = self.bounds.size;
    const CGFloat display = self.traitCollection.displayScale;
    UIScreen* screen = self.window.windowScene.screen;
    ios::DrawableSize d;
    {
        ios::Shared& s = ios::shared();
        const std::lock_guard guard(s.lock);
        if (display > 0) s.display_scale = static_cast<double>(display);
        s.width_points = static_cast<double>(points.width);
        s.height_points = static_cast<double>(points.height);
        if (screen != nil && screen.maximumFramesPerSecond > 0) s.max_hz = static_cast<double>(screen.maximumFramesPerSecond);
        if (screen != nil) {
            s.screen_scale = static_cast<double>(screen.scale);
            s.screen_native_scale = static_cast<double>(screen.nativeScale);
        }
        d = s.drawable();
    }
    if (self.contentScaleFactor != static_cast<CGFloat>(d.scale)) self.contentScaleFactor = static_cast<CGFloat>(d.scale);
    auto* layer = static_cast<CAMetalLayer*>(self.layer);
    layer.contentsScale = static_cast<CGFloat>(d.scale);
    if (d.width != 0 && d.height != 0) layer.drawableSize = CGSizeMake(d.width, d.height);
    ios::note_geometry(self);
    ios::apply(SceneCall::Layout, d.width, d.height, d.scale);
}
- (void)safeAreaInsetsDidChange {
    [super safeAreaInsetsDidChange];
    ios::note_geometry(self);
}
- (void)touchesBegan:(NSSet<UITouch*>*)touches withEvent:(UIEvent*)event { ios::touches(touches, event, self); }
- (void)touchesMoved:(NSSet<UITouch*>*)touches withEvent:(UIEvent*)event { ios::touches(touches, event, self); }
- (void)touchesEnded:(NSSet<UITouch*>*)touches withEvent:(UIEvent*)event { ios::touches(touches, event, self); }
- (void)touchesCancelled:(NSSet<UITouch*>*)touches withEvent:(UIEvent*)event { ios::touches(touches, event, self); }
- (void)hovered:(UIHoverGestureRecognizer*)g {
    const UIGestureRecognizerState st = g.state;
    const std::int32_t phase = st == UIGestureRecognizerStateBegan ? ios::kPhaseBegan : st == UIGestureRecognizerStateChanged ? ios::kPhaseMoved : ios::kPhaseEnded;
    if (st == UIGestureRecognizerStatePossible) return;
    ios::hover(phase, [g locationInView:self]);
}
- (void)pencilHovered:(UIHoverGestureRecognizer*)g {
    const UIGestureRecognizerState st = g.state;
    if (st == UIGestureRecognizerStatePossible) return;
    if (st == UIGestureRecognizerStateCancelled && ios::touch_translator().pen_in_contact()) return;
    const std::int32_t phase = st == UIGestureRecognizerStateBegan ? ios::kPhaseRegionEntered : st == UIGestureRecognizerStateChanged ? ios::kPhaseRegionMoved : ios::kPhaseRegionExited;
    float altitude = ios::kHalfPi, azimuth = 0.0f;
    if (@available(iOS 16.4, macCatalyst 16.4, *)) {
        altitude = static_cast<float>(g.altitudeAngle);
        azimuth = static_cast<float>([g azimuthAngleInView:self]);
    }
    ios::pencil_hover(phase, [g locationInView:self], altitude, azimuth);
}
- (void)scrolled:(UIPanGestureRecognizer*)g {
    if (g.state != UIGestureRecognizerStateBegan && g.state != UIGestureRecognizerStateChanged) return;
    ios::scroll([g translationInView:self]);
    [g setTranslation:CGPointMake(0, 0) inView:self];
}
@end

// The game's view controller: the whole screen, no status bar, the screen edges' gestures deferred to a second swipe.
@interface JageViewController : UIViewController <UITextInputTraits>
@property(nonatomic, getter=isSecureTextEntry) BOOL secureTextEntry;
@end

@implementation JageViewController
- (UITextAutocorrectionType)autocorrectionType { return self.secureTextEntry ? UITextAutocorrectionTypeNo : UITextAutocorrectionTypeDefault; }
- (UITextAutocapitalizationType)autocapitalizationType { return self.secureTextEntry ? UITextAutocapitalizationTypeNone : UITextAutocapitalizationTypeSentences; }
- (UITextSpellCheckingType)spellCheckingType { return self.secureTextEntry ? UITextSpellCheckingTypeNo : UITextSpellCheckingTypeDefault; }
- (UITextSmartQuotesType)smartQuotesType { return self.secureTextEntry ? UITextSmartQuotesTypeNo : UITextSmartQuotesTypeDefault; }
- (UITextSmartDashesType)smartDashesType { return self.secureTextEntry ? UITextSmartDashesTypeNo : UITextSmartDashesTypeDefault; }
- (void)loadView {
    auto* view = [[JageMetalView alloc] initWithFrame:CGRectMake(0, 0, 0, 0)];
    view.multipleTouchEnabled = YES;
    // a mouse or trackpad: its pointer moving over the view, and its wheel or two-finger scroll without a touch
    UIHoverGestureRecognizer* hover = [[UIHoverGestureRecognizer alloc] initWithTarget:view action:@selector(hovered:)];
    hover.allowedTouchTypes = @[@(UITouchTypeIndirectPointer)];  // a hovering pencil is no mouse
    [view addGestureRecognizer:hover];
    UIHoverGestureRecognizer* pencil_hover = [[UIHoverGestureRecognizer alloc] initWithTarget:view action:@selector(pencilHovered:)];
    pencil_hover.allowedTouchTypes = @[@(UITouchTypePencil)];
    [view addGestureRecognizer:pencil_hover];
    UIPanGestureRecognizer* wheel = [[UIPanGestureRecognizer alloc] initWithTarget:view action:@selector(scrolled:)];
    wheel.allowedScrollTypesMask = UIScrollTypeMaskAll;
    wheel.allowedTouchTypes = @[];
    wheel.cancelsTouchesInView = NO;
    [view addGestureRecognizer:wheel];
    self.view = view;
}
- (BOOL)prefersHomeIndicatorAutoHidden { return NO; }  // an auto-hidden indicator would void the bottom edge's deferral
- (BOOL)prefersStatusBarHidden { return YES; }
- (UIRectEdge)preferredScreenEdgesDeferringSystemGestures { return UIRectEdgeAll; }
- (UIInterfaceOrientationMask)supportedInterfaceOrientations { return static_cast<UIInterfaceOrientationMask>(ios::supported_orientations()); }
- (BOOL)prefersInterfaceOrientationLocked { return ios::supported_orientations() != ios::kMaskAll; }
- (BOOL)canBecomeFirstResponder { return YES; }
- (void)viewDidAppear:(BOOL)animated {
    [super viewDidAppear:animated];
    [self becomeFirstResponder];
}
- (void)pressesBegan:(NSSet<UIPress*>*)presses withEvent:(UIPressesEvent*)event {
    if (NSSet<UIPress*>* rest = ios::presses(presses, true); rest.count != 0) [super pressesBegan:rest withEvent:event];
}
- (void)pressesEnded:(NSSet<UIPress*>*)presses withEvent:(UIPressesEvent*)event {
    if (NSSet<UIPress*>* rest = ios::presses(presses, false); rest.count != 0) [super pressesEnded:rest withEvent:event];
}
- (void)pressesCancelled:(NSSet<UIPress*>*)presses withEvent:(UIPressesEvent*)event {
    if (NSSet<UIPress*>* rest = ios::presses(presses, false); rest.count != 0) [super pressesCancelled:rest withEvent:event];
}
@end

@interface JageDisplayTarget : NSObject
- (void)tick:(CADisplayLink*)link;
@end

@implementation JageDisplayTarget
- (void)tick:(CADisplayLink*)link {
    ios::Display& d = ios::display();
    {
        const std::lock_guard guard(d.lock);
        ++d.ticks;
        d.tick_s = link.timestamp;
        d.target_s = link.targetTimestamp;
        d.tick_ns = jage::platform::monotonic_ns();
        const double period = link.targetTimestamp - link.timestamp;
        if (period > 0.0) d.tick_hz = 1.0 / period;
    }
    d.ticked.notify_all();
    jage::platform::apple_poll_gamepads();  // the controllers' state once per display refresh, on the main thread as GameController wants it
    ios::shared().haptics.store(jage::platform::macos_haptics_available(), std::memory_order_release);
}
@end

@interface JageSceneDelegate : UIResponder <UIWindowSceneDelegate>
@property(nonatomic, strong) UIWindow* window;
@end

namespace {
CADisplayLink* g_link = nil;
JageDisplayTarget* g_link_target = nil;
UIWindowScene* g_scene = nil;
#if !JAGE_OS_CATALYST
bool g_geometry_asked = false;   // a geometry request is out: the scene's next geometry change is logged
std::string g_geometry_answer;   // the newest logged answer, so a repeated geometry change logs nothing
#endif

void run_link(bool running) {
    if (g_link == nil) return;
    g_link.paused = running ? NO : YES;
    ios::Display& d = ios::display();
    {
        const std::lock_guard guard(d.lock);
        d.running = running;
        d.pace.frame_tick = d.ticks;
        d.pace.shown = d.pace.handed;  // a drawable of the time away is never reported
    }
    d.ticked.notify_all();
    if (!running) jage::platform::apple_rest_gamepads();  // no tick polls the pads now: none stays held
}
}  // namespace

namespace jage::platform::ios {
void request_link_rate(double hz) {
    if (g_link == nil) return;
    const float max = static_cast<float>(display_max_hz());
    const float want = std::min(static_cast<float>(hz), max);
    // queue-aware pacing pins minimum, maximum and preferred at the rate; the default leaves the link up to the screen's maximum
    const bool pinned = jage::platform::frame_pacing() == jage::platform::FramePacing::QueueAware;
    g_link.preferredFrameRateRange = CAFrameRateRangeMake(want, pinned ? want : max, want);
}

void request_secure_text_input(bool enabled) noexcept {
    dispatch_async(dispatch_get_main_queue(), ^{
        if (g_scene == nil) return;
        UIViewController* root = g_scene.windows.firstObject.rootViewController;
        if ([root isKindOfClass:JageViewController.class]) {
            auto* vc = static_cast<JageViewController*>(root);
            if (vc.secureTextEntry != (enabled ? YES : NO)) {
                vc.secureTextEntry = enabled ? YES : NO;
                [vc reloadInputViews];
            }
        }
    });
}

void* root_view_controller() noexcept {
    if (g_scene == nil) return nullptr;
    return (__bridge void*)g_scene.windows.firstObject.rootViewController;
}

void request_game_orientation(std::string_view when) noexcept {
#if !JAGE_OS_CATALYST
    if (g_scene == nil) return;
    const std::uint32_t mask = supported_orientations();
    const auto shown = static_cast<std::int32_t>(g_scene.effectiveGeometry.interfaceOrientation);
    if (!needs_geometry_request(shown, mask)) return;
    g_geometry_asked = true;
    jage::core::emit(jage::core::Severity::Info, "platform", geometry_request_line(mask, shown, when));
    UIWindowSceneGeometryPreferencesIOS* prefs = [[UIWindowSceneGeometryPreferencesIOS alloc] initWithInterfaceOrientations:static_cast<UIInterfaceOrientationMask>(mask)];
    [g_scene requestGeometryUpdateWithPreferences:prefs errorHandler:^(NSError* error) {
        const std::string text = error != nil ? utf8(error.localizedDescription) : std::string("no reason given");
        jage::core::emit(jage::core::Severity::Warning, "platform", geometry_refused_line(mask, text));
    }];
#else
    (void)when;
#endif
}
}  // namespace jage::platform::ios

@implementation JageSceneDelegate
- (void)scene:(UIScene*)scene willConnectToSession:(UISceneSession*)session options:(UISceneConnectionOptions*)options {
    (void)session;
    (void)options;
    if (![scene isKindOfClass:UIWindowScene.class]) return;
    if (g_scene != nil) {
        jage::core::emit(jage::core::Severity::Info, "platform", "a second scene connected: the game keeps its own scene and layer");
        return;
    }
    auto* window_scene = static_cast<UIWindowScene*>(scene);
    g_scene = window_scene;
    self.window = [[UIWindow alloc] initWithWindowScene:window_scene];
    self.window.rootViewController = [JageViewController new];
    [self.window makeKeyAndVisible];
    if (@available(iOS 26.0, *)) [self.window.rootViewController setNeedsUpdateOfPrefersInterfaceOrientationLocked];
    ios::request_game_orientation("at connect");
    UIView* view = self.window.rootViewController.view;
    [view layoutIfNeeded];
    const CGFloat scale = view.traitCollection.displayScale > 0 ? view.traitCollection.displayScale : view.contentScaleFactor;
    ios::DrawableSize d;
    {
        ios::Shared& s = ios::shared();
        const std::lock_guard guard(s.lock);
        s.layer = (__bridge_retained void*)view.layer;  // the process's one layer: the engine may use it until the end
        s.catalyst_window = JAGE_OS_CATALYST != 0;
        if (window_scene.screen.maximumFramesPerSecond > 0) s.max_hz = static_cast<double>(window_scene.screen.maximumFramesPerSecond);
        s.screen_scale = static_cast<double>(window_scene.screen.scale);
        s.screen_native_scale = static_cast<double>(window_scene.screen.nativeScale);
        s.display_scale = static_cast<double>(scale);
        s.width_points = static_cast<double>(view.bounds.size.width);
        s.height_points = static_cast<double>(view.bounds.size.height);
        d = s.drawable();
    }
    ios::apply(SceneCall::Connect, d.width, d.height, d.scale);
    g_link_target = [JageDisplayTarget new];
    g_link = [CADisplayLink displayLinkWithTarget:g_link_target selector:@selector(tick:)];
    const float max = static_cast<float>(ios::display_max_hz());
    g_link.preferredFrameRateRange = CAFrameRateRangeMake(max, max, max);
    g_link.paused = YES;
    [g_link addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
    jage::core::emit(jage::core::Severity::Info, "platform", "scene connected: " + std::to_string(static_cast<int>(view.bounds.size.width)) + " x " + std::to_string(static_cast<int>(view.bounds.size.height)) +
                     " points at " + std::to_string(scale) + " pixels per point, screen scale " + std::to_string(window_scene.screen.scale) + " native scale " +
                     std::to_string(window_scene.screen.nativeScale) + ", display up to " + std::to_string(static_cast<int>(ios::display_max_hz())) + " Hz");
    jage::platform::apple_watch_gamepads();
    ios::watch_thermal_state();
    ios::start_engine("the window's view has its CAMetalLayer");
}
- (void)sceneWillEnterForeground:(UIScene*)scene {
    if (scene != g_scene) return;
    ios::apply(SceneCall::WillEnterForeground);
    run_link(true);
}
- (void)sceneDidBecomeActive:(UIScene*)scene {
    if (scene != g_scene) return;
    ios::apply(SceneCall::DidBecomeActive);
    run_link(true);
}
- (void)sceneWillResignActive:(UIScene*)scene {
    if (scene != g_scene) return;
    ios::touch_translator().forget();  // the input core cancels the fingers at the blur; UIKit's later ends find no finger
    ios::apply(SceneCall::WillResignActive);
    jage::platform::backend::window_deactivated(ios::kWindow);
}
- (void)sceneDidEnterBackground:(UIScene*)scene {
    if (scene != g_scene) return;
    run_link(false);
    ios::apply(SceneCall::DidEnterBackground);
    jage::platform::backend::window_deactivated(ios::kWindow);
}
// A turn by 180 degrees changes neither the bounds nor the insets: the scene's geometry change brings the orientation.
- (void)windowScene:(UIWindowScene*)scene didUpdateCoordinateSpace:(id<UICoordinateSpace>)space interfaceOrientation:(UIInterfaceOrientation)orientation traitCollection:(UITraitCollection*)traits {
    (void)space;
    (void)orientation;
    (void)traits;
    if (scene != g_scene) return;
    if (UIView* view = scene.windows.firstObject.rootViewController.view; view != nil) ios::note_geometry(view);
}
- (void)windowScene:(UIWindowScene*)scene didUpdateEffectiveGeometry:(UIWindowSceneGeometry*)previous {
    (void)previous;
    if (scene != g_scene) return;
    if (UIView* view = scene.windows.firstObject.rootViewController.view; view != nil) ios::note_geometry(view);
#if !JAGE_OS_CATALYST
    if (@available(iOS 26.0, *)) {
        UIWindowSceneGeometry* now = scene.effectiveGeometry;
        if (now.isInteractivelyResizing) return;
        if (g_geometry_asked) {
            std::string answer = ios::geometry_answer_line(static_cast<std::int32_t>(now.interfaceOrientation), ios::supported_orientations(), now.isInterfaceOrientationLocked);
            if (answer != g_geometry_answer) jage::core::emit(jage::core::Severity::Info, "platform", answer);
            g_geometry_answer = std::move(answer);
        }
        ios::request_game_orientation("after a geometry change");
    }
#endif
}
- (void)sceneDidDisconnect:(UIScene*)scene {
    if (scene != g_scene) return;
    run_link(false);
    ios::apply(SceneCall::Disconnect);
}
@end

@interface JageAppDelegate : UIResponder <UIApplicationDelegate>
@end

@implementation JageAppDelegate
- (UISceneConfiguration*)application:(UIApplication*)application configurationForConnectingSceneSession:(UISceneSession*)session options:(UISceneConnectionOptions*)options {
    (void)application;
    (void)options;
    // only the application's own scene runs the game; an external display's scene gets the system's
    if (![session.role isEqualToString:UIWindowSceneSessionRoleApplication]) return [[UISceneConfiguration alloc] initWithName:nil sessionRole:session.role];
    UISceneConfiguration* c = [[UISceneConfiguration alloc] initWithName:@"jage" sessionRole:session.role];
    c.delegateClass = JageSceneDelegate.class;
    return c;
}
- (void)applicationDidReceiveMemoryWarning:(UIApplication*)application {
    (void)application;
    jage::core::emit(jage::core::Severity::Warning, "platform", "the system is short of memory (applicationDidReceiveMemoryWarning)");
    ios::apply(SceneCall::MemoryWarning);
}
- (void)applicationWillTerminate:(UIApplication*)application {
    (void)application;
    run_link(false);
    ios::apply(SceneCall::Disconnect);
    // the process ends when this returns: the game's quit gets the engine thread's time up to the bound
    ios::Engine& e = ios::engine();
    std::unique_lock guard(e.lock);
    e.ended_cv.wait_for(guard, std::chrono::duration<double>(ios::kQuitWaitSeconds), [&] { return e.ended || !e.started; });
}
@end

namespace jage::platform::ios {

Shared& shared() noexcept {
    static Shared s;
    return s;
}

double display_max_hz() noexcept {
    Shared& s = shared();
    const std::lock_guard guard(s.lock);
    return s.max_hz > 0.0 ? s.max_hz : 60.0;
}

ScreenScales screen_scales() noexcept {
    Shared& s = shared();
    const std::lock_guard guard(s.lock);
    return ScreenScales{s.screen_scale, s.screen_native_scale};
}

bool active_display(std::uint32_t& rotation, std::uint32_t& width, std::uint32_t& height) noexcept {
    Shared& s = shared();
    const std::lock_guard guard(s.lock);
    if (!s.life.connected || s.life.ended) return false;
    std::uint32_t rot = 0;
    switch (s.orientation) {
    case ScreenOrientation::Portrait: rot = 0; break;
    case ScreenOrientation::LandscapeRight: rot = 1; break;
    case ScreenOrientation::PortraitUpsideDown: rot = 2; break;
    case ScreenOrientation::LandscapeLeft: rot = 3; break;
    case ScreenOrientation::Unknown: return false;
    }
    const DrawableSize d = s.drawable();
    if (d.width == 0 || d.height == 0) return false;
    rotation = rot;
    width = d.width;
    height = d.height;
    return true;
}

void request_window_size(std::uint32_t width_points, std::uint32_t height_points) {
    dispatch_async(dispatch_get_main_queue(), ^{
        if (g_scene == nil) return;
        // the layout sizes the drawable with the window's high DPI switch and drawable scale
        [g_scene.windows.firstObject.rootViewController.view setNeedsLayout];
#if JAGE_OS_CATALYST
        // a Mac window takes the size the game asks for; on a device the scene fills the screen
        if (width_points != 0 && height_points != 0) {
            const CGSize size = CGSizeMake(width_points, height_points);
            g_scene.sizeRestrictions.minimumSize = size;
            g_scene.sizeRestrictions.maximumSize = size;
        }
#else
        (void)width_points;
        (void)height_points;
#endif
    });
}

void request_idle_timer(bool keep_screen_on) noexcept {
    g_keep_screen_on.store(keep_screen_on, std::memory_order_release);
    dispatch_async(dispatch_get_main_queue(), ^{ apply_idle_timer(); });
}

void request_window_title(const std::string& title) {
    NSString* text = [NSString stringWithUTF8String:title.c_str()];
    dispatch_async(dispatch_get_main_queue(), ^{
        if (g_scene != nil && text != nil) g_scene.title = text;
    });
}

int run_application(int argc, char** argv) {
    if (windowless(argc, argv)) {
#if JAGE_OS_CATALYST
        // UIKit's launch on the Mac needs a window server for its scene; the main queue alone takes the engine's exit
        g_sceneless.store(true, std::memory_order_release);
        start_engine("a run without a window");
        dispatch_main();
#else
        start_engine("a run without a window");
#endif
    }
    @autoreleasepool {
        return UIApplicationMain(argc, argv, nil, NSStringFromClass(JageAppDelegate.class));
    }
}

}  // namespace jage::platform::ios
