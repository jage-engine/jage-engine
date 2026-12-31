#pragma once
#include <memory>
#include <string>
#include <string_view>

#include "jage/platform/haptics.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// The seam between the consumer and a device's haptics (manual 04, "Device haptics"); a port registers its own.
namespace jage::platform::haptics {

// Every call comes from the consumer's thread under the interface's lock; play() hands the effect on and returns.
class SystemBackend {
public:
    virtual ~SystemBackend() = default;
    [[nodiscard]] virtual std::string_view name() const noexcept = 0;  // "android", "ios", ...
    // available: the device has haptics this build drives; off: the system's touch-feedback setting is off; reason: why not, one line
    virtual void state(bool& available, bool& off, std::string& reason) = 0;
    virtual void play(const Play& p) = 0;
};

using SystemBackendFactory = std::unique_ptr<SystemBackend> (*)();
// A port's backend in place of the build's own; called from its external registration, before the first use.
void register_system_backend(SystemBackendFactory factory) noexcept;

}  // namespace jage::platform::haptics

JAGE_FP_STRICT_END
