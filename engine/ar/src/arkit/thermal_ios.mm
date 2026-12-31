// Thermal source on iOS (manual 40, "The ARKit backend"): bridges platform::thermal_state() into jage::ar.
#include "arkit_translate.hpp"
#include "jage/platform/application.hpp"

namespace jage::ar {
namespace {

Thermal read_thermal() { return arkit::thermal_from_platform(platform::thermal_state()); }

struct Registration {
    Registration() noexcept { set_thermal_source(&read_thermal); }
    ~Registration() { set_thermal_source(nullptr); }
    Registration(const Registration&) = delete;
    Registration& operator=(const Registration&) = delete;
};
const Registration g_registration;

}  // namespace
}  // namespace jage::ar
