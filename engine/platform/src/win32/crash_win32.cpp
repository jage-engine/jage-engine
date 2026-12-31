// ahead of the library, as the build includes it
#include "jage/core/stl_check.hpp"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <lm.h>
#include <psapi.h>
#include <winternl.h>

#include <algorithm>
#include <atomic>
#include <csignal>
#include <cstddef>
#include <cstring>
#include <string>
#include <utility>

#include "../common/crash_writer.hpp"
#include "jage/core/recent_lines.hpp"
#include "jage/core/version.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/log_file.hpp"
#include "jage/platform/process.hpp"

#if defined(_M_X64)
namespace jage::platform {
namespace {

using namespace crash_detail;

constexpr DWORD kBoundMs = 5000;
constexpr ULONG kStackGuarantee = 32u << 10;
constexpr SIZE_T kWriterStack = SIZE_T{256} << 10;
constexpr std::size_t kPathBytes = 1200;

// The kernel's own calls: CreateFileW, CreateDirectoryW and MoveFileExW take memory from the heap, whose lock the thread that failed may hold.
using MappedName = NTSTATUS(NTAPI*)(HANDLE, PVOID, int, PVOID, SIZE_T, PSIZE_T);
using CreateNative = NTSTATUS(NTAPI*)(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES, PIO_STATUS_BLOCK, PLARGE_INTEGER, ULONG, ULONG, ULONG, ULONG, PVOID, ULONG);
using SetNative = NTSTATUS(NTAPI*)(HANDLE, PIO_STATUS_BLOCK, PVOID, ULONG, int);

// FILE_RENAME_INFORMATION with room for the name
struct Rename {
    BOOLEAN replace;
    HANDLE root;
    ULONG bytes;
    wchar_t name[kPathBytes];
};

struct State {
    std::atomic<bool> armed{false};
    std::atomic<int> entered{0};
    bool resident = false;
    bool aborts = false;  // SIGABRT and the library's checks are taken
    LPTOP_LEVEL_EXCEPTION_FILTER previous = nullptr;
    void(__cdecl* previous_abort)(int) = SIG_DFL;
    HANDLE wake = nullptr, done = nullptr, writer = nullptr;
    MappedName mapped_name = nullptr;
    CreateNative create = nullptr;
    SetNative set = nullptr;
    // the fault, copied by the thread that met it
    EXCEPTION_RECORD record{};
    bool has_record = false;
    DWORD thread = 0;
    char thread_name[kNameBytes] = {};
    wchar_t folder[kPathBytes - 100] = {}, temp[kPathBytes + 8] = {};
    Rename to{};
    std::size_t folder_size = 0;
};

State g;
CONTEXT g_context;  // apart: its alignment would pad the state
constinit thread_local char t_name[kNameBytes] = {};

template <typename T> bool read(std::uintptr_t at, T& out) {
    SIZE_T got = 0;
    return ::ReadProcessMemory(::GetCurrentProcess(), reinterpret_cast<const void*>(at), &out, sizeof out, &got) != 0 && got == sizeof out;
}

// The PDB signature and its age, as a symbol server names the file.
void read_id(std::uintptr_t base, Module& out) {
    IMAGE_DOS_HEADER dos{};
    IMAGE_NT_HEADERS64 nt{};
    if (!read(base, dos) || dos.e_magic != IMAGE_DOS_SIGNATURE || !read(base + static_cast<std::uintptr_t>(dos.e_lfanew), nt) || nt.Signature != IMAGE_NT_SIGNATURE) return;
    if (nt.OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) return;
    const IMAGE_DATA_DIRECTORY& debug = nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_DEBUG];
    const std::size_t entries = std::min<std::size_t>(debug.Size / sizeof(IMAGE_DEBUG_DIRECTORY), 16);
    for (std::size_t i = 0; i < entries; ++i) {
        IMAGE_DEBUG_DIRECTORY entry{};
        struct {
            char magic[4];
            std::uint8_t guid[16];
            std::uint8_t age[4];
        } pdb{};
        if (!read(base + debug.VirtualAddress + i * sizeof entry, entry)) return;
        if (entry.Type != IMAGE_DEBUG_TYPE_CODEVIEW || !read(base + entry.AddressOfRawData, pdb) || std::memcmp(pdb.magic, "RSDS", 4) != 0) continue;
        constexpr std::uint8_t order[] = {3, 2, 1, 0, 5, 4, 7, 6, 8, 9, 10, 11, 12, 13, 14, 15};
        for (const std::uint8_t k : order) out.id[out.id_size++] = pdb.guid[k];
        for (std::size_t k = 4; k-- > 0;) out.id[out.id_size++] = pdb.age[k];
        return;
    }
}

// The file a module was mapped from, by the kernel: the loader's lock may be held by the thread that failed.
void read_name(std::uintptr_t base, Module& out) {
    alignas(8) unsigned char data[2048];
    char name[kNameBytes] = {};
    std::size_t n = 0;
    constexpr int mapped_file_name = 2;
    if (g.mapped_name != nullptr && g.mapped_name(::GetCurrentProcess(), reinterpret_cast<void*>(base), mapped_file_name, data, sizeof data, nullptr) >= 0) {
        UNICODE_STRING text{};
        std::memcpy(&text, data, sizeof text);
        const std::size_t length = text.Length / sizeof(wchar_t);
        std::size_t start = length;
        while (start > 0 && text.Buffer[start - 1] != L'\\') --start;
        for (; start < length && n + 1 < sizeof name; ++start) name[n++] = text.Buffer[start] < 128 ? static_cast<char>(text.Buffer[start]) : '_';
    }
    safe_token(out.name, sizeof out.name, name, n);
}

void resolve(const std::uintptr_t* pcs, std::size_t count, Stack& stack) {
    stack.unresolved(pcs, count);
    for (std::size_t f = 0; f < count; ++f) {
        MEMORY_BASIC_INFORMATION memory{};
        if (::VirtualQuery(reinterpret_cast<const void*>(pcs[f]), &memory, sizeof memory) == 0 || memory.Type != MEM_IMAGE) continue;
        const auto base = reinterpret_cast<std::uintptr_t>(memory.AllocationBase);
        std::size_t m = 0;
        while (m < stack.used && stack.modules[m].base != base) ++m;
        if (m == stack.used) {
            if (m == kMaxModules) continue;
            Module& out = stack.modules[m];
            out = {};
            out.base = base;
            read_name(base, out);
            read_id(base, out);
            ++stack.used;
        }
        stack.of[f] = static_cast<std::int32_t>(m);
        stack.offsets[f] = pcs[f] - base;
    }
}

__declspec(noinline) void walk_frames(CONTEXT& c, std::uintptr_t* pcs, std::size_t& n) {
    n = 0;
    while (n < kMaxFrames && c.Rip != 0) {
        pcs[n++] = static_cast<std::uintptr_t>(c.Rip);
        const DWORD64 stack = c.Rsp;
        DWORD64 base = 0;
        if (PRUNTIME_FUNCTION fn = ::RtlLookupFunctionEntry(c.Rip, &base, nullptr); fn != nullptr) {
            void* data = nullptr;
            DWORD64 frame = 0;
            (void)::RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, c.Rip, fn, &c, &data, &frame, nullptr);
        } else {
            // a function without unwind data keeps its return address on top; so does a call to nowhere
            DWORD64 back = 0;
            if (!read(static_cast<std::uintptr_t>(c.Rsp), back)) break;
            c.Rip = back;
            c.Rsp += 8;
        }
        if (c.Rsp <= stack) break;
    }
}

// A broken stack ends the walk with the frames found so far.
void walk(CONTEXT& c, std::uintptr_t* pcs, std::size_t& n) {
    __try {
        walk_frames(c, pcs, n);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

}  // namespace
Memory crash_detail::memory_now() noexcept {
    Memory now;
    MEMORYSTATUSEX machine{};
    machine.dwLength = sizeof machine;
    if (::GlobalMemoryStatusEx(&machine) != 0) now.free = machine.ullAvailPhys;
    PROCESS_MEMORY_COUNTERS_EX process{};
    process.cb = sizeof process;
    if (::K32GetProcessMemoryInfo(::GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&process), sizeof process) != 0) now.used = process.PrivateUsage;
    return now;
}
namespace {

struct SignalName {
    std::uint64_t number;
    std::string_view name;
};
// The fault in the words of the other platforms; the record's code keeps the system's own.
SignalName signal_of(DWORD code) {
    switch (code) {
        case EXCEPTION_ACCESS_VIOLATION:
        case EXCEPTION_STACK_OVERFLOW:
        case EXCEPTION_IN_PAGE_ERROR:
        case EXCEPTION_GUARD_PAGE:
        case EXCEPTION_ARRAY_BOUNDS_EXCEEDED: return {11, "SIGSEGV"};
        case EXCEPTION_DATATYPE_MISALIGNMENT: return {7, "SIGBUS"};
        case EXCEPTION_ILLEGAL_INSTRUCTION:
        case EXCEPTION_PRIV_INSTRUCTION: return {4, "SIGILL"};
        case EXCEPTION_FLT_DENORMAL_OPERAND:
        case EXCEPTION_FLT_DIVIDE_BY_ZERO:
        case EXCEPTION_FLT_INEXACT_RESULT:
        case EXCEPTION_FLT_INVALID_OPERATION:
        case EXCEPTION_FLT_OVERFLOW:
        case EXCEPTION_FLT_STACK_CHECK:
        case EXCEPTION_FLT_UNDERFLOW:
        case EXCEPTION_INT_DIVIDE_BY_ZERO:
        case EXCEPTION_INT_OVERFLOW: return {8, "SIGFPE"};
        case EXCEPTION_BREAKPOINT:
        case EXCEPTION_SINGLE_STEP: return {5, "SIGTRAP"};
        default: return {6, "SIGABRT"};
    }
}

// An open handle or null; `path` as the kernel names it, \??\C:\...
HANDLE open_native(wchar_t* path, std::size_t size, ACCESS_MASK access, ULONG share, ULONG disposition, ULONG options) {
    UNICODE_STRING name{};
    name.Buffer = path;
    name.Length = name.MaximumLength = static_cast<USHORT>(size * sizeof(wchar_t));
    OBJECT_ATTRIBUTES about{};
    about.Length = sizeof about;
    about.ObjectName = &name;
    about.Attributes = OBJ_CASE_INSENSITIVE;
    IO_STATUS_BLOCK status{};
    HANDLE out = nullptr;
    return g.create(&out, access | SYNCHRONIZE, &about, &status, nullptr, FILE_ATTRIBUTE_NORMAL, share, disposition, options | FILE_SYNCHRONOUS_IO_NONALERT, nullptr, 0) >= 0 ? out : nullptr;
}

void name_report(std::int64_t seconds) {
    char name[160];
    Writer w{name, sizeof name};
    report_file_name(w, seconds, g_record.role, ::GetCurrentProcessId());
    wchar_t* path = g.to.name;
    std::memcpy(path, g.folder, g.folder_size * sizeof(wchar_t));
    std::size_t n = g.folder_size;
    path[n++] = L'\\';
    // below \??\C:\ or \??\UNC\server\share, whose own parts refuse without harm
    for (std::size_t i = 7; i < n; ++i)
        if (path[i] == L'\\')
            if (const HANDLE made = open_native(path, i, FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, FILE_OPEN_IF, FILE_DIRECTORY_FILE); made != nullptr) (void)::CloseHandle(made);
    for (std::size_t i = 0; i < w.size; ++i) path[n++] = static_cast<wchar_t>(name[i]);
    g.to.replace = TRUE;
    g.to.bytes = static_cast<ULONG>(n * sizeof(wchar_t));
    std::memcpy(g.temp, path, n * sizeof(wchar_t));
    std::memcpy(g.temp + n, L".tmp", 5 * sizeof(wchar_t));
}

// `last`: flushed to the disk, once: a slow one must not use up the bound before the whole stack is in the file
void write_file(std::size_t size, bool last) {
    const HANDLE file = open_native(g.temp, g.to.bytes / sizeof(wchar_t) + 4, FILE_WRITE_DATA | DELETE, 0, FILE_OVERWRITE_IF, FILE_NON_DIRECTORY_FILE | FILE_OPEN_REPARSE_POINT);
    if (file == nullptr) return;
    DWORD wrote = 0;
    if (::WriteFile(file, g_record.buffer, static_cast<DWORD>(size), &wrote, nullptr) != 0 && wrote == size) {
        if (last) (void)::FlushFileBuffers(file);
        IO_STATUS_BLOCK status{};
        constexpr int rename_information = 10;
        (void)g.set(file, &status, &g.to, static_cast<ULONG>(offsetof(Rename, name)) + g.to.bytes, rename_information);
    }
    (void)::CloseHandle(file);
}

Stack g_stack;

void write_record(const Fault& fault, const std::uintptr_t* pcs, std::size_t count, bool lookup, bool rest) {
    if (lookup) resolve(pcs, count, g_stack);
    else g_stack.unresolved(pcs, count);
    const Memory memory = rest ? memory_now() : Memory{};
    if (const std::size_t size = write_text(fault, g_stack, rest ? &memory : nullptr); size != 0) write_file(size, rest);
}

__declspec(noinline) void record_fault() {
    FILETIME now{};
    ::GetSystemTimeAsFileTime(&now);
    const std::uint64_t ticks = (std::uint64_t{now.dwHighDateTime} << 32) | now.dwLowDateTime;
    Fault fault;
    fault.seconds = static_cast<std::int64_t>((ticks - 116444736000000000ull) / 10'000'000);
    const SignalName signal = signal_of(g.has_record ? g.record.ExceptionCode : 0);
    fault.number = signal.number;
    fault.signal = signal.name;
    fault.code = g.has_record ? static_cast<std::int32_t>(g.record.ExceptionCode) : 0;
    if (signal.name == "SIGSEGV" && g.record.NumberParameters >= 2) fault.address = g.record.ExceptionInformation[1];
    fault.thread = g.thread;
    fault.thread_name = g.thread_name;
    fault.process = ::GetCurrentProcessId();
    name_report(fault.seconds);
    std::uintptr_t pcs[kMaxFrames];
    pcs[0] = static_cast<std::uintptr_t>(g_context.Rip);
    write_record(fault, pcs, 1, false, false);
    write_record(fault, pcs, 1, true, false);
    std::size_t count = 1;
    walk(g_context, pcs, count);
    if (count > 1) write_record(fault, pcs, count, true, false);
    write_record(fault, pcs, count, true, true);
}

DWORD WINAPI writer_main(LPVOID) {
    for (;;) {
        if (::WaitForSingleObject(g.wake, INFINITE) != WAIT_OBJECT_0) return 1;
        record_fault();
        (void)::SetEvent(g.done);
    }
}

// The writer has a stack of its own, so an overflow needs next to none here; the wait bounds it.
void hand_over(const EXCEPTION_RECORD* record, const CONTEXT& context) {
    if (!g.armed.load(std::memory_order_acquire)) return;
    if (g.entered.exchange(1, std::memory_order_acq_rel) != 0) {
        if (::GetCurrentThreadId() != ::GetThreadId(g.writer)) (void)::WaitForSingleObject(g.done, 2 * kBoundMs);
        return;
    }
    std::memcpy(&g_context, &context, sizeof g_context);
    g.has_record = record != nullptr;
    if (record != nullptr) g.record = *record;
    g.thread = ::GetCurrentThreadId();
    std::memcpy(g.thread_name, t_name, sizeof t_name);
    if (g.thread_name[0] == '\0') g.thread_name[0] = '-';
    (void)::SetEvent(g.wake);
    // at the very end of a process its other threads are gone already
    const HANDLE both[] = {g.done, g.writer};
    if (::WaitForMultipleObjects(2, both, FALSE, kBoundMs) == WAIT_OBJECT_0 + 1) record_fault();
    g.armed.store(false, std::memory_order_release);
}

LONG WINAPI on_exception(EXCEPTION_POINTERS* e) {
    hand_over(e->ExceptionRecord, *e->ContextRecord);
    finish_logs();
    return g.previous != nullptr ? g.previous(e) : EXCEPTION_CONTINUE_SEARCH;
}

void __cdecl on_abort(int sig) {
    CONTEXT here;
    ::RtlCaptureContext(&here);
    hand_over(nullptr, here);
    finish_logs();
    if (g.previous_abort != SIG_DFL && g.previous_abort != SIG_IGN && g.previous_abort != nullptr) g.previous_abort(sig);
}

// A failed library check ends by a fast fail, which no filter sees.
__declspec(noinline) void on_check(const char* message) noexcept {
    core::detail::keep_line(core::Severity::Fatal, "core", message);
    CONTEXT here;
    ::RtlCaptureContext(&here);
    hand_over(nullptr, here);
    finish_logs();
}

// \??\ in front, as the kernel names it, so neither the length nor a dot at a name's end matters
bool set_folder(std::string_view folder) {
    std::string full(folder);
    std::replace(full.begin(), full.end(), '/', '\\');
    std::string named = "\\??\\" + (full.starts_with("\\\\?\\") ? full.substr(4) : full.starts_with("\\\\") ? "UNC\\" + full.substr(2) : full);
    while (named.ends_with('\\')) named.pop_back();
    const int n = ::MultiByteToWideChar(CP_UTF8, 0, named.data(), static_cast<int>(named.size()), g.folder, static_cast<int>(std::size(g.folder)) - 1);
    if (n <= 0) return false;
    g.folder_size = static_cast<std::size_t>(n);
    g.folder[g.folder_size] = L'\0';
    return true;
}

bool start_writer() {
    if (g.writer != nullptr) return true;
    if (g.wake == nullptr) g.wake = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (g.done == nullptr) g.done = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (g.wake == nullptr || g.done == nullptr) return false;
    const HMODULE system = ::GetModuleHandleW(L"ntdll.dll");
    if (system == nullptr) return false;
    const auto call = [&](const char* name) { return reinterpret_cast<void (*)()>(::GetProcAddress(system, name)); };
    g.mapped_name = reinterpret_cast<MappedName>(call("NtQueryVirtualMemory"));
    g.create = reinterpret_cast<CreateNative>(call("NtCreateFile"));
    g.set = reinterpret_cast<SetNative>(call("NtSetInformationFile"));
    if (g.create == nullptr || g.set == nullptr) return false;
    g.writer = ::CreateThread(nullptr, kWriterStack, &writer_main, nullptr, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
    return g.writer != nullptr;
}

void guard_stack() {
    ULONG bytes = kStackGuarantee;
    (void)::SetThreadStackGuarantee(&bytes);
}

std::atomic<bool> g_for_logs{false};  // written under gate()

// gate() held
void take_ends() {
    if (!g.resident) {
        g.previous = ::SetUnhandledExceptionFilter(&on_exception);
        g.resident = true;
    }
    if (!g.aborts) {
        g.previous_abort = std::signal(SIGABRT, &on_abort);
        if (g.previous_abort == SIG_ERR) g.previous_abort = SIG_DFL;
        core::stl_check_told = &on_check;
        g.aborts = true;
    }
    guard_stack();
}

void leave_ends() noexcept {
    if (std::exchange(g.aborts, false)) {
        core::stl_check_told = nullptr;
        (void)std::signal(SIGABRT, g.previous_abort);
    }
    if (!g.resident) return;
    // a filter a runtime set above this one stays
    const LPTOP_LEVEL_EXCEPTION_FILTER top = ::SetUnhandledExceptionFilter(g.previous);
    if (top != &on_exception) (void)::SetUnhandledExceptionFilter(top);
    else g.resident = false;
}

}  // namespace

bool crash_capture_available() noexcept { return false; }
bool crash_report_available() noexcept { return true; }
bool install_crash_capture(std::string_view, const CrashIdentity&) { return false; }

bool install_crash_report(const CrashReportStart& start) {
    const std::lock_guard lock(gate());
    if (!fits(start, std::size(g.folder) - 16)) return false;
    g.armed.store(false, std::memory_order_release);
    if (!set_folder(start.folder) || !start_writer()) return false;
    begin(start);
    take_ends();
    (void)::ResetEvent(g.done);
    g.entered.store(0, std::memory_order_release);
    g.armed.store(true, std::memory_order_release);
    return true;
}

void remove_crash_capture() noexcept {
    const std::lock_guard lock(gate());
    g.armed.store(false, std::memory_order_release);
    end();
    if (!g_for_logs.load(std::memory_order_relaxed)) leave_ends();
}

void detail::crash_watch_logs(bool on) noexcept {
    if (!core::build_sanitizer().empty()) return;
    const std::lock_guard lock(gate());
    g_for_logs.store(on, std::memory_order_release);
    if (on) take_ends();
    else if (!g.armed.load(std::memory_order_acquire)) leave_ends();
}

bool crash_capture_armed() noexcept { return g.armed.load(std::memory_order_acquire); }

bool crash_module_of(const void* address, CrashModule& out, std::uint64_t& offset) {
    {
        const std::lock_guard lock(gate());
        if (!start_writer()) return false;
    }
    const auto pc = reinterpret_cast<std::uintptr_t>(address);
    Stack stack;
    resolve(&pc, 1, stack);
    if (stack.used == 0) return false;
    char id[2 * kIdBytes];
    Writer w{id, sizeof id};
    w.bytes(stack.modules[0].id, stack.modules[0].id_size);
    out.name = stack.modules[0].name;
    out.id = stack.modules[0].id_size == 0 ? std::string() : std::string(id, w.size);
    offset = stack.offsets[0];
    return true;
}

std::vector<std::string> crash_detail::person_names() {
    std::vector<std::string> names;
    wchar_t name[256];
    DWORD size = static_cast<DWORD>(std::size(name));
    const auto utf8 = [](const wchar_t* from) {
        char text[1024];
        const int n = ::WideCharToMultiByte(CP_UTF8, 0, from, -1, text, static_cast<int>(sizeof text), nullptr, nullptr);
        return n > 1 ? std::string(text, static_cast<std::size_t>(n) - 1) : std::string();
    };
    if (::GetUserNameW(name, &size) != 0 && size > 1) {
        names.push_back(utf8(name));
        // the machine's own list of accounts: a domain's would be asked over the network
        if (const HMODULE accounts = ::LoadLibraryExW(L"netapi32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32); accounts != nullptr) {
            const auto call = [&](const char* symbol) { return reinterpret_cast<void (*)()>(::GetProcAddress(accounts, symbol)); };
            const auto get = reinterpret_cast<decltype(&::NetUserGetInfo)>(call("NetUserGetInfo"));
            const auto release = reinterpret_cast<decltype(&::NetApiBufferFree)>(call("NetApiBufferFree"));
            LPBYTE info = nullptr;
            if (get != nullptr && release != nullptr && get(nullptr, name, 10, &info) == NERR_Success && info != nullptr) {
                add_full_name(names, utf8(reinterpret_cast<const USER_INFO_10*>(info)->usri10_full_name));
                (void)release(info);
            }
            (void)::FreeLibrary(accounts);
        }
    }
    names.emplace_back(file_name(user_home_directory()));
    return names;
}

void detail::crash_thread_started() noexcept {
    if (g.armed.load(std::memory_order_acquire) || g_for_logs.load(std::memory_order_acquire)) guard_stack();
}
void detail::crash_thread_ending() noexcept {}
void detail::crash_thread_named(std::string_view name) noexcept { safe_token(t_name, sizeof t_name, name.data(), name.size()); }

}  // namespace jage::platform
#endif
