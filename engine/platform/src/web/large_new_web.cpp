// The C++ heap of the web modules that link this object: a block of kImageBlock and more starts on 16 bytes, all others come from malloc, which starts on 8.
#include <cstddef>
#include <cstdlib>
#include <new>

#include <emscripten/console.h>

namespace {
constexpr std::size_t kImageBlock = 16 * 1024;  // one chunk image, which load_baked maps in place only from 16 bytes

void* block(std::size_t n) noexcept {
    if (n < kImageBlock) return std::malloc(n == 0 ? 1 : n);
    void* p = nullptr;
    return ::posix_memalign(&p, 16, n) == 0 ? p : nullptr;
}
void* checked(void* p) noexcept {
    if (p == nullptr) {
        ::emscripten_console_error("out of memory: operator new got no block from the module's heap");
        std::abort();
    }
    return p;
}
}  // namespace

// operator delete stays the library's: free takes both kinds
void* operator new(std::size_t n) { return checked(block(n)); }
void* operator new[](std::size_t n) { return checked(block(n)); }
void* operator new(std::size_t n, const std::nothrow_t&) noexcept { return block(n); }
void* operator new[](std::size_t n, const std::nothrow_t&) noexcept { return block(n); }
