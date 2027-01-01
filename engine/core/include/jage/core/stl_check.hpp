#pragma once
// Included ahead of every C++ source by cmake/JageHardening.cmake where the library prints no failed check itself (manual 01, "Standard library checks").
// C++14 only: a third-party target keeps its own language standard, and cl refuses newer syntax there.
#include <version>

#if defined(_MSC_VER)
#include <stdio.h>
#include <stdlib.h>

namespace jage{ namespace core {
// Told first when set: the ending is a fast fail, which no handler of the process sees (crash_win32.cpp).
__declspec(selectany) void (*stl_check_told)(const char* message) = nullptr;
// The library's own ending, with the message ahead of it.
[[noreturn]] __declspec(noinline) inline void stl_check_failed(const char* message) noexcept {
    if (stl_check_told != nullptr) stl_check_told(message);
    (void)::fputs("C++ standard library check failed: ", stderr);
    (void)::fputs(message, stderr);
    (void)::fputs("\n", stderr);
    (void)::fflush(stderr);
    ::_invoke_watson(nullptr, nullptr, nullptr, 0, 0);
}
}}  // namespace jage::core
#define _MSVC_STL_DOOM_FUNCTION(message) ::jage::core::stl_check_failed(message)

#elif defined(__ANDROID__) && defined(_LIBCPP_VERSION) && _LIBCPP_VERSION < 220000
#include <__assertion_handler>
#include <android/set_abort_message.h>
#include <stdlib.h>

namespace jage{ namespace core {
// The system writes the message into logcat and the tombstone.
[[noreturn, gnu::noinline, gnu::cold]] inline void stl_check_failed(const char* message) noexcept {
    ::android_set_abort_message(message);
    ::abort();
}
}}  // namespace jage::core
// libc++ before 22 only traps in the shipped modes; its handler is a macro read where a check fails
#undef _LIBCPP_ASSERTION_HANDLER
#define _LIBCPP_ASSERTION_HANDLER(message) ::jage::core::stl_check_failed(message)

#elif defined(__EMSCRIPTEN__) && defined(_LIBCPP_VERSION)
#include <__assertion_handler>
#include <emscripten/console.h>
#include <stdlib.h>

namespace jage{ namespace core {
// The console takes the message on the thread that failed, before the module ends.
[[noreturn, gnu::noinline, gnu::cold]] inline void stl_check_failed(const char* message) noexcept {
    ::emscripten_console_error(message);
    ::abort();
}
}}  // namespace jage::core
// the shipped modes of this libc++ only trap, and its own verbose ending drops the message in a release build
#undef _LIBCPP_ASSERTION_HANDLER
#define _LIBCPP_ASSERTION_HANDLER(message) ::jage::core::stl_check_failed(message)

#elif defined(_LIBCPP_VERSION)
#include <__assertion_handler>
// without an assertion semantic the shipped modes only trap (Xcode 26); the library's verbose ending writes the message, then aborts
#undef _LIBCPP_ASSERTION_HANDLER
#define _LIBCPP_ASSERTION_HANDLER(message) _LIBCPP_VERBOSE_ABORT("%s", message)
#endif
