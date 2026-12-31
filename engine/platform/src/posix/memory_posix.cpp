#include "jage/platform/memory.hpp"

#include <sys/mman.h>
#if defined(__ANDROID__)
#include <android/api-level.h>
#include <dlfcn.h>
#include <malloc.h>
#elif defined(__GLIBC__)
#include <malloc.h>
#endif

namespace jage::platform {

void* reserve_address_space(std::size_t bytes) noexcept {
    void* p = ::mmap(nullptr, bytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    return p == MAP_FAILED ? nullptr : p;
}

bool commit_pages(void* at, std::size_t bytes) noexcept { return ::mprotect(at, bytes, PROT_READ | PROT_WRITE) == 0; }

void release_address_space(void* base, std::size_t bytes) noexcept { (void)::munmap(base, bytes); }

void release_free_heap() noexcept {
#if defined(__ANDROID__)
    using MalloptFn = int (*)(int, int);
#if __ANDROID_API__ >= 26
    static const MalloptFn fn = &::mallopt;
#else
    static const MalloptFn fn = android_get_device_api_level() >= 26 ? reinterpret_cast<MalloptFn>(::dlsym(RTLD_DEFAULT, "mallopt")) : nullptr;
#endif
    // -104 is M_PURGE_ALL (every thread's cache, API 34), -101 M_PURGE: an allocator that knows neither answers 0
    if (fn != nullptr && fn(-104, 0) == 0) (void)fn(-101, 0);
#elif defined(__GLIBC__)
    (void)::malloc_trim(0);
#endif
}

}  // namespace jage::platform
