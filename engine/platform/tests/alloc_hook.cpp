#include "alloc_hook.hpp"

#include <cstdlib>
#include <new>

#include "java_fake.hpp"

namespace jage::platform::alloc_hook {
std::atomic<bool> watch{false};
std::atomic<std::uint64_t> count{0};
constinit thread_local bool thread_watch = false;
constinit thread_local std::uint64_t thread_count = 0;
}  // namespace jage::platform::alloc_hook

// The Linux thread sanitizer's runtime defines these operators too: that build leaves the allocation counts out.
#if defined(__linux__) && defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define JAGE_PLATFORM_TESTS_NO_ALLOC_HOOK 1
#endif
#endif
#if !defined(JAGE_PLATFORM_TESTS_NO_ALLOC_HOOK)
namespace {
void counted() noexcept {
    if (jage::platform::alloc_hook::thread_watch) ++jage::platform::alloc_hook::thread_count;
    if (jage::platform::alloc_hook::watch.load(std::memory_order_relaxed) && jage::platform::java::fake::g_inside == 0)
        jage::platform::alloc_hook::count.fetch_add(1, std::memory_order_relaxed);
}
}  // namespace
void* operator new(std::size_t size) {
    counted();
    if (void* p = std::malloc(size != 0 ? size : 1)) return p;
    std::abort();
}
void* operator new(std::size_t size, const std::nothrow_t&) noexcept {
    counted();
    return std::malloc(size != 0 ? size : 1);
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete(void* p, const std::nothrow_t&) noexcept { std::free(p); }
#endif

bool jage::platform::alloc_hook::counts() noexcept {
#if defined(JAGE_PLATFORM_TESTS_NO_ALLOC_HOOK)
    return false;
#else
    return true;
#endif
}
