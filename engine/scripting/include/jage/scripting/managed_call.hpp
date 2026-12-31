#pragma once

#include <type_traits>
#include <utility>

// JAGE_NO_SANITIZE_FUNCTION: UBSan's function check is off in this function; nothing on a compiler without the check.
#if defined(__clang__) && !defined(_MSC_VER)
#define JAGE_NO_SANITIZE_FUNCTION __attribute__((no_sanitize("function")))
#else
#define JAGE_NO_SANITIZE_FUNCTION
#endif

namespace jage::scripting {

// The one place that calls a function pointer game code or the .NET runtime handed the engine (manual 22, "Sanitizers").
template <typename Fn, typename... Args>
JAGE_NO_SANITIZE_FUNCTION inline auto managed_call(Fn fn, Args&&... args) -> decltype(fn(std::forward<Args>(args)...)) {
    static_assert(std::is_pointer_v<Fn> && std::is_function_v<std::remove_pointer_t<Fn>>, "managed_call takes a function pointer");
    return fn(std::forward<Args>(args)...);
}

}  // namespace jage::scripting
