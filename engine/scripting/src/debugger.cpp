// In a file of its own, so that a test program links another answer and no engine holds a switch for one (manual 22, "Debug code: engine reference").
#include "jage/scripting/host.hpp"
#include "jage/scripting/scripting.hpp"

namespace jage::scripting {
bool debugger_attached() { return managed_attached() && managed_control(JAGE_CONTROL_DEBUGGER) == 1; }
}  // namespace jage::scripting
