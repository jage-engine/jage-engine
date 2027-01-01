#include "pretended_debugger.hpp"

#include <atomic>
#include <cstdio>

#include "jage/scripting/host.hpp"
#include "jage/scripting/scripting.hpp"

namespace {
std::atomic<bool> g_attached{false};
}

void jage::test::pretend_debugger(bool attached) {
    std::printf("    a test program pretends a debugger: %s\n", attached ? "attached" : "detached");  // build.player_link looks for this text
    g_attached.store(attached, std::memory_order_release);
}

bool jage::scripting::debugger_attached() {
    return g_attached.load(std::memory_order_acquire) || (managed_attached() && managed_control(JAGE_CONTROL_DEBUGGER) == 1);
}
