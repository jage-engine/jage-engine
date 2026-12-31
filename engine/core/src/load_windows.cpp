#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <pdh.h>

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <string>
#include <thread>

#include "jage/core/detmath.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/timing.hpp"

namespace jage::core {
namespace {

using Clock = std::chrono::steady_clock;

constexpr double kAverageSeconds = 60.0;     // the time constant of the 1-minute load of macOS and Linux
constexpr auto kIdleEnd = std::chrono::seconds(120);  // the sampler ends when nobody asked for that long

struct Sampler {
    std::mutex mutex;
    std::condition_variable sampled;
    bool running = false;
    bool counter_failed = false;  // the queue length could not be read: no figure
    bool warned = false;
    double average = -1.0;
    double now = -1.0;
    Clock::time_point asked;
};

// Never destroyed: the sampler thread may still run while the process ends.
Sampler& sampler() {
    static Sampler* s = new Sampler;
    return *s;
}

std::uint64_t ticks(const FILETIME& f) { return (static_cast<std::uint64_t>(f.dwHighDateTime) << 32) | f.dwLowDateTime; }

const char g_module_anchor = 0;

// Without the ready queue the figure would be the busy cpus alone, never above the cpus: no figure instead.
void no_figure(Sampler& s, const char* call, PDH_STATUS status) {
    s.counter_failed = true;
    s.now = s.average = -1.0;
    s.sampled.notify_all();
    if (s.warned) return;
    s.warned = true;
    char text[160];
    std::snprintf(text, sizeof text, "machine load: %s failed (PDH status 0x%08lx), so Windows reports no load figure", call, static_cast<unsigned long>(status));
    emit(Severity::Warning, "core", text);
}

// Runnable threads: the cpus busy over the interval (GetSystemTimes) plus the threads ready to run and waiting for one.
DWORD WINAPI sample_loop(void* module) {
    Sampler& s = sampler();
    PDH_HQUERY query = nullptr;
    PDH_HCOUNTER queue = nullptr;
    PDH_STATUS opened = PdhOpenQueryW(nullptr, 0, &query);
    const char* failed_call = "PdhOpenQueryW";
    if (opened == ERROR_SUCCESS) {
        opened = PdhAddEnglishCounterW(query, L"\\System\\Processor Queue Length", 0, &queue);
        failed_call = "PdhAddEnglishCounterW";
    }
    if (opened == ERROR_SUCCESS) {
        opened = PdhCollectQueryData(query);
        failed_call = "PdhCollectQueryData";
    }
    if (opened != ERROR_SUCCESS) {
        {
            std::lock_guard lock(s.mutex);
            no_figure(s, failed_call, opened);
            s.running = false;
        }
        if (query != nullptr) (void)PdhCloseQuery(query);
        if (module != nullptr) FreeLibraryAndExitThread(static_cast<HMODULE>(module), 0);
        return 0;
    }
    const unsigned hw = std::thread::hardware_concurrency();
    const double cpus = hw > 0 ? static_cast<double>(hw) : 1.0;
    FILETIME idle0{}, kernel0{}, user0{};
    (void)GetSystemTimes(&idle0, &kernel0, &user0);
    Clock::time_point last = Clock::now();
    bool first = true;
    for (;;) {
        Sleep(first ? 250 : 1000);
        first = false;
        FILETIME idle1{}, kernel1{}, user1{};
        (void)GetSystemTimes(&idle1, &kernel1, &user1);
        const double total = static_cast<double>((ticks(kernel1) - ticks(kernel0)) + (ticks(user1) - ticks(user0)));
        const double idle = static_cast<double>(ticks(idle1) - ticks(idle0));
        const double busy = total > 0.0 ? (total - idle) / total * cpus : 0.0;
        idle0 = idle1;
        kernel0 = kernel1;
        user0 = user1;
        PDH_FMT_COUNTERVALUE value{};
        PDH_STATUS read = PdhCollectQueryData(query);
        if (read == ERROR_SUCCESS) read = PdhGetFormattedCounterValue(queue, PDH_FMT_DOUBLE, nullptr, &value);
        if (read == ERROR_SUCCESS) read = static_cast<PDH_STATUS>(value.CStatus);
        const Clock::time_point at = Clock::now();
        const double dt = std::chrono::duration<double>(at - last).count();
        last = at;
        std::lock_guard lock(s.mutex);
        if (read != ERROR_SUCCESS) {
            no_figure(s, "reading \\System\\Processor Queue Length", read);
        } else {
            s.counter_failed = false;
            s.now = busy + value.doubleValue;
            s.average = s.average < 0.0 ? s.now : s.now + (s.average - s.now) * detmath::exp(-dt / kAverageSeconds);
            s.sampled.notify_all();
        }
        if (at - s.asked > kIdleEnd) {
            s.running = false;
            s.average = s.now = -1.0;
            break;
        }
    }
    (void)PdhCloseQuery(query);
    if (module != nullptr) FreeLibraryAndExitThread(static_cast<HMODULE>(module), 0);
    return 0;
}

// The figure after the sampler's first sample; an ask starts the sampler, and a waiting one waits for that sample.
double ask(bool average, bool wait) noexcept {
    Sampler& s = sampler();
    std::unique_lock lock(s.mutex);
    s.asked = Clock::now();
    if (!s.running) {
        // the sampler holds its module, so a library that links core is not unloaded under it
        HMODULE module = nullptr;
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCWSTR>(&g_module_anchor), &module) == 0) module = nullptr;
        HANDLE thread = CreateThread(nullptr, 0, &sample_loop, module, 0, nullptr);
        if (thread == nullptr) {
            if (module != nullptr) (void)FreeLibrary(module);
            return -1.0;
        }
        CloseHandle(thread);
        s.running = true;
        s.counter_failed = false;
    }
    if (!wait) return average ? s.average : s.now;
    // the counter library's first open in a boot took over 2 s on a Ryzen 5 7430U
    (void)s.sampled.wait_for(lock, std::chrono::seconds(10), [&] { return s.now >= 0.0 || s.counter_failed; });
    return average ? s.average : s.now;
}

}  // namespace

double load_average_1min() noexcept { return ask(true, true); }
double load_now() noexcept { return ask(false, true); }
double load_average_1min_at_hand() noexcept { return ask(true, false); }

}  // namespace jage::core
