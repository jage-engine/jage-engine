// When the kernel created this process, on the clock of monotonic_ns: what a start is measured from (manual 26, "Startup").
#include "process_stacks.hpp"
#include "start_kinds.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"

#include <string>

#if defined(__APPLE__)
#include <sys/sysctl.h>
#include <sys/time.h>
#include <unistd.h>
#elif defined(__linux__)
#include <time.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#elif defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <werapi.h>

#include <cstdio>
#include <cstdlib>
#include <string>
#endif

namespace jage::platform {

bool detail::thread_stated(ThreadKind kind) noexcept {
    if (kind != ThreadKind::Unstated) return true;
    core::emit(core::Severity::Error, "platform", "a thread start states no ThreadKind (Work or Service) and is refused");
    return false;
}

bool detail::program_stated(ProgramClass program_class, std::string_view program) {
    if (program_class != ProgramClass::Unstated) return true;
    core::emit(core::Severity::Error, "platform", "the start of " + std::string(program) + " states no ProgramClass and is refused");
    return false;
}

namespace {

#if defined(__EMSCRIPTEN__)
// no system call tells when the page or Node started: the module's static initialisation is its start
const std::int64_t g_module_start = monotonic_ns();
#endif

// How long this process has existed in nanoseconds, -1 where the system does not tell.
std::int64_t process_age_ns() noexcept {
#if defined(__APPLE__)
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, static_cast<int>(::getpid())};
    kinfo_proc info{};
    std::size_t size = sizeof info;
    if (::sysctl(mib, 4, &info, &size, nullptr, 0) != 0 || size < sizeof info) return -1;
    const timeval& tv = info.kp_proc.p_starttime;
    return wall_ns() - (static_cast<std::int64_t>(tv.tv_sec) * 1000000000LL + static_cast<std::int64_t>(tv.tv_usec) * 1000LL);
#elif defined(__linux__)
    // /proc/self/stat field 22: the start in clock ticks after boot, 10 ms each at the usual 100 Hz
    std::FILE* f = std::fopen("/proc/self/stat", "r");
    if (f == nullptr) return -1;
    char text[1024] = {};
    const std::size_t n = std::fread(text, 1, sizeof text - 1, f);
    std::fclose(f);
    text[n] = '\0';
    const char* p = std::strrchr(text, ')');  // the command name may hold spaces and brackets
    if (p == nullptr) return -1;
    // the space before each field from 3, which follows the bracket, to 22
    for (int field = 3; field <= 22 && p != nullptr; ++field) p = std::strchr(p + 1, ' ');
    if (p == nullptr) return -1;
    const unsigned long long ticks = std::strtoull(p + 1, nullptr, 10);
    const long hz = ::sysconf(_SC_CLK_TCK);
    timespec ts{};
    if (hz <= 0 || ::clock_gettime(CLOCK_BOOTTIME, &ts) != 0) return -1;
    const std::int64_t since_boot = static_cast<std::int64_t>(ts.tv_sec) * 1000000000LL + ts.tv_nsec;
    return since_boot - static_cast<std::int64_t>(ticks) * (1000000000LL / hz);
#elif defined(_WIN32)
    FILETIME created{}, exited{}, kernel{}, user{};
    if (!::GetProcessTimes(::GetCurrentProcess(), &created, &exited, &kernel, &user)) return -1;
    ULARGE_INTEGER u{};
    u.LowPart = created.dwLowDateTime;
    u.HighPart = created.dwHighDateTime;
    return wall_ns() - (static_cast<std::int64_t>(u.QuadPart) - 116444736000000000LL) * 100;
#elif defined(__EMSCRIPTEN__)
    return monotonic_ns() - g_module_start;
#else
    return -1;
#endif
}

}  // namespace

std::int64_t process_start_ns() noexcept {
    static const std::int64_t start = [] {
        const std::int64_t now = monotonic_ns();
        const std::int64_t age = process_age_ns();
        return age >= 0 ? now - age : now;
    }();
    return start;
}

void quiet_system_error_boxes(CrashReports reports) noexcept {
#if defined(_WIN32)
    // a missing medium, a bad image or a crash ends with an error or an exit code, never with a box someone must close; children inherit it
    const UINT crash = reports == CrashReports::Off ? SEM_NOGPFAULTERRORBOX : 0u;
    ::SetErrorMode(::GetErrorMode() | SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX | crash);
    // Windows Error Reporting keeps its report and drops its dialog
    (void)::WerSetFlags(WER_FAULT_REPORTING_NO_UI);
    (void)_set_abort_behavior(0, reports == CrashReports::Off ? _WRITE_ABORT_MSG | _CALL_REPORTFAULT : _WRITE_ABORT_MSG);
#else
    (void)reports;
#endif
#if JAGE_STACK_REQUESTS
    detail::answer_stack_requests();
#endif
}

bool attach_console() noexcept {
#if defined(_WIN32)
    if (::GetConsoleWindow() != nullptr) return true;
    if (!::AttachConsole(ATTACH_PARENT_PROCESS) && !::AllocConsole()) return false;
    // a stream redirected to a file or a pipe keeps it; one with no handle writes to the console
    FILE* reopened = nullptr;
    if (_fileno(stdout) < 0) (void)freopen_s(&reopened, "CONOUT$", "w", stdout);
    if (_fileno(stderr) < 0) (void)freopen_s(&reopened, "CONOUT$", "w", stderr);
    return true;
#else
    return true;
#endif
}

void debugger_output(std::string_view line) noexcept {
#if defined(_WIN32)
    const int n = ::MultiByteToWideChar(CP_UTF8, 0, line.data(), static_cast<int>(line.size()), nullptr, 0);
    std::wstring text(static_cast<std::size_t>(n > 0 ? n : 0), L'\0');
    if (n > 0) (void)::MultiByteToWideChar(CP_UTF8, 0, line.data(), static_cast<int>(line.size()), text.data(), n);
    text += L'\n';
    ::OutputDebugStringW(text.c_str());
#else
    (void)line;
#endif
}

}  // namespace jage::platform
