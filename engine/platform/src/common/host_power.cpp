// Host handles as a command line names them, and the machine's power source (manual 04, "Hosted windows", "Power source").
#include <charconv>
#include <cstdint>
#include <string_view>

#include "jage/core/diagnostics.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/backend.hpp"
#include "jage/platform/window.hpp"

#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif
#if defined(__APPLE__) && TARGET_OS_OSX
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/ps/IOPSKeys.h>
#include <IOKit/ps/IOPowerSources.h>
#elif defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__linux__) && !defined(__ANDROID__)
#include <cstdio>
#include <string>

#include "../posix/interrupted.hpp"
#endif

namespace jage::platform {

bool parse_host_handle(std::string_view text, void*& out) noexcept {
    out = nullptr;
    int base = 10;
    if (text.size() > 2 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) { text.remove_prefix(2); base = 16; }
    std::uint64_t value = 0;
    const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), value, base);
    if (text.empty() || ec != std::errc() || end != text.data() + text.size() || value == 0) return false;
    if constexpr (sizeof(void*) < sizeof(std::uint64_t)) {
        if (value > static_cast<std::uint64_t>(UINTPTR_MAX)) return false;
    }
    out = reinterpret_cast<void*>(static_cast<std::uintptr_t>(value));
    return true;
}

bool hosted_windows_supported() noexcept {
#if (defined(__APPLE__) && TARGET_OS_OSX) || defined(_WIN32)
    return true;
#else
    return false;
#endif
}

bool display_paces(WindowId id) {
    WindowState state;
    return id != 0 && window_state(id, state) && !state.occluded;
}

bool backend::host_refused(const WindowDesc& desc) {
    if (desc.host == nullptr || hosted_windows_supported()) return false;
    core::emit(core::Severity::Error, "platform", "a window on a host view is made on macOS and Windows only: this platform opens none");
    return true;
}

PowerSource power_source() noexcept {
#if defined(__APPLE__) && TARGET_OS_OSX
    CFTypeRef info = IOPSCopyPowerSourcesInfo();
    if (info == nullptr) return PowerSource::Unknown;
    PowerSource out = PowerSource::Unknown;
    if (CFStringRef type = IOPSGetProvidingPowerSourceType(info); type != nullptr) {
        if (CFStringCompare(type, CFSTR(kIOPMBatteryPowerKey), 0) == kCFCompareEqualTo) out = PowerSource::Battery;
        else if (CFStringCompare(type, CFSTR(kIOPMACPowerKey), 0) == kCFCompareEqualTo) out = PowerSource::Mains;
    }
    CFRelease(info);
    return out;
#elif defined(_WIN32)
    SYSTEM_POWER_STATUS status{};
    if (::GetSystemPowerStatus(&status) == 0) return PowerSource::Unknown;
    return status.ACLineStatus == 1 ? PowerSource::Mains : status.ACLineStatus == 0 ? PowerSource::Battery : PowerSource::Unknown;
#elif defined(__linux__) && !defined(__ANDROID__)
    DIR* dir = detail::open_directory("/sys/class/power_supply");
    if (dir == nullptr) return PowerSource::Unknown;
    PowerSource out = PowerSource::Unknown;
    while (const dirent* e = detail::next_entry(dir)) {
        if (e->d_name[0] == '.') continue;
        const std::string base = std::string("/sys/class/power_supply/") + e->d_name;
        char type[32] = {}, online[8] = {};
        if (FILE* f = std::fopen((base + "/type").c_str(), "r")) { (void)std::fgets(type, sizeof type, f); std::fclose(f); }
        if (std::string_view(type).substr(0, 5) != "Mains") continue;
        if (FILE* f = std::fopen((base + "/online").c_str(), "r")) { (void)std::fgets(online, sizeof online, f); std::fclose(f); }
        if (online[0] == '1') { out = PowerSource::Mains; break; }
        if (online[0] == '0') out = PowerSource::Battery;
    }
    ::closedir(dir);
    return out;
#else
    return PowerSource::Unknown;
#endif
}

}  // namespace jage::platform
