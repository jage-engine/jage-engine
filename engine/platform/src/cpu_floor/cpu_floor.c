// The x86-64-v3 check that runs before any engine code: plain x86-64, no call into another translation unit (manual 04, "CPU floor").
#include "cpu_floor.h"

#if defined(_MSC_VER) && !defined(__clang__)
#include <intrin.h>
#pragma runtime_checks("", off)
#define JAGE_PLAIN static
#else
#define JAGE_PLAIN static __attribute__((no_sanitize("address", "thread", "undefined")))
#endif

enum {
    kSse3 = 1u << 0, kSsse3 = 1u << 1, kSse41 = 1u << 2, kSse42 = 1u << 3, kPopcnt = 1u << 4, kCx16 = 1u << 5, kLahf = 1u << 6,
    kAvx = 1u << 7, kAvx2 = 1u << 8, kFma = 1u << 9, kBmi1 = 1u << 10, kBmi2 = 1u << 11, kF16c = 1u << 12, kLzcnt = 1u << 13,
    kMovbe = 1u << 14, kYmmState = 1u << 15
};

JAGE_PLAIN void cpuid(unsigned leaf, unsigned sub, unsigned r[4]) {
#if defined(_MSC_VER) && !defined(__clang__)
    int v[4];
    __cpuidex(v, (int)leaf, (int)sub);
    r[0] = (unsigned)v[0];
    r[1] = (unsigned)v[1];
    r[2] = (unsigned)v[2];
    r[3] = (unsigned)v[3];
#else
    __asm__ volatile("cpuid" : "=a"(r[0]), "=b"(r[1]), "=c"(r[2]), "=d"(r[3]) : "a"(leaf), "c"(sub));
#endif
}

JAGE_PLAIN unsigned long long xcr0(void) {
#if defined(_MSC_VER) && !defined(__clang__)
    return _xgetbv(0);
#else
    unsigned lo, hi;
    __asm__ volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0u));
    return ((unsigned long long)hi << 32) | lo;
#endif
}

JAGE_PLAIN unsigned bit(unsigned value, unsigned index, unsigned flag) {
    return ((value >> index) & 1u) ? 0u : flag;
}

JAGE_PLAIN unsigned missing(void) {
    unsigned r[4];
    unsigned out = 0;
    cpuid(0, 0, r);
    const unsigned max_leaf = r[0];
    cpuid(1, 0, r);
    out |= bit(r[2], 0, kSse3) | bit(r[2], 9, kSsse3) | bit(r[2], 19, kSse41) | bit(r[2], 20, kSse42) | bit(r[2], 23, kPopcnt);
    out |= bit(r[2], 13, kCx16) | bit(r[2], 28, kAvx) | bit(r[2], 12, kFma) | bit(r[2], 29, kF16c) | bit(r[2], 22, kMovbe);
    if (((r[2] >> 27) & 1u) == 0u || (xcr0() & 6u) != 6u) out |= kYmmState;
    if (max_leaf >= 7u) {
        cpuid(7, 0, r);
        out |= bit(r[1], 5, kAvx2) | bit(r[1], 3, kBmi1) | bit(r[1], 8, kBmi2);
    } else {
        out |= kAvx2 | kBmi1 | kBmi2;
    }
    cpuid(0x80000000u, 0, r);
    if (r[0] >= 0x80000001u) {
        cpuid(0x80000001u, 0, r);
        out |= bit(r[2], 0, kLahf) | bit(r[2], 5, kLzcnt);
    } else {
        out |= kLahf | kLzcnt;
    }
    return out;
}

#if defined(_WIN32)
__declspec(dllimport) void* GetStdHandle(unsigned long which);
__declspec(dllimport) int WriteFile(void* file, const void* data, unsigned long size, unsigned long* written, void* overlapped);
__declspec(dllimport) void* GetCurrentProcess(void);
__declspec(dllimport) int TerminateProcess(void* process, unsigned exit_code);
__declspec(dllimport) unsigned long GetEnvironmentVariableA(const char* name, char* buffer, unsigned long size);
__declspec(dllimport) void* GetModuleHandleA(const char* name);
__declspec(dllimport) void (*GetProcAddress(void* module, const char* name))(void);
typedef int (*MessageBoxWFn)(void* owner, const unsigned short* text, const unsigned short* caption, unsigned type);

JAGE_PLAIN void put(const char* text, unsigned long size) {
    unsigned long written = 0;
    WriteFile(GetStdHandle((unsigned long)-12), text, size, &written, 0);
}

JAGE_PLAIN void leave(void) {
    TerminateProcess(GetCurrentProcess(), JAGE_CPU_FLOOR_EXIT_CODE);
}

JAGE_PLAIN int pretend(void) {
    char value[4];
    return GetEnvironmentVariableA("JAGE_CPU_FLOOR_TEST_LACK", value, sizeof value) == 1u && value[0] == '1';
}

JAGE_PLAIN int gui_process(void) {
    const unsigned char* image = (const unsigned char*)GetModuleHandleA(0);
    if (image == 0) return 0;
    const unsigned long at = (unsigned long)image[0x3C] | ((unsigned long)image[0x3D] << 8) | ((unsigned long)image[0x3E] << 16);
    return image[at + 92u] == 2u && image[at + 93u] == 0u;
}
#else
JAGE_PLAIN long sys3(long number, long a, long b, long c) {
    long result;
    __asm__ volatile("syscall" : "=a"(result) : "a"(number), "D"(a), "S"(b), "d"(c) : "rcx", "r11", "memory");
    return result;
}

JAGE_PLAIN void put(const char* text, unsigned long size) {
    sys3(1, 2, (long)text, (long)size);
}

JAGE_PLAIN void leave(void) {
    for (;;) sys3(231, JAGE_CPU_FLOOR_EXIT_CODE, 0, 0);
}

JAGE_PLAIN int pretend(char** envp) {
    static const char want[] = "JAGE_CPU_FLOOR_TEST_LACK=1";
    for (; envp != 0 && *envp != 0; ++envp) {
        unsigned i = 0;
        while (want[i] != '\0' && (*envp)[i] == want[i]) ++i;
        if (want[i] == '\0' && (*envp)[i] == '\0') return 1;
    }
    return 0;
}
#endif

static const char kHead[] = "JAGE Engine needs an x86-64-v3 CPU (Intel Haswell of 2013, AMD Excavator of 2015 or newer). This CPU lacks:";
#define JAGE_NAME(text) {text, sizeof(text) - 1}
static const struct {
    const char* text;
    unsigned long size;
} kNames[16] = {JAGE_NAME(" SSE3"), JAGE_NAME(" SSSE3"), JAGE_NAME(" SSE4.1"), JAGE_NAME(" SSE4.2"), JAGE_NAME(" POPCNT"), JAGE_NAME(" CMPXCHG16B"),
                JAGE_NAME(" LAHF-SAHF"), JAGE_NAME(" AVX"), JAGE_NAME(" AVX2"), JAGE_NAME(" FMA"), JAGE_NAME(" BMI1"), JAGE_NAME(" BMI2"), JAGE_NAME(" F16C"),
                JAGE_NAME(" LZCNT"), JAGE_NAME(" MOVBE"), JAGE_NAME(" AVX-state-support-of-the-OS")};

static unsigned checks;
static volatile char message[320];
static unsigned long message_size;

JAGE_PLAIN void append(const char* text, unsigned long size) {
    for (unsigned long i = 0; i < size && message_size < sizeof message; ++i) message[message_size++] = text[i];
}

JAGE_PLAIN void check(int test_lack) {
    ++checks;
    const unsigned lack = missing() | (test_lack ? (unsigned)kAvx2 : 0u);
    if (lack == 0u) return;
    append(kHead, sizeof kHead - 1);
    for (unsigned i = 0; i < 16u; ++i) {
        if ((lack >> i) & 1u) append(kNames[i].text, kNames[i].size);
    }
    append("\n", 1);
    put((const char*)message, message_size);
#if defined(_WIN32)
    void* const user32 = GetModuleHandleA("user32.dll");
    if (gui_process() && user32 != 0) {
        static unsigned short wide[sizeof message + 1];
        static const unsigned short caption[] = {'J', 'A', 'G', 'E', ' ', 'E', 'n', 'g', 'i', 'n', 'e', 0};
        for (unsigned long i = 0; i < message_size; ++i) wide[i] = (unsigned short)(unsigned char)message[i];
        const MessageBoxWFn box = (MessageBoxWFn)GetProcAddress(user32, "MessageBoxW");
        if (box != 0) box(0, wide, caption, 0x10u | 0x10000u);
    }
#endif
    leave();
}

unsigned jage_cpu_floor_missing(void) {
    return missing();
}

unsigned jage_cpu_floor_checks(void) {
    return checks;
}

#if defined(_WIN32)
JAGE_PLAIN void tls_callback(void* module, unsigned long reason, void* reserved) {
    (void)module;
    (void)reserved;
    if (reason == 1u) check(pretend());
}
#pragma section(".CRT$XLB", read)
__declspec(allocate(".CRT$XLB")) void (*const jage_cpu_floor_entry)(void*, unsigned long, void*) = tls_callback;
#pragma comment(linker, "/INCLUDE:_tls_used")
#pragma comment(linker, "/INCLUDE:jage_cpu_floor_entry")
#else
JAGE_PLAIN void start(int argc, char** argv, char** envp) {
    (void)argc;
    (void)argv;
    check(pretend(envp));
}
#if defined(JAGE_CPU_FLOOR_SHARED)
__attribute__((used, section(".init_array.00101"))) void (*jage_cpu_floor_entry)(int, char**, char**) = start;
#else
__attribute__((used, section(".preinit_array"))) void (*jage_cpu_floor_entry)(int, char**, char**) = start;
#endif
#endif
