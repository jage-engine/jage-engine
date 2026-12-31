// The machine's thermal state on macOS: NSProcessInfo.thermalState mapped onto core::ThermalState (manual 04, "Machine source").
#import <Foundation/Foundation.h>

#include "jage/platform/application.hpp"

namespace jage::platform {

core::ThermalState thermal_state() noexcept {
    @autoreleasepool {
        switch ([[NSProcessInfo processInfo] thermalState]) {
            case NSProcessInfoThermalStateNominal: return core::ThermalState::Nominal;
            case NSProcessInfoThermalStateFair: return core::ThermalState::Light;
            case NSProcessInfoThermalStateSerious: return core::ThermalState::Severe;
            case NSProcessInfoThermalStateCritical: return core::ThermalState::Critical;
        }
    }
    return core::ThermalState::Unknown;
}

}  // namespace jage::platform
