#include "jage/platform/thread.hpp"

// External platforms that replace the OS sources: the hardware threads, no mask and no quota read.
namespace jage::platform {

CpuAllowance cpu_allowance() noexcept {
    CpuAllowance a;
    a.hardware = hardware_threads();
    return a;
}

}  // namespace jage::platform
