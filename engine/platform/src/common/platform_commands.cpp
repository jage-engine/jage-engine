// `jage platform` and the platform test-scene probe.
#if defined(__linux__)
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#elif defined(__APPLE__)
#include <mach/mach.h>
#endif

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

#include "../linux/linux_gamepad_translate.hpp"
#include "jage/core/command.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/core/probes.hpp"
#include "jage/core/timing.hpp"
#include "jage/platform/adapter.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/backend.hpp"
#include "jage/platform/dialog.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/foreground.hpp"
#include "jage/platform/inject.hpp"
#include "jage/platform/pointer.hpp"
#include "jage/platform/java.hpp"
#include "jage/platform/java_report.hpp"
#include "jage/platform/termination.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"
#include "jage/platform/window.hpp"

namespace jage::platform {
namespace {

bool has_flag(std::span<const std::string_view> args, std::string_view name) {
    for (const std::string_view a : args) if (a == name) return true;
    return false;
}

core::json::Value budget_json(const WriteBudget& b) {
    core::json::Object o;
    o.emplace_back("limited", b.limited());
    o.emplace_back("max_writes_per_minute", static_cast<std::int64_t>(b.max_writes_per_minute));
    o.emplace_back("max_bytes_per_minute", b.max_bytes_per_minute);
    o.emplace_back("window_seconds", static_cast<std::int64_t>(b.window_seconds));
    o.emplace_back("writes_per_commit", static_cast<std::int64_t>(b.writes_per_commit));
    o.emplace_back("writes_per_blob", static_cast<std::int64_t>(b.writes_per_blob));
    o.emplace_back("automatic_share", static_cast<double>(b.automatic_share));
    return core::json::Value(std::move(o));
}

std::string padded(std::string_view text, std::size_t width) {
    std::string out(text);
    if (out.size() < width) out.append(width - out.size(), ' ');
    return out;
}

// The nanoseconds one sleep check of a drain costs: both clocks and the compare, timed over 10^6 checks on the thread's CPU clock.
std::int64_t sleep_check_ns() {
    constexpr int kChecks = 1'000'000;
    volatile std::int64_t sink = 0;
    const std::int64_t start = thread_cpu_ns();
    for (int i = 0; i < kChecks; ++i)
        if (continuous_ns() - awake_ns() - sink >= 250'000'000) sink = sink + 1;
    return (thread_cpu_ns() - start + kChecks / 2) / kChecks;
}

// How this build learns of a suspension: through the clocks on every platform; a port reports through the backend calls.
constexpr const char* kSuspendDetection = "clock";

const char* availability(bool available) noexcept { return available ? "available" : "not available"; }

}  // namespace

std::vector<std::string> platform_report() {
    const AdapterInfo& a = adapter();
    const WriteBudget& budget = write_budget();
    std::vector<std::string> out;
    char scale[32];
    std::snprintf(scale, sizeof scale, "%g", static_cast<double>(a.ui_scale_hint));
    out.push_back("platform " + std::string(platform_name(a.platform)) + " (" + std::string(a.name) + ") adapter " + std::string(a.backend));
    out.push_back("store " + (a.store_name.empty() ? std::string("-") : std::string(a.store_name)) + " console " + (a.console ? "yes" : "no") + " handheld " + (a.handheld_mode ? "yes" : "no") + " ui-scale " + scale);
    out.push_back(std::string("display ") + (has_display() ? "yes" : "no") + " batch-mode " + (batch_mode() ? "yes" : "no"));
    out.push_back("data-path " + data_path());
    out.push_back("persistent-data-path " + persistent_data_path());
    out.push_back("shared-data-path " + shared_data_path());
    if (budget.limited())
        out.push_back("write-budget " + std::to_string(budget.max_writes_per_minute) + " writes and " + std::to_string(budget.max_bytes_per_minute) + " bytes per minute over " +
                      std::to_string(budget.window_seconds) + " s, commit " + std::to_string(budget.writes_per_commit) + " + " + std::to_string(budget.writes_per_blob) + " per blob");
    else out.push_back("write-budget unlimited");
    out.push_back(std::string("suspend detection ") + kSuspendDetection + " budget " + std::to_string(suspend_state().budget_ns / 1'000'000) + " ms monotonic-counts-sleep " + (monotonic_counts_sleep() ? "yes" : "no") + " sleep-clocks " + (sleep_clocks_available() ? "yes" : "no"));
    out.push_back(std::string("c-library signals ") + availability(termination_signals_available()) + ", load-average " + availability(core::load_average_available()) + ", fifos " +
                  availability(fifos_available()));
    out.push_back(std::string("named-volumes ") + (named_volumes_available() ? "yes" : "no"));
    for (int c = 0; c < static_cast<int>(Capability::Count); ++c) {
        const CapabilityInfo info = capability(static_cast<Capability>(c));
        std::string line = "capability " + padded(capability_name(static_cast<Capability>(c)), 22) + " " + padded(info.available ? "available" : "unavailable", 11) + " " + std::string(info.backend);
        if (!info.available) line += ": " + std::string(info.reason);
        out.push_back(std::move(line));
    }
    out.push_back(java::availability_line());
    return out;
}

namespace {

// The calling thread's priority as the system keeps it: the nice on Linux and Android, the scheduler's base priority on macOS.
std::string thread_priority_value() {
#if defined(__linux__)
    return "nice " + std::to_string(::getpriority(PRIO_PROCESS, static_cast<id_t>(::syscall(SYS_gettid))));
#elif defined(__APPLE__)
    thread_extended_info_data_t info{};
    mach_msg_type_number_t count = THREAD_EXTENDED_INFO_COUNT;
    const mach_port_t self = ::mach_thread_self();
    const kern_return_t kr = ::thread_info(self, THREAD_EXTENDED_INFO, reinterpret_cast<thread_info_t>(&info), &count);
    (void)::mach_port_deallocate(::mach_task_self(), self);
    return kr != KERN_SUCCESS ? std::string("unread") : "priority " + std::to_string(info.pth_priority);
#else
    return "unread";
#endif
}

struct PriorityRun {
    ThreadPriority level = ThreadPriority::Normal;
    bool set = false;
    std::string before, after;
    std::atomic<bool> done{false};
};

void priority_thread(void* p) {
    PriorityRun& r = *static_cast<PriorityRun*>(p);
    r.before = thread_priority_value();
    r.set = set_current_thread_priority(r.level);
    r.after = thread_priority_value();
    r.done.store(true, std::memory_order_release);
}

// `jage platform --thread-priorities` (text only): each level on a fresh thread, set or refused, the value read back before and after.
int print_thread_priorities() {
    const char* names[] = {"Low", "Normal", "High", "TimeCritical"};
    for (int level = 0; level < 4; ++level) {
        PriorityRun r;
        r.level = static_cast<ThreadPriority>(level);
        ThreadHandle th;
        if (!start_thread_with_stack(ThreadKind::Work, std::size_t{256} << 10, &priority_thread, &r, th)) {
            std::printf("thread-priority %s: no thread\n", names[level]);
            return 1;
        }
        // wait before joining: on macOS pthread_join raises a lower-priority thread to the joiner's priority while it waits
        while (!r.done.load(std::memory_order_acquire)) sleep_ns(100'000);
        join_thread(th);
        std::printf("thread-priority %-12s %-7s %s -> %s\n", names[level], r.set ? "set" : "refused", r.before.c_str(), r.after.c_str());
    }
    return 0;
}

// `jage platform --suspend <seconds> [--json]`: the options, the run that prints nothing, and its printing.
struct SuspendOptions {
    std::int64_t slept_ns = 0;
    bool json = false;
};
struct SuspendResult {
    bool suspending = false, resumed = false;  // the events came, in this order
    std::int64_t slept_ns = 0;                 // what the Resumed reported
};

// false: the value is no number of seconds from 0 to 86400 (exit 2)
bool parse_suspend(std::string_view value, bool json, SuspendOptions& out) {
    const std::string text(value);
    char* end = nullptr;
    const double seconds = text.empty() ? -1 : std::strtod(text.c_str(), &end);
    if (end != text.c_str() + text.size() || !(seconds >= 0 && seconds <= 86400)) return false;
    out.slept_ns = static_cast<std::int64_t>(seconds * 1e9 + 0.5);
    out.json = json;
    return true;
}

// One injected suspension of that length and the poll after it.
SuspendResult run_suspend(const SuspendOptions& o) {
    std::vector<Event> events;
    (void)poll_events(events);
    inject_suspend(o.slept_ns);
    (void)poll_events(events);
    SuspendResult r;
    for (const Event& e : events) {
        if (e.type == EventType::Suspending) r.suspending = true;
        else if (e.type == EventType::Resumed && r.suspending) {
            r.resumed = true;
            r.slept_ns = e.slept_ns;
        }
    }
    return r;
}

// Prints the result and returns the exit code: 0 with the pair, 1 without it.
int print_suspend(const SuspendOptions& o, const SuspendResult& r) {
    if (o.json) {
        core::json::Object out;
        out.emplace_back("suspending", r.suspending);
        out.emplace_back("resumed", r.resumed);
        out.emplace_back("slept_ns", r.slept_ns);
        std::printf("%s\n", core::json::write(core::json::Value(std::move(out))).c_str());
    } else {
        if (r.suspending) std::printf("Suspending\n");
        if (r.resumed) std::printf("Resumed %.3f s\n", static_cast<double>(r.slept_ns) / 1e9);
    }
    return r.suspending && r.resumed ? 0 : 1;
}

// `jage platform --raise-window <pid>`: that process's window in front (manual 04, "Other processes' windows"); the reason and exit 1 where the system refuses.
int raise_window(std::span<const std::string_view> args, std::size_t i) {
    const std::string text = i + 1 < args.size() ? std::string(args[i + 1]) : std::string();
    char* end = nullptr;
    const unsigned long long pid = text.empty() ? 0 : std::strtoull(text.c_str(), &end, 10);
    if (text.empty() || end != text.c_str() + text.size() || pid == 0 || pid > 0xFFFFFFFFull) {
        core::emit(core::Severity::Error, "platform", "--raise-window takes a process id");
        return 2;
    }
    std::string why;
    if (!raise_process_window(static_cast<std::uint32_t>(pid), why)) {
        core::emit(core::Severity::Error, "platform", why);
        return 1;
    }
    std::printf("raised %llu\n", pid);
    return 0;
}

// `jage platform [--init] [--json [--measure]] | --thread-priorities | --suspend <seconds> [--json] | --raise-window <pid> | --foreground`: what the running
// adapter offers. --init opens the window system first so the display capabilities resolve.
int cmd_platform(std::span<const std::string_view> args) {
    if (has_flag(args, "--thread-priorities")) return print_thread_priorities();
    if (has_flag(args, "--foreground")) {
        std::printf("%u\n", foreground_process_id());
        return 0;
    }
    for (std::size_t i = 0; i < args.size(); ++i)
        if (args[i] == "--raise-window") return raise_window(args, i);
    for (std::size_t i = 0; i < args.size(); ++i) {
        if (args[i] != "--suspend") continue;
        SuspendOptions o;
        if (i + 1 >= args.size() || !parse_suspend(args[i + 1], has_flag(args, "--json"), o)) {
            core::emit(core::Severity::Error, "platform", "--suspend takes the seconds slept, 0 to 86400");
            return 2;
        }
        if (has_flag(args, "--init")) (void)init();
        return print_suspend(o, run_suspend(o));
    }
    if (has_flag(args, "--init")) (void)init();
    const AdapterInfo& a = adapter();
    const WriteBudget& budget = write_budget();
    if (has_flag(args, "--json")) {
        core::json::Object o;
        o.emplace_back("platform", platform_name(a.platform));
        o.emplace_back("name", a.name);
        o.emplace_back("backend", a.backend);
        o.emplace_back("store", a.store_name);
        o.emplace_back("console", a.console);
        o.emplace_back("handheld", a.handheld_mode);
        o.emplace_back("ui_scale_hint", static_cast<double>(a.ui_scale_hint));
        o.emplace_back("display", has_display());
        o.emplace_back("batch_mode", batch_mode());
        o.emplace_back("data_path", data_path());
        o.emplace_back("persistent_data_path", persistent_data_path());
        o.emplace_back("shared_data_path", shared_data_path());
        o.emplace_back("write_budget", budget_json(budget));
        core::json::Object suspend;
        suspend.emplace_back("detection", kSuspendDetection);
        suspend.emplace_back("budget_ms", suspend_state().budget_ns / 1'000'000);
        suspend.emplace_back("monotonic_counts_sleep", monotonic_counts_sleep());
        suspend.emplace_back("sleep_clocks", sleep_clocks_available());
        // a measurement only when asked for: the query's output stays the same from run to run
        if (has_flag(args, "--measure")) suspend.emplace_back("sleep_check_ns", sleep_check_ns());
        o.emplace_back("suspend", std::move(suspend));
        core::json::Object c_library;
        c_library.emplace_back("signals", termination_signals_available());
        c_library.emplace_back("load_average", core::load_average_available());
        c_library.emplace_back("fifos", fifos_available());
        o.emplace_back("c_library", std::move(c_library));
        o.emplace_back("named_volumes", named_volumes_available());
        core::json::Array caps;
        for (int c = 0; c < static_cast<int>(Capability::Count); ++c) {
            const CapabilityInfo info = capability(static_cast<Capability>(c));
            core::json::Object entry;
            entry.emplace_back("name", capability_name(static_cast<Capability>(c)));
            entry.emplace_back("available", info.available);
            entry.emplace_back("backend", info.backend);
            entry.emplace_back("reason", info.reason);
            caps.emplace_back(std::move(entry));
        }
        o.emplace_back("capabilities", std::move(caps));
        std::fputs(core::json::write(core::json::Value(std::move(o))).c_str(), stdout);
        return 0;
    }
    for (const std::string& line : platform_report()) std::printf("%s\n", line.c_str());
    return 0;
}

bool check(bool ok, const char* what) {
    if (!ok) core::emit(core::Severity::Error, "platform", what);
    return ok;
}

// Every input class through the injection path, a scripted dialog, the application settings and the write budget; no display needed.
bool probe_platform() {
    bool ok = true;
    const AdapterInfo& a = adapter();
    ok &= check(a.platform != PlatformId::Unknown && !a.name.empty(), "the adapter has no name");
    for (int c = 0; c < static_cast<int>(Capability::Count); ++c) {
        const CapabilityInfo info = capability(static_cast<Capability>(c));
        ok &= check(!info.backend.empty() && (info.available || !info.reason.empty()), "a capability resolves to a backend or a reason");
    }
    std::vector<Event> events;
    (void)poll_events(events);
    reset_injected_input();
    (void)poll_events(events);
    inject_key(0, Key::A, true);
    inject_text(0, "\xC3\xA4");
    inject_mouse_move(0, 12, 34);
    inject_mouse_button(0, MouseButton::Left, true);
    inject_scroll(0, 0, 3);
    inject_touch(0, TouchPhase::Began, 7, 5, 6, 0.5f);
    MotionState motion_in;
    motion_in.acceleration[2] = -1.0f;
    inject_motion(motion_in);
    const std::uint32_t pad = add_virtual_gamepad();
    GamepadState pad_state;
    pad_state.buttons[static_cast<int>(GamepadButton::A)] = true;
    pad_state.axes[static_cast<int>(GamepadAxis::LeftTrigger)] = 0.75f;
    ok &= check(pad != kNoGamepad && inject_gamepad_state(pad, pad_state), "a virtual gamepad takes a state");
    ok &= check(!key_down(Key::A), "injected input changes the state at the poll, not before");
    (void)poll_events(events);
    float mx = 0, my = 0;
    mouse_position(0, mx, my);
    ok &= check(key_down(Key::A) && mouse_down(MouseButton::Left) && mx == 12 && my == 34, "keys, buttons and the pointer read back");
    ok &= check(touches().size() == 1 && touches()[0].id == 7 && motion().available && motion().acceleration[2] == -1.0f, "touch and motion read back");
    ok &= check(pad != kNoGamepad && gamepad(pad).connected && gamepad(pad).buttons[static_cast<int>(GamepadButton::A)] && gamepad(pad).axes[static_cast<int>(GamepadAxis::LeftTrigger)] == 0.75f, "the virtual gamepad reads back");
    std::size_t texts = 0, scrolls = 0;
    for (const Event& e : events) {
        if (e.type == EventType::Text && e.codepoint == 0xE4) ++texts;
        if (e.type == EventType::MouseScroll && e.y == 3) ++scrolls;
    }
    ok &= check(texts == 1 && scrolls == 1, "text and scroll arrive as events");
    reset_injected_input();
    (void)poll_events(events);
    ok &= check(!key_down(Key::A) && !mouse_down(MouseButton::Left) && touches().empty() && !motion().available && !gamepad(pad).connected, "reset releases everything injected");
    DialogAnswer answer;
    answer.result = MessageResult::Yes;
    queue_dialog_answer(answer);
    MessageBoxDesc box;
    box.title = "probe";
    box.text = "question";
    box.buttons = MessageButtons::YesNo;
    ok &= check(message_box(box) == MessageResult::Yes && dialog_answers_pending() == 0 && !last_dialog().shown, "a scripted dialog is answered without a window");
    const int target = target_frame_rate(), vsync = vsync_count();
    set_target_frame_rate(240);
    set_vsync_count(7);
    ok &= check(target_frame_rate() == 240 && vsync_count() == 4, "target frame rate and vsync count are kept, the count within 0 to 4");
    set_target_frame_rate(target);
    set_vsync_count(vsync);
    WriteBudget limited;
    limited.max_writes_per_minute = 64;
    limited.writes_per_commit = 4;
    ok &= check(limited.limited() && limited.estimate_writes(3) == 4 && !WriteBudget{}.limited(), "the write budget model");
    return ok;
}

void run_elsewhere(void (*fn)(void*), void* context) {
    ThreadHandle t;
    if (start_thread_with_stack(ThreadKind::Work, 256 * 1024, fn, context, t)) join_thread(t);
}

// Off Android every Java call answers NotAvailable and allocates nothing to say so; on Android the device report passes.
bool probe_java() {
    namespace j = java;
    if (j::available()) {
        bool ok = true;
        const j::Report report = j::device_report(&run_elsewhere);
        for (const std::string& line : report.lines) ok &= check(line.find("FAILED") == std::string::npos, line.c_str());
        return ok && !report.failed;
    }
    j::Handle h = 7;
    j::Member m = 9;
    j::Result r;
    const j::Value arg = j::Value::int_(1);
    bool ok = check(j::find_class("java.lang.Math", h) == j::Status::NotAvailable && h == 0, "find_class answers NotAvailable");
    ok &= check(j::activity(h) == j::Status::NotAvailable && j::last_error().status == j::Status::NotAvailable, "activity answers NotAvailable");
    ok &= check(j::resolve_member(1, j::MemberKind::StaticMethod, "abs", {&arg, 1}, j::Type::Int, false, m) == j::Status::NotAvailable && m == 0, "resolve_member answers NotAvailable");
    ok &= check(j::call(1, 0, {&arg, 1}, r) == j::Status::NotAvailable && r.value.type == 0, "call answers NotAvailable with a zero result");
    const j::Report report = j::device_report(&run_elsewhere);
    ok &= check(!report.failed && report.lines.front().starts_with("java: not available"), "the device report says why");
    j::release(h);
    return ok;
}

bool probe_device_classes() {
    bool ok = true;
    std::vector<Event> events;
    pin_device_class(DeviceClass::None);
    reset_injected_input();
    (void)poll_events(events);
    const DeviceClass pad_classes[] = {
        DeviceClass::GamepadGeneric, DeviceClass::GamepadLetters, DeviceClass::GamepadShapes,
        DeviceClass::GamepadLettersMirrored, DeviceClass::Handheld, DeviceClass::PlatformOwn,
    };
    for (const DeviceClass cls : pad_classes) {
        const std::uint32_t slot = add_virtual_gamepad(cls);
        ok &= check(slot != kNoGamepad, "a virtual gamepad slot is allocated for each class");
        if (slot == kNoGamepad) continue;
        GamepadState state;
        state.connected = true;
        state.buttons[static_cast<int>(GamepadButton::A)] = true;
        ok &= check(inject_gamepad_state(slot, state), "virtual gamepad accepts state");
        (void)poll_events(events);
        ok &= check(gamepad_info(slot).device_class == cls && gamepad_info(slot).source == GamepadInfoSource::Injected, "virtual gamepad reports its class");
        ok &= check(active_device_class() == cls && active_gamepad() == slot, "actuation sets active device class");
        remove_virtual_gamepad(slot);
        (void)poll_events(events);
    }
    inject_key(0, Key::A, true);
    (void)poll_events(events);
    ok &= check(active_device_class() == DeviceClass::KeyboardMouse, "key actuation restores keyboard-mouse class");
    pin_device_class(DeviceClass::None);
    reset_injected_input();
    (void)poll_events(events);
    return ok;
}

bool probe_linux_gamepad() {
    namespace ev = linux_evdev;
    bool ok = true;

    ev::DeviceDescriptor deck;
    deck.vendor = ev::kVendorValve;
    deck.product = ev::kProductSteamDeck;
    std::strcpy(deck.name, "Valve Software Steam Deck Controller");
    deck.has_ev_key = deck.has_ev_abs = deck.has_ev_ff = deck.has_ff_rumble = deck.has_btn_south = true;
    deck.abs_x = {-32768, 32767, 0, true};
    deck.abs_y = {-32768, 32767, 0, true};
    deck.abs_rx = {-32768, 32767, 0, true};
    deck.abs_ry = {-32768, 32767, 0, true};
    deck.abs_hat0x = {-32767, 32767, 0, true};
    deck.abs_hat0y = {-32767, 32767, 0, true};
    deck.abs_hat2x = {0, 32767, 0, true};
    deck.abs_hat2y = {0, 32767, 0, true};

    ev::DeviceDescriptor steam_virt = deck;
    steam_virt.product = ev::kProductSteamInputVirtual;
    std::strcpy(steam_virt.name, "Microsoft Virtual Gamepad");
    steam_virt.abs_hat0x = {-1, 1, 0, true};
    steam_virt.abs_hat0y = {-1, 1, 0, true};
    steam_virt.abs_hat2x = {};
    steam_virt.abs_hat2y = {};
    steam_virt.abs_z = {0, 255, 0, true};
    steam_virt.abs_rz = {0, 255, 0, true};

    ev::DeviceDescriptor generic;
    generic.vendor = 0x0079u;
    generic.product = 0x0006u;
    std::strcpy(generic.name, "Generic USB Joystick");
    generic.has_ev_key = generic.has_ev_abs = generic.has_joystick_buttons = true;
    generic.abs_x = {0, 255, 128, true};
    generic.abs_y = {0, 255, 128, true};
    generic.abs_z = {0, 255, 128, true};
    generic.abs_rz = {0, 255, 128, true};

    ok &= check(ev::is_gamepad_device(deck) && ev::make_gamepad_info(deck).device_class == DeviceClass::Handheld,
                "Steam Deck evdev descriptor classifies as Handheld");
    ok &= check(ev::is_gamepad_device(generic) && ev::make_gamepad_info(generic).device_class == DeviceClass::GamepadGeneric,
                "generic HID joystick descriptor classifies as GamepadGeneric");

    // Translate Steam Deck and generic evdev recorded events.
    ev::PadTranslator deck_tr;
    deck_tr.configure(deck);
    const ev::RawEvent deck_ev[] = {
        {ev::kEvAbs, ev::kAbsY, -32768},
        {ev::kEvAbs, ev::kAbsLeftTriggerHat2, 32767},
        {ev::kEvAbs, ev::kAbsHat0X, -20000},
        {ev::kEvKey, ev::kBtnNorth, 1},
        {ev::kEvKey, ev::kBtnNorth, 2},
        {ev::kEvSyn, ev::kSynReport, 0},
    };
    ok &= check(deck_tr.apply_events(deck_ev) &&
                deck_tr.state.axes[static_cast<int>(GamepadAxis::LeftY)] == 1.0f &&
                deck_tr.state.axes[static_cast<int>(GamepadAxis::LeftTrigger)] == 1.0f &&
                deck_tr.state.buttons[static_cast<int>(GamepadButton::Y)] &&
                !deck_tr.state.buttons[static_cast<int>(GamepadButton::X)] &&
                !deck_tr.state.buttons[static_cast<int>(GamepadButton::DpadLeft)],
                "Steam Deck evdev translation maps inverted Y, 0..32767 HAT2 trigger, ignores wide HAT0 trackpad, BTN_NORTH->Y, and repeat value==2");

    ev::PadTranslator gen_tr;
    gen_tr.configure(generic);
    const ev::RawEvent gen_ev[] = {
        {ev::kEvAbs, ev::kAbsZ, 255},
        {ev::kEvKey, ev::kBtnThumb2, 1},
        {ev::kEvKey, ev::kBtnBase, 1},
        {ev::kEvSyn, ev::kSynReport, 0},
    };
    ok &= check(gen_tr.apply_events(gen_ev) &&
                gen_tr.state.axes[static_cast<int>(GamepadAxis::RightX)] == 1.0f &&
                gen_tr.state.buttons[static_cast<int>(GamepadButton::A)] &&
                gen_tr.state.axes[static_cast<int>(GamepadAxis::LeftTrigger)] == 1.0f,
                "generic BTN_JOYSTICK translation maps alt right stick, BTN_THUMB2->A, and digital trigger");

    // Bidirectional Steam Input 0x1205/0x11FF and grabbed-node dedup in both connect orders.
    ev::EvdevSession::Sink noop_sink;
    {
        ev::EvdevSession s1;
        ok &= check(s1.connect(1, deck, true, noop_sink) && s1.slot_of(1) == 0, "order (a): 0x1205 takes slot 0");
        ok &= check(s1.connect(2, steam_virt, true, noop_sink) && s1.slot_of(2) == 0 && s1.standby_count() == 1,
                    "order (a): 0x11FF supersedes 0x1205 into standby");
        ok &= check(s1.disconnect(2, noop_sink) && s1.slot_of(1) == 0 && s1.standby_count() == 0,
                    "order (a): disconnecting 0x11FF restores 0x1205 to slot 0");
    }
    {
        ev::EvdevSession s2;
        ok &= check(s2.connect(3, steam_virt, true, noop_sink) && s2.slot_of(3) == 0, "order (b): 0x11FF takes slot 0");
        ok &= check(s2.connect(4, deck, true, noop_sink) && s2.slot_of(3) == 0 && s2.standby_count() == 1,
                    "order (b): 0x1205 enters standby directly while 0x11FF is active");
        ok &= check(s2.disconnect(3, noop_sink) && s2.slot_of(4) == 0, "order (b): disconnecting 0x11FF promotes 0x1205");
        ev::DeviceDescriptor grabbed = generic;
        grabbed.grabbed_by_other = true;
        ok &= check(s2.connect(5, grabbed, false, noop_sink) && s2.standby_count() == 1 && s2.active_count() == 1,
                    "grabbed node enters standby without claiming an active slot");
    }

    // Rumble encoding and unsupported reporting.
    const ev::RumbleCommand rc_ok = ev::encode_rumble(true, true, 0.5f, 1.0f);
    const ev::RumbleCommand rc_no_ff = ev::encode_rumble(false, true, 1.0f, 1.0f);
    const ev::RumbleCommand rc_ro = ev::encode_rumble(true, false, 1.0f, 1.0f);
    ok &= check(rc_ok.supported && rc_ok.play && rc_ok.strong_magnitude == 32768u && rc_ok.weak_magnitude == 65535u,
                "encode_rumble quantizes magnitudes via saturate_cast<uint16_t>(round)");
    ok &= check(!rc_no_ff.supported && !rc_ro.supported, "encode_rumble reports unsupported without FF_RUMBLE or write access");

    // Unfocused-window hardware gamepad and rumble suppression.
    struct RumbleSeen { float low = -1.0f, high = -1.0f; std::uint32_t stops = 0; } seen;
    const auto obs = [](std::uint32_t idx, float lo, float hi, void* user) noexcept {
        if (idx != 0) return;
        auto* r = static_cast<RumbleSeen*>(user);
        r->low = lo;
        r->high = hi;
        if (lo == 0.0f && hi == 0.0f) ++r->stops;
    };
    backend::set_rumble_observer(obs, &seen);
    std::vector<Event> events;
    pin_device_class(DeviceClass::None);
    reset_injected_input();
    (void)poll_events(events);
    set_input_needs_focus(0, true);
    GamepadState hw;
    hw.connected = true;
    hw.buttons[static_cast<int>(GamepadButton::A)] = true;
    backend::set_gamepad(0, hw);
    (void)poll_events(events);
    set_gamepad_rumble(0, 0.5f, 0.25f);
    ok &= check(gamepad(0).buttons[static_cast<int>(GamepadButton::A)] && seen.low == 0.5f && seen.high == 0.25f,
                "focused hardware pad and rumble pass through");
    const std::uint32_t stops_before = seen.stops;
    Event blur;
    blur.type = EventType::WindowBlur;
    blur.window = 0;
    backend::queue_event(blur);
    (void)poll_events(events);
    set_gamepad_rumble(0, 0.9f, 0.9f);
    ok &= check(gamepad(0).connected && !gamepad(0).buttons[static_cast<int>(GamepadButton::A)] &&
                gamepad_released(0, GamepadButton::A) && seen.stops > stops_before && seen.low == 0.0f && seen.high == 0.0f,
                "unfocused window zeroes hardware pad, emits released edge, and mutes rumble");

    set_input_needs_focus(0, false);
    set_ignore_unfocused_gamepads(true);
    backend::set_gamepad(0, GamepadState{});
    backend::set_gamepad_info(0, GamepadInfo{});
    reset_injected_input();
    (void)poll_events(events);
    backend::set_rumble_observer(nullptr, nullptr);
    return ok;
}

bool probe_pen() {
    bool ok = true;
    std::vector<Event> events;
    reset_injected_input();
    (void)poll_events(events);
    (void)pointer_count(0);
    PenInput hover;
    hover.phase = TouchPhase::Stationary;
    hover.id = 9;
    hover.x = 40.0f;
    hover.y = 50.0f;
    hover.tilt_x = 0.25f;
    hover.tilt_y = -0.5f;
    hover.in_range = true;
    inject_pen(0, hover);
    (void)poll_events(events);
    PenState ps = pen_snapshot();
    ok &= check(ps.in_range && !ps.contact && ps.x == 40.0f && ps.y == 50.0f && ps.tilt_x == 0.25f && ps.tilt_y == -0.5f && pen_in_range_pressed(),
                "pen hover updates snapshot and in_range pressed edge");
    PenInput down = hover;
    down.phase = TouchPhase::Began;
    down.pressure = 0.65f;
    down.radius = 4.5f;
    down.barrel = true;
    inject_pen(0, down);
    PenInput move = down;
    move.phase = TouchPhase::Moved;
    move.x = 60.0f;
    move.y = 55.0f;
    move.pressure = 0.85f;
    move.radius = 6.0f;
    inject_pen(0, move);
    (void)poll_events(events);
    ps = pen_snapshot();
    ok &= check(ps.contact && ps.tip && ps.pressure == 0.85f && ps.radius == 6.0f && ps.barrel && pen_tip_pressed() && pen_barrel_pressed(),
                "pen stroke updates pressure, radius, barrel and edges");
    PointerState e0, e1;
    ok &= check(pointer_event_count(0) == 2 && pointer_event_at(0, 0, 100, 100, 1.0f, e0) && pointer_event_at(0, 1, 100, 100, 1.0f, e1) &&
                e0.pressure == 0.65f && e1.pressure == 0.85f && e1.pointer_kind == PointerKind::Pen && e1.radius == 6.0f,
                "uncoalesced per-event pointer stream preserves both pen samples");
    PenInput lift = down;
    lift.phase = TouchPhase::Ended;
    inject_pen(0, lift);
    inject_touch(0, TouchPhase::Began, 3, 12.0f, 18.0f, 0.4f, 9.5f);
    (void)poll_events(events);
    ok &= check(!pen_snapshot().contact && pen_tip_released() && touches().size() == 1 && touches()[0].radius == 9.5f && touches()[0].pressure == 0.4f,
                "pen lift clears contact and touch carries radius and pressure");
    reset_injected_input();
    (void)poll_events(events);
    ok &= check(!pen_snapshot().in_range && !pen_snapshot().contact && touches().empty(), "reset clears pen and touch state");
    return ok;
}

bool probe_joystick() {
    bool ok = true;
    std::vector<Event> events;
    reset_injected_input();
    (void)poll_events(events);
    (void)pointer_count(0);
    const std::uint32_t slot = add_virtual_joystick();
    ok &= check(slot != kNoJoystick, "a virtual joystick takes a slot");
    JoystickState s;
    s.stick_x = 0.5f;
    s.stick_y = -0.5f;
    s.z = 1.0f;
    s.twist = -1.0f;
    s.hat_y = 1.0f;
    s.buttons[0] = true;
    ok &= check(inject_joystick_state(slot, s), "the virtual joystick takes a state");
    (void)poll_events(events);
    const JoystickState got = joystick_snapshot(slot);
    ok &= check(got.connected && got.stick_x == 0.5f && got.stick_y == -0.5f && got.z == 1.0f && got.twist == -1.0f && got.hat_y == 1.0f &&
                got.buttons[0] && joystick_pressed(slot, 0), "the joystick's axes, hat and trigger arrive with a pressed edge");
    inject_touch(0, TouchPhase::Began, 4, 10.0f, 10.0f);
    inject_touch(0, TouchPhase::Began, 5, 30.0f, 10.0f);
    (void)poll_events(events);
    PointerState first, second, lead;
    ok &= check(pointer_at_slot(0, 0, 100, 100, 1.0f, first) && first.id == 4 && pointer_at_slot(0, 1, 100, 100, 1.0f, second) && second.id == 5 &&
                primary_pointer(0, 100, 100, 1.0f, lead) && lead.id == 4, "two fingers take slots 0 and 1 and the first is the primary touch");
    inject_touch(0, TouchPhase::Ended, 4, 10.0f, 10.0f);
    inject_touch(0, TouchPhase::Began, 6, 50.0f, 10.0f);
    (void)poll_events(events);
    (void)poll_events(events);
    ok &= check(primary_pointer(0, 100, 100, 1.0f, lead) && lead.id == 6 && !pointer_at_slot(0, 0, 100, 100, 1.0f, first) &&
                pointer_at_slot(0, 1, 100, 100, 1.0f, second) && second.id == 5 && pointer_at_slot(0, 2, 100, 100, 1.0f, first) && first.id == 6,
                "a finger landing as the primary lifts takes it over, in the slot that was free when it landed");
    reset_injected_input();
    (void)poll_events(events);
    (void)poll_events(events);
    ok &= check(!joystick_snapshot(slot).connected && !primary_pointer(0, 100, 100, 1.0f, lead), "reset removes the joystick and the fingers");
    return ok;
}

}  // namespace
}  // namespace jage::platform

JAGE_TEST_SCENE_PROBE("joystick", "platform", &jage::platform::probe_joystick);
JAGE_TEST_SCENE_PROBE("java", "platform", &jage::platform::probe_java);
JAGE_TEST_SCENE_PROBE("device_classes", "platform", &jage::platform::probe_device_classes);
JAGE_TEST_SCENE_PROBE("linux_gamepad", "platform", &jage::platform::probe_linux_gamepad);
JAGE_TEST_SCENE_PROBE("pen", "platform", &jage::platform::probe_pen);
JAGE_COMMAND("platform", "platform", "Print the platform adapter, its capabilities, the write budget and the application paths", "[--init] [--json [--measure]] | --thread-priorities | --suspend <seconds> [--json] | --raise-window <pid> | --foreground", &jage::platform::cmd_platform, None,
             {.values = "suspend raise-window", .flags = "init json measure thread-priorities foreground"});
JAGE_TEST_SCENE_PROBE("platform", "platform", &jage::platform::probe_platform);
