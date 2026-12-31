#pragma once

namespace jage::platform {

// What a process still owes the machine when it ends without its destructors (manual 04, "exit.hpp").
using ExitCleanup = void (*)() noexcept;
// Adds `cleanup` once; exit_now runs the cleanups in the order they were added, and each must end in bounded time.
void add_exit_cleanup(ExitCleanup cleanup) noexcept;
// Runs the cleanups, then std::_Exit(code): no destructor and no atexit handler runs. Never from a signal handler.
// The first caller ends the process with its code: a later caller waits for that, one inside a cleanup ends at once.
[[noreturn]] void exit_now(int code) noexcept;

}  // namespace jage::platform
