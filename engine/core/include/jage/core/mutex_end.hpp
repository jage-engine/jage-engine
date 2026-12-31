#pragma once
// The end of a std::mutex told to the thread sanitizer: libstdc++'s destructor tells it nothing, so a mutex the next object places at the
// same stack address inherits the lock order of the old one and TSan reports a cycle no object has (manual 02, "Mutexes").
#include <mutex>
#include <type_traits>

#if defined(__has_feature)
#if __has_feature(thread_sanitizer) && defined(__GLIBCXX__)
#define JAGE_CORE_MUTEX_END_TSAN 1
#include <sanitizer/tsan_interface.h>
#endif
#endif

namespace jage::core {

template <typename... M>
inline void mutex_end([[maybe_unused]] M&... mutexes) noexcept {
    static_assert((std::is_same_v<M, std::mutex> && ...));
#if defined(JAGE_CORE_MUTEX_END_TSAN)
    (__tsan_mutex_destroy(mutexes.native_handle(), 0), ...);
#endif
}

}  // namespace jage::core
