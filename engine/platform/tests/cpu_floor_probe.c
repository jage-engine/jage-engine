// platform.cpu_floor: this CPU meets the x86-64-v3 floor; the start check ran once, the image's first entry (the sanitizer runtime's goes first).
#include <stdio.h>

#include "cpu_floor.h"

#if defined(_WIN32)
#include <windows.h>
extern const IMAGE_TLS_DIRECTORY _tls_used;
extern void (*const jage_cpu_floor_entry)(void*, unsigned long, void*);
#else
extern void (*__preinit_array_start[])(int, char**, char**);
extern void (*__preinit_array_end[])(int, char**, char**);
extern void (*jage_cpu_floor_entry)(int, char**, char**);
#endif

int main(void) {
    const unsigned lack = jage_cpu_floor_missing();
    printf("x86-64-v3 features this CPU lacks (bit mask): 0x%x\n", lack);
    const unsigned checks = jage_cpu_floor_checks();
    printf("the check ran before main: %u time(s)\n", checks);
    int ok = lack == 0u && checks == 1u;
    long at = -1;
    long count = 0;
#if defined(_WIN32)
    const PIMAGE_TLS_CALLBACK* callbacks = (const PIMAGE_TLS_CALLBACK*)(ULONG_PTR)_tls_used.AddressOfCallBacks;
    for (; callbacks != NULL && callbacks[count] != NULL; ++count) {
        if (callbacks[count] == jage_cpu_floor_entry) at = count;
    }
    printf("the check is TLS callback %ld of %ld\n", at, count);
#else
    count = (long)(__preinit_array_end - __preinit_array_start);
    for (long i = 0; i < count; ++i) {
        if (__preinit_array_start[i] == jage_cpu_floor_entry) at = i;
    }
    printf("the check is entry %ld of %ld in .preinit_array\n", at, count);
#endif
#if defined(JAGE_SANITIZED)
    ok = ok && at >= 0;
#else
    ok = ok && at == 0;
#endif
    return ok ? 0 : 1;
}
