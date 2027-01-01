#pragma once
// A test program that links pretended_debugger.cpp answers scripting::debugger_attached() itself: its object comes before the engine's library, whose
// file with that one function then stays out. No program of the engine or of a game links it (build.player_link).
namespace jage::test {
void pretend_debugger(bool attached);
struct PretendedDebugger {
    PretendedDebugger() { pretend_debugger(true); }
    ~PretendedDebugger() { pretend_debugger(false); }
    PretendedDebugger(const PretendedDebugger&) = delete;
    PretendedDebugger& operator=(const PretendedDebugger&) = delete;
};
}  // namespace jage::test
