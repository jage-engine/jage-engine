// The engine calls code no compiler of the build made, the .NET runtime's stubs and compiled methods, through managed_call (manual 22, "Sanitizers").
#include <sys/mman.h>
#include <unistd.h>

#include <cstddef>
#include <cstdint>
#include <cstring>

#if defined(__APPLE__)
#include <libkern/OSCacheControl.h>
#include <pthread.h>
#endif

#include "jage/scripting/managed_call.hpp"
#include "jage/test/test.hpp"

// A stub can be the first bytes of its mapping with nothing mapped before it: the call reads no byte before its target.
JAGE_TEST(foreign_code, managed_call_reads_nothing_before_code_at_the_start_of_a_mapping) {
    const long page_size = sysconf(_SC_PAGESIZE);
    JAGE_CHECK(page_size > 0);
    if (page_size <= 0) return;
    const std::size_t page = static_cast<std::size_t>(page_size);
#if defined(__x86_64__)
    const unsigned char returns_42[] = {0xB8, 0x2A, 0x00, 0x00, 0x00, 0xC3};  // mov eax, 42; ret
#else
    const unsigned char returns_42[] = {0x40, 0x05, 0x80, 0x52, 0xC0, 0x03, 0x5F, 0xD6};  // mov w0, #42; ret
#endif
#if defined(__APPLE__)
    void* const map = mmap(nullptr, 2 * page, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
#else
    void* const map = mmap(nullptr, 2 * page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
#endif
    JAGE_CHECK(map != MAP_FAILED);
    if (map == MAP_FAILED) return;
    unsigned char* const code = static_cast<unsigned char*>(map) + page;
#if defined(__APPLE__)
    pthread_jit_write_protect_np(0);
    std::memcpy(code, returns_42, sizeof returns_42);
    pthread_jit_write_protect_np(1);
    sys_icache_invalidate(code, sizeof returns_42);
    const bool executable = true;
#else
    std::memcpy(code, returns_42, sizeof returns_42);
    const bool executable = mprotect(code, page, PROT_READ | PROT_EXEC) == 0;
    __builtin___clear_cache(reinterpret_cast<char*>(code), reinterpret_cast<char*>(code) + sizeof returns_42);
#endif
    const bool guarded = munmap(map, page) == 0;  // nothing is mapped before the code
    JAGE_CHECK(executable && guarded);
    if (executable && guarded) {
        using Fn = std::int32_t (*)();
        Fn volatile fn = reinterpret_cast<Fn>(code);
        JAGE_CHECK(jage::scripting::managed_call(fn) == 42);
    }
    JAGE_CHECK(munmap(code, page) == 0);
    if (!guarded) (void)munmap(map, page);
}
