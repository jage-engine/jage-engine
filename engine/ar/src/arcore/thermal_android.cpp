// The thermal source on Android (manual 40, "CPU image, light estimate, thermal status"): AThermal of the NDK, installed at static initialisation.
#include <android/api-level.h>
#include <android/thermal.h>
#include <dlfcn.h>

#include <cmath>
#include <limits>
#include <mutex>

#include "arcore_translate.hpp"
#include "jage/platform/time.hpp"

namespace jage::ar {
namespace {

static_assert(ATHERMAL_STATUS_ERROR == arcore::kThermalError && ATHERMAL_STATUS_NONE == static_cast<int>(ThermalStatus::None));
static_assert(ATHERMAL_STATUS_LIGHT == static_cast<int>(ThermalStatus::Light) && ATHERMAL_STATUS_MODERATE == static_cast<int>(ThermalStatus::Moderate));
static_assert(ATHERMAL_STATUS_SEVERE == static_cast<int>(ThermalStatus::Severe) && ATHERMAL_STATUS_CRITICAL == static_cast<int>(ThermalStatus::Critical));
static_assert(ATHERMAL_STATUS_EMERGENCY == static_cast<int>(ThermalStatus::Emergency) && ATHERMAL_STATUS_SHUTDOWN == static_cast<int>(ThermalStatus::Shutdown));

constexpr std::int64_t kHeadroomPeriodNs = 1000000000;  // "no benefit to calling this function more frequently than about once per second"
using AcquireFn = AThermalManager* (*)();
using ReleaseFn = void (*)(AThermalManager*);
using StatusFn = AThermalStatus (*)(AThermalManager*);
using HeadroomFn = float (*)(AThermalManager*, int);

struct Reader {
    std::mutex mutex;
    bool opened = false;
    AThermalManager* manager = nullptr;
    AcquireFn acquire = nullptr;
    ReleaseFn release = nullptr;
    StatusFn status = nullptr;
    HeadroomFn headroom = nullptr;  // API 31, looked up at run time
    std::int64_t last_ns = 0;
    bool asked = false;
    float last = std::numeric_limits<float>::quiet_NaN();
};
Reader g_reader;

Thermal read_thermal() {
    Reader& r = g_reader;
    const std::lock_guard<std::mutex> lock(r.mutex);
    if (!r.opened) {
        r.opened = true;
        const int api = android_get_device_api_level();
        if (api >= 30) {
            r.acquire = reinterpret_cast<AcquireFn>(::dlsym(RTLD_DEFAULT, "AThermal_acquireManager"));
            r.release = reinterpret_cast<ReleaseFn>(::dlsym(RTLD_DEFAULT, "AThermal_releaseManager"));
            r.status = reinterpret_cast<StatusFn>(::dlsym(RTLD_DEFAULT, "AThermal_getCurrentThermalStatus"));
            if (r.acquire != nullptr && r.release != nullptr && r.status != nullptr) r.manager = r.acquire();
        }
        if (r.manager != nullptr && api >= 31) r.headroom = reinterpret_cast<HeadroomFn>(::dlsym(RTLD_DEFAULT, "AThermal_getThermalHeadroom"));
    }
    Thermal t;
    if (r.manager == nullptr || r.status == nullptr) {
        t.headroom = std::numeric_limits<float>::quiet_NaN();
        return t;
    }
    t.status = arcore::thermal_from(static_cast<std::int32_t>(r.status(r.manager)));
    const std::int64_t now = platform::monotonic_ns();
    if (r.headroom != nullptr && (!r.asked || now - r.last_ns >= kHeadroomPeriodNs)) {
        r.asked = true;
        r.last_ns = now;
        const float h = r.headroom(r.manager, 0);
        if (!std::isnan(h)) r.last = h;
    }
    t.headroom = r.last;
    return t;
}

// The manager is acquired at the first read and released with the library (developer.android.com/ndk/reference/group/thermal).
struct Registration {
    Registration() noexcept { set_thermal_source(&read_thermal); }
    ~Registration() {
        set_thermal_source(nullptr);
        const std::lock_guard<std::mutex> lock(g_reader.mutex);
        if (g_reader.manager != nullptr && g_reader.release != nullptr) g_reader.release(g_reader.manager);
        g_reader.manager = nullptr;
    }
    Registration(const Registration&) = delete;
    Registration& operator=(const Registration&) = delete;
};
const Registration g_registration;

}  // namespace
}  // namespace jage::ar
