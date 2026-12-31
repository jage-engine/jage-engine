// The C++ heap of the executables that link this object: blocks of kLargeBlock and more from large_blocks.hpp, all others from malloc.
#include <cstdlib>
#include <new>

#include <dlfcn.h>

#include "jage/platform/large_blocks.hpp"

// a sanitizer brings its own operators
#if !__has_feature(address_sanitizer) && !__has_feature(thread_sanitizer)
namespace {
void* plain(std::size_t n) noexcept {
    if (n >= jage::platform::kLargeBlock) if (void* p = jage::platform::take_large_block(n); p != nullptr) return p;
    return std::malloc(n == 0 ? 1 : n);
}
void* aligned(std::size_t n, std::align_val_t alignment) noexcept {
    const auto a = static_cast<std::size_t>(alignment);
    if (n >= jage::platform::kLargeBlock && a <= jage::platform::kLargeBlock) if (void* p = jage::platform::take_large_block(n); p != nullptr) return p;
    void* p = nullptr;
    return ::posix_memalign(&p, a < sizeof(void*) ? sizeof(void*) : a, n == 0 ? 1 : n) == 0 ? p : nullptr;
}
void drop(void* p) noexcept { if (p != nullptr && !jage::platform::give_large_block(p)) std::free(p); }

// The library's own operator answers for a block the system refuses, with the new handler and bad_alloc.
void* refused(std::size_t n) { return reinterpret_cast<void* (*)(std::size_t)>(::dlsym(RTLD_NEXT, "_Znwm"))(n); }
void* refused(std::size_t n, std::align_val_t a) { return reinterpret_cast<void* (*)(std::size_t, std::align_val_t)>(::dlsym(RTLD_NEXT, "_ZnwmSt11align_val_t"))(n, a); }
}  // namespace

void* operator new(std::size_t n) { void* p = plain(n); return p != nullptr ? p : refused(n); }
void* operator new[](std::size_t n) { void* p = plain(n); return p != nullptr ? p : refused(n); }
void* operator new(std::size_t n, const std::nothrow_t&) noexcept { return plain(n); }
void* operator new[](std::size_t n, const std::nothrow_t&) noexcept { return plain(n); }
void* operator new(std::size_t n, std::align_val_t a) { void* p = aligned(n, a); return p != nullptr ? p : refused(n, a); }
void* operator new[](std::size_t n, std::align_val_t a) { void* p = aligned(n, a); return p != nullptr ? p : refused(n, a); }
void* operator new(std::size_t n, std::align_val_t a, const std::nothrow_t&) noexcept { return aligned(n, a); }
void* operator new[](std::size_t n, std::align_val_t a, const std::nothrow_t&) noexcept { return aligned(n, a); }
void operator delete(void* p) noexcept { drop(p); }
void operator delete[](void* p) noexcept { drop(p); }
void operator delete(void* p, std::size_t) noexcept { drop(p); }
void operator delete[](void* p, std::size_t) noexcept { drop(p); }
void operator delete(void* p, const std::nothrow_t&) noexcept { drop(p); }
void operator delete[](void* p, const std::nothrow_t&) noexcept { drop(p); }
void operator delete(void* p, std::align_val_t) noexcept { drop(p); }
void operator delete[](void* p, std::align_val_t) noexcept { drop(p); }
void operator delete(void* p, std::size_t, std::align_val_t) noexcept { drop(p); }
void operator delete[](void* p, std::size_t, std::align_val_t) noexcept { drop(p); }
void operator delete(void* p, std::align_val_t, const std::nothrow_t&) noexcept { drop(p); }
void operator delete[](void* p, std::align_val_t, const std::nothrow_t&) noexcept { drop(p); }
#endif
