#include "jage/platform/confine.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/display_rate.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <map>
#include <mutex>
#include <utility>

#include "jage/core/json.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/backend.hpp"
#include "jage/core/version.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"
#include "jage/core/apple_system.hpp"
#include "role_folder_internal.hpp"
#include "suspend_internal.hpp"
#if defined(__ANDROID__)
#include "../android/android_internal.hpp"
#endif
#include "../android/android_data.hpp"
#if JAGE_OS_IOS
#include "../ios/ios_internal.hpp"
#endif
#if JAGE_OS_MACOS
#include "../macos/macos_internal.hpp"
#endif

namespace jage::platform {
namespace {

std::atomic<bool> g_suspended{false};
std::atomic<std::uint64_t> g_resumes{0};

struct SuspendListeners {
    std::mutex lock;
    std::map<const void*, std::pair<SuspendListener, void*>> listeners;
};
SuspendListeners& suspend_listeners() {
    static SuspendListeners l;
    return l;
}
struct GpuHold {
    std::mutex lock;
    std::condition_variable changed;
    std::atomic<bool> requested{false}, refused{false};
    std::atomic<std::uint64_t> passed{0};
    int submitting = 0;
    std::uint64_t wakes = 0, parked = 0, at_hold = 0, waited = 0, last_waited = 0, last_through = 0;
};
GpuHold& gpu_hold() {
    static GpuHold h;
    return h;
}
std::atomic<int> g_batch{-1};  // -1: ask JAGE_BATCH once
std::atomic<int> g_target_frame_rate{-1};
std::atomic<int> g_vsync_count{1};
std::atomic<bool> g_late_input{false};
std::atomic<FramePacing> g_frame_pacing{FramePacing::Display};

struct Paths {
    std::mutex mutex;
    std::string data, loose, name{kEngineFolder};
};

Paths& paths() {
    static Paths p;
    return p;
}

struct Preferences {
    std::mutex mutex;
    bool loaded = false;
    std::string file;
    std::map<std::string, std::string, std::less<>> values;
};

constinit thread_local Preferences* visiting = nullptr;

Preferences& own_prefs() {
    static Preferences p;
    return p;
}
Preferences& prefs() { return visiting ? *visiting : own_prefs(); }

std::string preferences_file() {
    return visiting ? visiting->file : join(persistent_data_path(), "preferences.json");
}

void load_locked(Preferences& p) {
    if (p.loaded) return;
    p.loaded = true;
    std::string text;
    if (!read_text(preferences_file(), text)) return;
    core::json::Value doc;
    core::json::ParseError error;
    if (!core::json::parse(text, doc, error) || doc.type() != core::json::Type::Object) return;
    for (const auto& [key, value] : doc.as_object())
        if (value.type() == core::json::Type::String) p.values[key] = value.as_string();
}

#if defined(__linux__)
std::string first_line_value(const std::string& text, std::string_view key) {
    std::size_t at = text.find(key);
    if (at == std::string::npos) return {};
    at = text.find(':', at);
    if (at == std::string::npos) return {};
    const std::size_t end = text.find('\n', at);
    std::string v = text.substr(at + 1, end == std::string::npos ? std::string::npos : end - at - 1);
    while (!v.empty() && (v.front() == ' ' || v.front() == '\t')) v.erase(v.begin());
    while (!v.empty() && (v.back() == ' ' || v.back() == '\r')) v.pop_back();
    return v;
}
#endif

}  // namespace

bool application_suspended() noexcept { return g_suspended.load(std::memory_order_acquire); }
std::uint64_t application_resumes() noexcept { return g_resumes.load(std::memory_order_acquire); }

void set_suspend_listener(const void* key, SuspendListener listener, void* user) {
    SuspendListeners& l = suspend_listeners();
    const std::lock_guard guard(l.lock);
    if (listener == nullptr) l.listeners.erase(key);
    else l.listeners[key] = {listener, user};
}

namespace {
// inactive while either holds: the platform's own word and the suspension's
std::atomic<bool> g_platform_inactive{false}, g_ladder_suspended{false};

void apply_inactive() noexcept {
    SuspendListeners& l = suspend_listeners();
    const std::lock_guard guard(l.lock);
    const bool inactive = g_platform_inactive.load(std::memory_order_acquire) || g_ladder_suspended.load(std::memory_order_acquire);
    if (g_suspended.exchange(inactive, std::memory_order_acq_rel) == inactive) return;
    if (!inactive) g_resumes.fetch_add(1, std::memory_order_acq_rel);
    for (const auto& [key, entry] : l.listeners) entry.first(inactive, entry.second);
}
}  // namespace

void backend::set_application_suspended(bool suspended) noexcept {
    g_platform_inactive.store(suspended, std::memory_order_release);
    apply_inactive();
}

void detail::set_suspended_inactive(bool suspended) noexcept {
    g_ladder_suspended.store(suspended, std::memory_order_release);
    apply_inactive();
}

bool gpu_hold_requested() noexcept {
    GpuHold& h = gpu_hold();
    return h.requested.load(std::memory_order_acquire) && !h.refused.load(std::memory_order_acquire);
}
bool gpu_work_refused() noexcept { return gpu_hold().refused.load(std::memory_order_acquire); }
std::uint64_t gpu_submissions() noexcept { return gpu_hold().passed.load(std::memory_order_acquire); }

std::int64_t hold_gpu_work() noexcept {
    GpuHold& h = gpu_hold();
    std::unique_lock guard(h.lock);
    if (!gpu_hold_requested()) return 0;
    const std::int64_t start = monotonic_ns();
    const std::uint64_t wakes = h.wakes;
    ++h.parked;
    h.changed.notify_all();
    h.changed.wait(guard, [&] { return !gpu_hold_requested() || h.wakes != wakes; });
    --h.parked;
    return monotonic_ns() - start;
}

bool begin_gpu_submit() noexcept {
    GpuHold& h = gpu_hold();
    std::unique_lock guard(h.lock);
    if (gpu_hold_requested()) {
        ++h.waited;
        h.changed.notify_all();
        h.changed.wait(guard, [&] { return !gpu_hold_requested(); });
    }
    if (h.refused.load(std::memory_order_acquire)) return false;
    ++h.submitting;
    h.passed.fetch_add(1, std::memory_order_acq_rel);
    return true;
}

void end_gpu_submit() noexcept {
    GpuHold& h = gpu_hold();
    {
        const std::lock_guard guard(h.lock);
        --h.submitting;
    }
    h.changed.notify_all();
}

void backend::request_gpu_hold(bool hold) noexcept {
    GpuHold& h = gpu_hold();
    {
        const std::lock_guard guard(h.lock);
        const bool was = h.requested.load(std::memory_order_acquire);
        if (hold && !was) {
            h.at_hold = h.passed.load(std::memory_order_acquire);
            h.waited = 0;
        }
        if (!hold && was) {
            h.last_waited = h.waited;
            h.last_through = h.passed.load(std::memory_order_acquire) - h.at_hold;
        }
        h.requested.store(hold, std::memory_order_release);
    }
    h.changed.notify_all();
}

void backend::refuse_gpu_work() noexcept {
    GpuHold& h = gpu_hold();
    {
        const std::lock_guard guard(h.lock);
        h.refused.store(true, std::memory_order_release);
    }
    h.changed.notify_all();
}

void backend::wake_gpu_hold() noexcept {
    GpuHold& h = gpu_hold();
    {
        const std::lock_guard guard(h.lock);
        ++h.wakes;
    }
    h.changed.notify_all();
}

bool backend::wait_gpu_held(double timeout_seconds) noexcept {
    GpuHold& h = gpu_hold();
    std::unique_lock guard(h.lock);
    return h.changed.wait_for(guard, std::chrono::duration<double>(timeout_seconds), [&] { return h.submitting == 0 || !gpu_hold_requested(); }) && h.submitting == 0;
}

bool backend::wait_gpu_hold_parked(std::uint64_t parked, std::uint64_t waiting, double timeout_seconds) noexcept {
    GpuHold& h = gpu_hold();
    std::unique_lock guard(h.lock);
    return h.changed.wait_for(guard, std::chrono::duration<double>(timeout_seconds), [&] { return h.parked >= parked && h.waited >= waiting; });
}

void backend::last_gpu_hold(std::uint64_t& waited, std::uint64_t& let_through) noexcept {
    GpuHold& h = gpu_hold();
    const std::lock_guard guard(h.lock);
    waited = h.last_waited;
    let_through = h.last_through;
}

bool batch_mode() {
    int v = g_batch.load(std::memory_order_acquire);
    if (v >= 0) return v != 0;
    std::string env;
    v = (get_env("JAGE_BATCH", env) && env == "1") ? 1 : 0;
    int expected = -1;
    g_batch.compare_exchange_strong(expected, v);
    return g_batch.load(std::memory_order_acquire) != 0;
}

void set_batch_mode(bool on) noexcept { g_batch.store(on ? 1 : 0, std::memory_order_release); }

std::string data_path() {
    Paths& p = paths();
    std::lock_guard lock(p.mutex);
    return p.data.empty() ? executable_directory() : p.data;
}

void set_data_path(std::string_view path) {
    Paths& p = paths();
    std::lock_guard lock(p.mutex);
    p.data = path.empty() ? std::string() : normalize(path);
}

std::string loose_data_path() {
    Paths& p = paths();
    std::lock_guard lock(p.mutex);
    if (!p.loose.empty()) return p.loose;
    return p.data.empty() ? executable_directory() : p.data;
}

std::string configured_loose_data_path() {
    Paths& p = paths();
    std::lock_guard lock(p.mutex);
    return p.loose;
}

void set_loose_data_path(std::string_view path) {
    Paths& p = paths();
    std::lock_guard lock(p.mutex);
    p.loose = path.empty() ? std::string() : normalize(path);
}

std::string application_name() {
    Paths& p = paths();
    std::lock_guard lock(p.mutex);
    return p.name;
}

void set_application_name(std::string_view name) {
    bool changed = false;
    {
        Paths& p = paths();
        std::lock_guard lock(p.mutex);
        const std::string next = std::string(name.empty() ? kEngineFolder : name);
        changed = next != p.name;
        p.name = next;
    }
    if (changed) {
        release_role_claim();
        Preferences& own = own_prefs();  // the last name's values are not this one's
        const std::lock_guard lock(own.mutex);
        own.values.clear();
        own.loaded = false;
    }
    android::forget_persistent_directory();
}

bool valid_android_data_folder(std::string_view name) noexcept {
    const auto letter_or_digit = [](char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'); };
    if (name.empty() || name.size() > 64 || !letter_or_digit(name.front()) || name == "cache") return false;
    return std::all_of(name.begin(), name.end(), [&](char c) { return letter_or_digit(c) || c == '-' || c == '_' || c == '.'; });
}

void set_android_data_folder(std::string_view name) {
    if (name.empty() || valid_android_data_folder(name)) android::set_persistent_folder(name);
}

std::string persistent_data_path() {
#if defined(__ANDROID__)
    const std::string_view files = android::files_directory();
#else
    const std::string_view files;
#endif
    const std::string name = application_name();
    std::string path;
    return android::package_persistent_directory(files, name, path) ? path : role_folder_in(product_data_directory(name));
}
std::string temporary_cache_path() { return role_folder_in(product_cache_directory(application_name())); }
std::string shared_data_path() {
#if defined(__ANDROID__)
    if (const std::string& own = android::external_directory(); !own.empty()) {
        (void)create_directories(own);
        return own;
    }
#endif
    return persistent_data_path();
}

int target_frame_rate() noexcept { return g_target_frame_rate.load(std::memory_order_relaxed); }
void set_target_frame_rate(int hz) noexcept { g_target_frame_rate.store(hz > 0 ? std::min(hz, 100000) : -1, std::memory_order_relaxed); }
bool late_input() noexcept { return g_late_input.load(std::memory_order_relaxed); }
void set_late_input(bool enabled) noexcept { g_late_input.store(enabled, std::memory_order_relaxed); }
int vsync_count() noexcept { return g_vsync_count.load(std::memory_order_relaxed); }
FramePacing frame_pacing() noexcept { return g_frame_pacing.load(std::memory_order_relaxed); }
void set_frame_pacing(FramePacing pacing) noexcept { g_frame_pacing.store(pacing, std::memory_order_relaxed); }

#if JAGE_OS_IOS
void set_pacing_trace(std::uint32_t frames) { ios::set_pacing_trace(frames); }
std::vector<std::string> pacing_trace_lines() { return ios::pacing_trace_lines(); }
void note_unpaced_frame() noexcept { ios::trace_unpaced_frame(); }
std::vector<std::string> take_console_notes() { return ios::take_console_notes(); }
#else
void set_pacing_trace(std::uint32_t frames) { (void)frames; }
std::vector<std::string> pacing_trace_lines() { return {}; }
void note_unpaced_frame() noexcept {}
std::vector<std::string> take_console_notes() { return {}; }
#endif
void set_vsync_count(int count) noexcept { g_vsync_count.store(std::clamp(count, 0, 4), std::memory_order_relaxed); }

std::int64_t pace_frame(std::int64_t frame_start_ns, bool displayed) noexcept {
#if defined(__ANDROID__)
    if (const int vblanks = vsync_count(); displayed && vblanks > 0) return android::pace_to_display(vblanks);
#endif
#if JAGE_OS_IOS
    if (const int vblanks = vsync_count(), rate = target_frame_rate(); displayed && (vblanks > 0 || rate > 0)) return ios::pace_to_display(frame_start_ns, vblanks, rate);
#endif
    const int rate = target_frame_rate();
    if (rate <= 0 || (displayed && vsync_count() > 0)) return 0;
    const std::int64_t due = frame_start_ns + 1'000'000'000LL / rate;
    const std::int64_t now = monotonic_ns();
    if (now >= due) return 0;
    sleep_precise_ns(due - now);
    return due - now;
}

#if !JAGE_OS_MACOS && !defined(_WIN32)
std::int64_t fixed_refresh_ns(WindowId) noexcept { return 0; }
#endif

#if !JAGE_OS_MACOS && !defined(_WIN32) && !defined(__ANDROID__)
double display_refresh_hz(WindowId window) noexcept {
    const auto modes = display_resolutions(window);
    for (const auto& mode : modes) if (mode.refresh_hz > 0) return static_cast<double>(mode.refresh_hz);
    return 0;
}
#endif

std::int64_t display_period_ns(std::uint32_t window) noexcept {
#if JAGE_OS_IOS
    (void)window;
    return vsync_count() > 0 || target_frame_rate() > 0 ? ios::display_period_ns() : 0;
#elif JAGE_OS_MACOS
    return vsync_count() > 0 ? macos_display_period_ns(window) : 0;
#else
    (void)window;
    return 0;
#endif
}

int with_preferences(std::string_view product, const std::function<int()>& visit) {
    Preferences scoped;
    scoped.file = join(role_data_directory(product), "preferences.json");
    if (visiting == nullptr && product == application_name() && scoped.file == preferences_file()) return visit();  // one copy per file, so no save drops the other's keys
    auto* previous = std::exchange(visiting, &scoped);
    const int result = visit();
    visiting = previous;
    return result;
}

std::optional<std::string> preference(std::string_view key) {
    Preferences& p = prefs();
    std::lock_guard lock(p.mutex);
    load_locked(p);
    const auto it = p.values.find(key);
    if (it == p.values.end()) return std::nullopt;
    return it->second;
}

void set_preference(std::string_view key, std::string_view value) {
    Preferences& p = prefs();
    std::lock_guard lock(p.mutex);
    load_locked(p);
    p.values[std::string(key)] = std::string(value);
}

void delete_preference(std::string_view key) {
    Preferences& p = prefs();
    std::lock_guard lock(p.mutex);
    load_locked(p);
    if (key.empty()) p.values.clear();
    else if (const auto it = p.values.find(key); it != p.values.end()) p.values.erase(it);
}

bool save_preferences() {
    Preferences& p = prefs();
    std::lock_guard lock(p.mutex);
    load_locked(p);
    core::json::Object o;
    for (const auto& [key, value] : p.values) o.emplace_back(key, core::json::Value(value));
    const std::string file = preferences_file();
    (void)create_directories(parent_path(file));
    return write_text(file, core::json::write(core::json::Value(std::move(o))));
}

#if defined(__APPLE__)
}  // namespace jage::platform
#include <TargetConditionals.h>
#include <mach/mach.h>
#if TARGET_OS_IPHONE
#include <os/proc.h>
#endif
#include <sys/resource.h>
#include <sys/sysctl.h>
#include <unistd.h>
namespace jage::platform {
namespace {
std::string sysctl_text(const char* name) {
    std::size_t size = 0;
    if (sysctlbyname(name, nullptr, &size, nullptr, 0) != 0 || size == 0) return {};
    std::string out(size, '\0');
    if (sysctlbyname(name, out.data(), &size, nullptr, 0) != 0) return {};
    while (!out.empty() && out.back() == '\0') out.pop_back();
    return out;
}
}  // namespace
std::string processor_name() { return sysctl_text("machdep.cpu.brand_string"); }
std::string device_model() { return sysctl_text("hw.model"); }
std::string os_version() {
    const std::string v = sysctl_text("kern.osproductversion");
    return v.empty() ? std::string() : "macOS " + v;
}
std::int64_t process_cpu_ns() noexcept {
    rusage u{};
    if (getrusage(RUSAGE_SELF, &u) != 0) return -1;
    return (static_cast<std::int64_t>(u.ru_utime.tv_sec) + u.ru_stime.tv_sec) * 1'000'000'000 + (static_cast<std::int64_t>(u.ru_utime.tv_usec) + u.ru_stime.tv_usec) * 1000;
}
SystemCpuTimes system_cpu_times() noexcept {
    natural_t cores = 0;
    processor_info_array_t info = nullptr;
    mach_msg_type_number_t words = 0;
    const mach_port_t host = mach_host_self();
    const kern_return_t r = host_processor_info(host, PROCESSOR_CPU_LOAD_INFO, &cores, &info, &words);
    mach_port_deallocate(mach_task_self(), host);
    if (r != KERN_SUCCESS || info == nullptr) return {};
    const long hz = sysconf(_SC_CLK_TCK);
    const auto* load = reinterpret_cast<const processor_cpu_load_info_data_t*>(info);
    std::int64_t busy_ticks = 0, idle_ticks = 0;
    for (natural_t core = 0; core < cores; ++core) {
        busy_ticks += static_cast<std::int64_t>(load[core].cpu_ticks[CPU_STATE_USER]) + load[core].cpu_ticks[CPU_STATE_SYSTEM] + load[core].cpu_ticks[CPU_STATE_NICE];
        idle_ticks += load[core].cpu_ticks[CPU_STATE_IDLE];
    }
    vm_deallocate(mach_task_self(), reinterpret_cast<vm_address_t>(info), static_cast<vm_size_t>(words) * sizeof(integer_t));
    if (hz <= 0) return {};
    SystemCpuTimes t;
    t.busy_ns = busy_ticks * (1'000'000'000 / hz);
    t.total_ns = (busy_ticks + idle_ticks) * (1'000'000'000 / hz);
    t.known = true;
    return t;
}
std::uint64_t physical_memory_bytes() noexcept {
    std::uint64_t bytes = 0;
    std::size_t size = sizeof bytes;
    return sysctlbyname("hw.memsize", &bytes, &size, nullptr, 0) == 0 ? bytes : 0;
}
std::optional<std::uint64_t> free_memory_bytes() noexcept {
#if TARGET_OS_IPHONE
    return static_cast<std::uint64_t>(os_proc_available_memory());
#else
    vm_statistics64_data_t v{};
    mach_msg_type_number_t words = HOST_VM_INFO64_COUNT;
    const mach_port_t host = mach_host_self();
    const kern_return_t r = host_statistics64(host, HOST_VM_INFO64, reinterpret_cast<host_info64_t>(&v), &words);
    mach_port_deallocate(mach_task_self(), host);
    if (r != KERN_SUCCESS) return {};
    // pages read ahead count as free and as pages of files
    const std::uint64_t pages = std::uint64_t{v.free_count} - std::min(v.free_count, v.speculative_count) + v.external_page_count + v.purgeable_count;
    return pages * vm_kernel_page_size;
#endif
}
#elif defined(_WIN32)
}  // namespace jage::platform
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <intrin.h>
#include <cstring>
namespace jage::platform {
namespace {
std::string registry_text(const wchar_t* key, const wchar_t* value) {
    wchar_t buffer[256] = {};
    DWORD size = sizeof buffer;
    if (RegGetValueW(HKEY_LOCAL_MACHINE, key, value, RRF_RT_REG_SZ, nullptr, buffer, &size) != ERROR_SUCCESS) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, buffer, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return {};
    std::string out(static_cast<std::size_t>(n - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, buffer, -1, out.data(), n, nullptr, nullptr);
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}
}  // namespace
std::string processor_name() {
    std::string name = registry_text(L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", L"ProcessorNameString");
#if defined(_M_X64) || defined(__x86_64__)
    // without the registry's value: the processor's own brand string
    int regs[4] = {};
    __cpuid(regs, static_cast<int>(0x80000000u));
    if (name.empty() && static_cast<unsigned>(regs[0]) >= 0x80000004u) {
        char brand[49] = {};
        for (int i = 0; i < 3; ++i) {
            __cpuid(regs, static_cast<int>(0x80000002u + static_cast<unsigned>(i)));
            std::memcpy(brand + 16 * i, regs, 16);
        }
        name = brand;
        while (!name.empty() && name.back() == ' ') name.pop_back();
        while (!name.empty() && name.front() == ' ') name.erase(name.begin());
    }
#endif
    return name;
}
std::string device_model() { return registry_text(L"HARDWARE\\DESCRIPTION\\System\\BIOS", L"SystemProductName"); }
std::string os_version() {
    const std::string build = registry_text(L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", L"CurrentBuildNumber");
    return build.empty() ? std::string() : "Windows 10.0." + build;
}
namespace {
std::int64_t filetime_ns(const FILETIME& f) noexcept { return static_cast<std::int64_t>((static_cast<std::uint64_t>(f.dwHighDateTime) << 32) | f.dwLowDateTime) * 100; }
}  // namespace
std::int64_t process_cpu_ns() noexcept {
    FILETIME created{}, exited{}, kernel{}, user{};
    return GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user) ? filetime_ns(kernel) + filetime_ns(user) : -1;
}
SystemCpuTimes system_cpu_times() noexcept {
    FILETIME idle{}, kernel{}, user{};
    if (!GetSystemTimes(&idle, &kernel, &user)) return {};
    SystemCpuTimes t;
    t.total_ns = filetime_ns(kernel) + filetime_ns(user);  // the kernel time includes the idle time
    t.busy_ns = t.total_ns - filetime_ns(idle);
    t.known = true;
    return t;
}
core::ThermalState thermal_state() noexcept { return core::ThermalState::Unknown; }
std::uint64_t physical_memory_bytes() noexcept {
    MEMORYSTATUSEX status{};
    status.dwLength = sizeof status;
    return GlobalMemoryStatusEx(&status) ? status.ullTotalPhys : 0;
}
std::optional<std::uint64_t> free_memory_bytes() noexcept {
    MEMORYSTATUSEX status{};
    status.dwLength = sizeof status;
    if (!GlobalMemoryStatusEx(&status)) return {};
    return std::min<std::uint64_t>(status.ullAvailPhys, status.ullAvailPageFile);
}
#elif defined(__linux__)
}  // namespace jage::platform
#include <cerrno>
#include <cstdio>
#include <fcntl.h>
#include <sys/resource.h>
#include <sys/utsname.h>
#include <unistd.h>
namespace jage::platform {
namespace {
// a /proc or /sys file states a size of 0: read to its end
std::string read_to_end(const char* path) {
    std::string text;
    if (const int fd = ::open(path, O_RDONLY | O_CLOEXEC); fd >= 0) {
        char buffer[4096];
        for (ssize_t n; (n = ::read(fd, buffer, sizeof buffer)) != 0;) {
            if (n < 0) { if (errno == EINTR) continue; break; }
            text.append(buffer, static_cast<std::size_t>(n));
        }
        ::close(fd);
    }
    return text;
}
}  // namespace
std::string processor_name() {
    const std::string text = read_to_end("/proc/cpuinfo");
    for (const std::string_view key : {"model name", "Hardware", "Processor", "cpu model"})
        if (std::string v = first_line_value(text, key); !v.empty()) return v;
    // an ARM64 kernel names no model: the core's implementer and part, else the board's device tree, else the architecture
    if (const std::string implementer = first_line_value(text, "CPU implementer"), part = first_line_value(text, "CPU part"); !implementer.empty() && !part.empty())
        return "CPU implementer " + implementer + " part " + part;
    std::string board = read_to_end("/proc/device-tree/model");
    while (!board.empty() && (board.back() == '\0' || board.back() == '\n' || board.back() == ' ')) board.pop_back();
    if (!board.empty()) return board;
    struct utsname u {};
    return ::uname(&u) == 0 ? std::string(u.machine) : std::string();
}
std::string os_version() {
    utsname u{};
    return uname(&u) == 0 ? std::string(u.sysname) + " " + u.release : std::string();
}
std::int64_t process_cpu_ns() noexcept {
    rusage u{};
    if (getrusage(RUSAGE_SELF, &u) != 0) return -1;
    return (static_cast<std::int64_t>(u.ru_utime.tv_sec) + u.ru_stime.tv_sec) * 1'000'000'000 + (static_cast<std::int64_t>(u.ru_utime.tv_usec) + u.ru_stime.tv_usec) * 1000;
}
SystemCpuTimes system_cpu_times() noexcept {
    std::FILE* f = std::fopen("/proc/stat", "rb");
    if (f == nullptr) return {};
    unsigned long long v[8] = {};
    const int n = std::fscanf(f, "cpu %llu %llu %llu %llu %llu %llu %llu %llu", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7]);
    std::fclose(f);
    const long hz = sysconf(_SC_CLK_TCK);
    if (n < 4 || hz <= 0) return {};
    const auto ns = [&](unsigned long long ticks) { return static_cast<std::int64_t>(ticks) * (1'000'000'000 / hz); };
    SystemCpuTimes t;
    // user nice system idle iowait irq softirq steal: idle and iowait are not busy
    for (int i = 0; i < 8; ++i) {
        t.total_ns += ns(v[i]);
        if (i != 3 && i != 4) t.busy_ns += ns(v[i]);
    }
    t.known = true;
    return t;
}
core::ThermalState thermal_state() noexcept { return core::ThermalState::Unknown; }
std::string device_model() {
    std::string text;
    const EngineRootAccess system(EngineRoot::System, "/sys/devices/virtual/dmi/id/product_name", false);
    if (!read_text("/sys/devices/virtual/dmi/id/product_name", text)) return {};
    while (!text.empty() && (text.back() == '\n' || text.back() == ' ')) text.pop_back();
    return text;
}
std::uint64_t physical_memory_bytes() noexcept {
    const long pages = sysconf(_SC_PHYS_PAGES), size = sysconf(_SC_PAGE_SIZE);
    return pages > 0 && size > 0 ? static_cast<std::uint64_t>(pages) * static_cast<std::uint64_t>(size) : 0;
}
std::optional<std::uint64_t> free_memory_bytes() noexcept {
    std::optional<std::uint64_t> n;
    if (std::FILE* f = std::fopen("/proc/meminfo", "rb"); f != nullptr) {
        char line[128];
        unsigned long long kib = 0;
        while (!n && std::fgets(line, sizeof line, f) != nullptr) if (std::sscanf(line, "MemAvailable: %llu", &kib) == 1) n = std::uint64_t{kib} * 1024;
        std::fclose(f);
    }
    if (const auto left = cgroup_memory_left_bytes("/sys/fs/cgroup", "/proc/self/cgroup"); left && (!n || *left < *n)) n = left;
    return n;
}
#elif defined(__EMSCRIPTEN__)
}  // namespace jage::platform
#include <emscripten/heap.h>
#include <malloc.h>
#include <sys/utsname.h>
namespace jage::platform {
std::string processor_name() { return {}; }
std::string device_model() { return {}; }
std::string os_version() {
    utsname u{};
    return uname(&u) == 0 ? std::string(u.sysname) + " " + u.release : std::string();
}
// the most linear memory the module may grow to
std::uint64_t physical_memory_bytes() noexcept { return static_cast<std::uint64_t>(::emscripten_get_heap_max()); }
std::optional<std::uint64_t> free_memory_bytes() noexcept {
    const std::uint64_t most = ::emscripten_get_heap_max(), grown = ::emscripten_get_heap_size(), used = static_cast<std::uint64_t>(::mallinfo().uordblks);
    return most - std::min(most, std::min(grown, used));
}
std::int64_t process_cpu_ns() noexcept { return -1; }
SystemCpuTimes system_cpu_times() noexcept { return {}; }
core::ThermalState thermal_state() noexcept { return core::ThermalState::Unknown; }
#else
std::string processor_name() { return {}; }
std::string device_model() { return {}; }
std::string os_version() { return {}; }
std::uint64_t physical_memory_bytes() noexcept { return 0; }
std::optional<std::uint64_t> free_memory_bytes() noexcept { return {}; }
std::int64_t process_cpu_ns() noexcept { return -1; }
SystemCpuTimes system_cpu_times() noexcept { return {}; }
core::ThermalState thermal_state() noexcept { return core::ThermalState::Unknown; }
#endif

MemoryAllowance memory_allowance() noexcept {
    MemoryAllowance a;
    a.physical = physical_memory_bytes();
#if defined(__linux__)
    a.limit = cgroup_memory_limit_bytes("/sys/fs/cgroup", "/proc/self/cgroup");
#endif
    return a;
}

// The bench's machine source (core, manual 02 "Bench scenes"), installed in every host that links this file.
namespace {
core::MachineFacts machine_facts() {
    core::MachineFacts f;
    f.platform = std::string(core::build_platform());
    f.model = device_model();
    f.processor = processor_name();
    f.os = os_version();
    f.cores = hardware_threads();
    f.memory_bytes = physical_memory_bytes();
    return f;
}
core::CpuTimes machine_cpu() noexcept {
    const SystemCpuTimes s = system_cpu_times();
    const std::int64_t own = process_cpu_ns();
    core::CpuTimes t;
    t.process_ns = own;
    t.busy_ns = s.busy_ns;
    t.total_ns = s.total_ns;
    t.known = s.known && own >= 0;
    return t;
}
core::ThermalState machine_thermal() noexcept { return thermal_state(); }
std::uint64_t machine_footprint() noexcept { return resident_bytes(); }
std::uint64_t machine_footprint_peak() noexcept { return peak_resident_bytes(); }

constexpr core::MachineSource kMachineSource{&machine_facts, &machine_cpu, &machine_thermal, &machine_footprint, &machine_footprint_peak};
struct InstallMachineSource {
    InstallMachineSource() noexcept {
        core::set_machine_source(&kMachineSource);
    }
} g_install_machine_source;
}  // namespace

}  // namespace jage::platform
