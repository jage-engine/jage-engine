// The replaced global operator new of the allocation watch (jage/test/alloc.hpp), linked only into the executables that ask for it.
#include "jage/test/alloc.hpp"

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <new>
#if defined(__ANDROID__)
#include <stdlib.h>
#endif
#include <exception>
#if defined(__APPLE__)
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <unwind.h>
#elif !defined(_WIN32) && !defined(__EMSCRIPTEN__)
#include <link.h>
#include <unwind.h>
#endif
// one image holds every caller: a Windows DLL allocates through its own runtime, a wasm32 module is linked whole
#if defined(_WIN32) || defined(__EMSCRIPTEN__)
#define JAGE_ALLOC_ONE_IMAGE 1
#endif

namespace jage::test_alloc {
std::atomic<bool> watch{false};
std::atomic<std::uint64_t> count{0};
std::atomic<std::uint64_t> bytes{0};

namespace {
constinit thread_local std::uint64_t t_count = 0;
constinit thread_local std::uint64_t t_bytes = 0;
constinit thread_local std::uint64_t t_own = 0;
constinit thread_local bool t_watcher = false;  // only the thread that called start() judges who asked

#if !defined(JAGE_ALLOC_ONE_IMAGE)
enum class Image : std::uint8_t { Other, Watch, Runtime };
struct Range {
    std::uintptr_t lo = 0, hi = 0;
    Image kind = Image::Other;
};
// The code ranges of the image that holds the watch and of the C++ runtime, taken once before the first watch.
struct Images {
    Range ranges[64];
    int n = 0;
};

std::uintptr_t watch_marker() noexcept { return reinterpret_cast<std::uintptr_t>(&watch_marker); }

std::uintptr_t runtime_marker() noexcept { return reinterpret_cast<std::uintptr_t>(&std::terminate); }

// One loaded object's code ranges: kept when they hold the watch or the runtime (by its std::terminate or its name).
void add_object(Images& images, const char* name, const Range* code, int count) noexcept {
    Image kind = Image::Other;
    for (int i = 0; i < count; ++i) {
        if (watch_marker() >= code[i].lo && watch_marker() < code[i].hi) kind = Image::Watch;
        else if (kind == Image::Other && runtime_marker() >= code[i].lo && runtime_marker() < code[i].hi) kind = Image::Runtime;
    }
    if (kind == Image::Other && name != nullptr && (std::strstr(name, "libstdc++") != nullptr || std::strstr(name, "libc++") != nullptr)) kind = Image::Runtime;
    if (kind == Image::Other) return;
    for (int i = 0; i < count && images.n < 64; ++i) images.ranges[images.n++] = Range{code[i].lo, code[i].hi, kind};
}

#if defined(__APPLE__)
Images load_images() noexcept {
    Images images;
    for (std::uint32_t i = 0; i < _dyld_image_count(); ++i) {
        const auto* header = reinterpret_cast<const mach_header_64*>(_dyld_get_image_header(i));
        if (header == nullptr || header->magic != MH_MAGIC_64) continue;
        const std::uintptr_t slide = static_cast<std::uintptr_t>(_dyld_get_image_vmaddr_slide(i));
        Range code[8];
        int count = 0;
        const auto* at = reinterpret_cast<const std::uint8_t*>(header + 1);
        for (std::uint32_t c = 0; c < header->ncmds && count < 8; ++c) {
            const auto* command = reinterpret_cast<const load_command*>(at);
            if (command->cmd == LC_SEGMENT_64) {
                const auto* segment = reinterpret_cast<const segment_command_64*>(at);
                if ((segment->initprot & VM_PROT_EXECUTE) != 0) code[count++] = Range{static_cast<std::uintptr_t>(segment->vmaddr) + slide, static_cast<std::uintptr_t>(segment->vmaddr + segment->vmsize) + slide, Image::Other};
            }
            at += command->cmdsize;
        }
        add_object(images, _dyld_get_image_name(i), code, count);
    }
    return images;
}
#else
int add_loaded(dl_phdr_info* info, std::size_t, void* arg) {
    Range code[8];
    int count = 0;
    for (int k = 0; k < info->dlpi_phnum && count < 8; ++k) {
        const ElfW(Phdr)& ph = info->dlpi_phdr[k];
        if (ph.p_type == PT_LOAD && (ph.p_flags & PF_X) != 0) code[count++] = Range{static_cast<std::uintptr_t>(info->dlpi_addr + ph.p_vaddr), static_cast<std::uintptr_t>(info->dlpi_addr + ph.p_vaddr + ph.p_memsz), Image::Other};
    }
    add_object(*static_cast<Images*>(arg), info->dlpi_name, code, count);
    return 0;
}

Images load_images() noexcept {
    Images images;
    dl_iterate_phdr(&add_loaded, &images);
    return images;
}
#endif

const Images& images() noexcept {
    static const Images loaded = load_images();
    return loaded;
}
#endif
}  // namespace

void start() noexcept {
    count.store(0, std::memory_order_relaxed);
    bytes.store(0, std::memory_order_relaxed);
    t_count = 0;
    t_bytes = 0;
    t_own = 0;
#if !defined(JAGE_ALLOC_ONE_IMAGE)
    (void)images();
#endif
    t_watcher = true;
    watch.store(true, std::memory_order_seq_cst);
}

Allocations stop() noexcept {
    watch.store(false, std::memory_order_seq_cst);
    t_watcher = false;
    return Allocations{count.load(std::memory_order_relaxed), bytes.load(std::memory_order_relaxed), t_count, t_bytes, t_own};
}
}  // namespace jage::test_alloc

#if defined(__linux__) && defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define JAGE_TEST_NO_ALLOC_HOOK 1
#endif
#endif

#if !defined(JAGE_TEST_NO_ALLOC_HOOK)
namespace {
#if defined(JAGE_ALLOC_ONE_IMAGE)
bool own_code(const void*) noexcept { return true; }
#define JAGE_ALLOC_CALLER nullptr
#define JAGE_ALLOC_ENTRY
#else
using jage::test_alloc::Image;
constinit thread_local bool t_judging = false;

Image image_of(std::uintptr_t at) noexcept {
    const jage::test_alloc::Images& all = jage::test_alloc::images();
    for (int i = 0; i < all.n; ++i) if (at >= all.ranges[i].lo && at < all.ranges[i].hi) return all.ranges[i].kind;
    return Image::Other;
}

struct Walk {
    std::uintptr_t caller = 0;
    bool past = false, own = true;
};

_Unwind_Reason_Code step(_Unwind_Context* context, void* arg) {
    Walk& w = *static_cast<Walk*>(arg);
    const std::uintptr_t ip = _Unwind_GetIP(context);
    if (!w.past) {
        w.past = ip == w.caller;
        return _URC_NO_REASON;
    }
    const Image image = image_of(ip);
    if (image == Image::Runtime) return _URC_NO_REASON;
    w.own = image == Image::Watch;
    return _URC_END_OF_STACK;
}

// Own: the code that asked lies in the image of the watch, past the C++ runtime's frames; an image loaded after the first watch is not.
bool own_code(const void* caller) noexcept {
    if (t_judging) return false;
    t_judging = true;
    const Image image = image_of(reinterpret_cast<std::uintptr_t>(caller));
    bool own = image == Image::Watch;
    if (image == Image::Runtime) {
        Walk w;
        w.caller = reinterpret_cast<std::uintptr_t>(caller);
        _Unwind_Backtrace(&step, &w);
        own = w.own;
    }
    t_judging = false;
    return own;
}
#define JAGE_ALLOC_CALLER __builtin_return_address(0)
#define JAGE_ALLOC_ENTRY __attribute__((noinline))
#endif

void note(std::size_t n, const void* caller) noexcept {
    if (!jage::test_alloc::watch.load(std::memory_order_relaxed)) return;
    jage::test_alloc::count.fetch_add(1, std::memory_order_relaxed);
    jage::test_alloc::bytes.fetch_add(n, std::memory_order_relaxed);
    ++jage::test_alloc::t_count;
    jage::test_alloc::t_bytes += n;
    if (jage::test_alloc::t_watcher && own_code(caller)) ++jage::test_alloc::t_own;
}
void* plain(std::size_t n, const void* caller) noexcept {
    note(n, caller);
    return std::malloc(n == 0 ? 1 : n);
}
void* aligned(std::size_t n, std::align_val_t al, const void* caller) noexcept {
    note(n, caller);
    const std::size_t a = static_cast<std::size_t>(al);
    const std::size_t size = (n == 0 ? a : (n + a - 1) / a * a);  // aligned_alloc takes a multiple of the alignment
#if defined(_WIN32)
    return _aligned_malloc(size, a);
#elif defined(__ANDROID__)
    const std::size_t align = a < sizeof(void*) ? sizeof(void*) : a;
    void* p = nullptr;
    return ::posix_memalign(&p, align, size) == 0 ? p : nullptr;
#else
    return std::aligned_alloc(a, size);
#endif
}
void free_aligned(void* p) noexcept {
#if defined(_WIN32)
    _aligned_free(p);
#else
    std::free(p);
#endif
}
void* checked(void* p) noexcept {
    if (p == nullptr) std::abort();
    return p;
}
}  // namespace

JAGE_ALLOC_ENTRY void* operator new(std::size_t n) { return checked(plain(n, JAGE_ALLOC_CALLER)); }
JAGE_ALLOC_ENTRY void* operator new[](std::size_t n) { return checked(plain(n, JAGE_ALLOC_CALLER)); }
JAGE_ALLOC_ENTRY void* operator new(std::size_t n, const std::nothrow_t&) noexcept { return plain(n, JAGE_ALLOC_CALLER); }
JAGE_ALLOC_ENTRY void* operator new[](std::size_t n, const std::nothrow_t&) noexcept { return plain(n, JAGE_ALLOC_CALLER); }
JAGE_ALLOC_ENTRY void* operator new(std::size_t n, std::align_val_t al) { return checked(aligned(n, al, JAGE_ALLOC_CALLER)); }
JAGE_ALLOC_ENTRY void* operator new[](std::size_t n, std::align_val_t al) { return checked(aligned(n, al, JAGE_ALLOC_CALLER)); }
JAGE_ALLOC_ENTRY void* operator new(std::size_t n, std::align_val_t al, const std::nothrow_t&) noexcept { return aligned(n, al, JAGE_ALLOC_CALLER); }
JAGE_ALLOC_ENTRY void* operator new[](std::size_t n, std::align_val_t al, const std::nothrow_t&) noexcept { return aligned(n, al, JAGE_ALLOC_CALLER); }
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }
void operator delete(void* p, const std::nothrow_t&) noexcept { std::free(p); }
void operator delete[](void* p, const std::nothrow_t&) noexcept { std::free(p); }
void operator delete(void* p, std::align_val_t) noexcept { free_aligned(p); }
void operator delete[](void* p, std::align_val_t) noexcept { free_aligned(p); }
void operator delete(void* p, std::size_t, std::align_val_t) noexcept { free_aligned(p); }
void operator delete[](void* p, std::size_t, std::align_val_t) noexcept { free_aligned(p); }
void operator delete(void* p, std::align_val_t, const std::nothrow_t&) noexcept { free_aligned(p); }
void operator delete[](void* p, std::align_val_t, const std::nothrow_t&) noexcept { free_aligned(p); }
bool jage::test_alloc::counts() noexcept { return true; }
const char* jage::test_alloc::not_counted() noexcept { return ""; }
#else
bool jage::test_alloc::counts() noexcept { return false; }
const char* jage::test_alloc::not_counted() noexcept { return "not counted: the thread sanitizer's runtime defines operator new itself"; }
#endif
