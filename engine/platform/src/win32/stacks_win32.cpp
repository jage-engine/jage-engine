// The stacks and the small dump of a child, by the system's debug help library (manual 04, "Stacks of a child that stands").
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <dbghelp.h>
#include <tlhelp32.h>

#include <cstdio>
#include <mutex>

#include "../common/process_stacks.hpp"
#include "jage/platform/file.hpp"

namespace jage::platform::detail {
namespace {

std::wstring wide(std::string_view s) {
    std::wstring w(static_cast<std::size_t>(::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0)), L'\0');
    if (!w.empty()) (void)::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), static_cast<int>(w.size()));
    for (wchar_t& c : w) if (c == L'/') c = L'\\';
    return w;
}
std::string narrow(const wchar_t* w) {
    const int length = static_cast<int>(::lstrlenW(w));
    std::string s(static_cast<std::size_t>(length == 0 ? 0 : ::WideCharToMultiByte(CP_UTF8, 0, w, length, nullptr, 0, nullptr, nullptr)), '\0');
    if (!s.empty()) (void)::WideCharToMultiByte(CP_UTF8, 0, w, length, s.data(), static_cast<int>(s.size()), nullptr, nullptr);
    return s;
}
std::string hex(std::uint64_t v) {
    char text[24];
    std::snprintf(text, sizeof text, "0x%llx", static_cast<unsigned long long>(v));
    return text;
}

// The library of the system's own folder, loaded at the first child that stands and kept.
struct DebugHelp {
    HMODULE module = nullptr;
    decltype(&::MiniDumpWriteDump) write_dump = nullptr;
    decltype(&::SymGetOptions) options = nullptr;
    decltype(&::SymSetOptions) set_options = nullptr;
    decltype(&::SymInitializeW) begin = nullptr;
    decltype(&::SymCleanup) end = nullptr;
    decltype(&::SymFromAddrW) symbol = nullptr;
    decltype(&::SymGetModuleInfoW64) module_of = nullptr;
    decltype(&::SymFunctionTableAccess64) function_table = nullptr;
    decltype(&::SymGetModuleBase64) module_base = nullptr;
    decltype(&::StackWalk64) walk = nullptr;

    template <class F> bool take(F& f, const char* name) {
        f = reinterpret_cast<F>(reinterpret_cast<void*>(::GetProcAddress(module, name)));
        return f != nullptr;
    }
    bool open() {
        if (module != nullptr) return walk != nullptr;
        module = ::LoadLibraryExW(L"dbghelp.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        return module != nullptr && take(write_dump, "MiniDumpWriteDump") && take(options, "SymGetOptions") && take(set_options, "SymSetOptions") && take(begin, "SymInitializeW") &&
               take(end, "SymCleanup") && take(symbol, "SymFromAddrW") && take(module_of, "SymGetModuleInfoW64") && take(function_table, "SymFunctionTableAccess64") &&
               take(module_base, "SymGetModuleBase64") && take(walk, "StackWalk64");
    }
};
// the library works on one thread at a time
std::mutex g_gate;
DebugHelp g_help;

// "jage.exe + 0x1c20  jage::core::emit + 0x4"; `returns` says the address is where a call returns to, one past the call
std::string frame_text(HANDLE process, std::uint64_t pc, bool returns) {
    IMAGEHLP_MODULEW64 module{};
    module.SizeOfStruct = sizeof module;
    if (!g_help.module_of(process, pc, &module)) return hex(pc) + "  (code made at run time)";
    const std::string image = narrow(module.ImageName);
    std::string out = std::string(file_name(normalize(image))) + " + " + hex(pc - module.BaseOfImage);
    constexpr ULONG kNameLength = 512;
    alignas(SYMBOL_INFOW) unsigned char data[sizeof(SYMBOL_INFOW) + kNameLength * sizeof(wchar_t)] = {};
    auto* const symbol = reinterpret_cast<SYMBOL_INFOW*>(data);
    symbol->SizeOfStruct = sizeof(SYMBOL_INFOW);
    symbol->MaxNameLen = kNameLength;
    DWORD64 past = 0;
    const DWORD64 one = returns ? 1 : 0;
    if (g_help.symbol(process, pc - one, &past, symbol)) out += "  " + narrow(symbol->Name) + " + " + hex(past + one);
    return out;
}

ThreadStack thread_stack(HANDLE process, DWORD id) {
    ThreadStack out;
    out.id = id;
    HANDLE thread = ::OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, id);
    if (thread == nullptr) { out.state = "cannot be opened"; return out; }
    if (PWSTR name = nullptr; SUCCEEDED(::GetThreadDescription(thread, &name)) && name != nullptr) {
        out.name = narrow(name);
        (void)::LocalFree(name);
    }
    DWORD why = 0;
    if (::SuspendThread(thread) == static_cast<DWORD>(-1)) {
        why = ::GetLastError();
    } else {
        CONTEXT context{};
        context.ContextFlags = CONTEXT_FULL;
        if (::GetThreadContext(thread, &context)) {
            STACKFRAME64 at{};
            at.AddrPC.Mode = at.AddrFrame.Mode = at.AddrStack.Mode = AddrModeFlat;
#if defined(_M_X64)
            constexpr DWORD machine = IMAGE_FILE_MACHINE_AMD64;
            at.AddrPC.Offset = context.Rip;
            at.AddrFrame.Offset = context.Rbp;
            at.AddrStack.Offset = context.Rsp;
#else
            constexpr DWORD machine = IMAGE_FILE_MACHINE_ARM64;
            at.AddrPC.Offset = context.Pc;
            at.AddrFrame.Offset = context.Fp;
            at.AddrStack.Offset = context.Sp;
#endif
            while (out.frames.size() < kStackFrames && g_help.walk(machine, process, thread, &at, &context, nullptr, g_help.function_table, g_help.module_base, nullptr) && at.AddrPC.Offset != 0)
                out.frames.push_back(frame_text(process, at.AddrPC.Offset, !out.frames.empty()));
        }
        if (out.frames.empty()) why = ::GetLastError();
        (void)::ResumeThread(thread);
    }
    if (out.frames.empty()) out.state = "its stack cannot be read (" + hex(why) + ")";
    (void)::CloseHandle(thread);
    return out;
}

// Every thread's registers and stack memory and the list of modules, not the heap: its size bounded, else it is removed again.
bool write_dump(HANDLE process, DWORD pid, const std::string& path, std::string& error) {
    HANDLE file = ::CreateFileW(wide(path).c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) { error = "the dump: " + path + " cannot be made"; return false; }
    constexpr auto kind = static_cast<MINIDUMP_TYPE>(MiniDumpWithThreadInfo | MiniDumpWithUnloadedModules | MiniDumpIgnoreInaccessibleMemory);
    const BOOL wrote = g_help.write_dump(process, pid, file, kind, nullptr, nullptr, nullptr);
    const DWORD code = wrote ? 0 : ::GetLastError();
    LARGE_INTEGER size{};
    (void)::GetFileSizeEx(file, &size);
    (void)::CloseHandle(file);
    if (!wrote) error = "the dump: the system wrote none (" + hex(code) + ")";
    else if (static_cast<std::uint64_t>(size.QuadPart) > kStacksDumpBytes) error = "the dump: it takes " + std::to_string(size.QuadPart) + " bytes, more than the " + std::to_string(kStacksDumpBytes) + " one may have";
    else return true;
    (void)::DeleteFileW(wide(path).c_str());
    return false;
}

}  // namespace

ProcessStacks read_process_stacks(std::uint32_t pid, std::intptr_t handle, const std::string& file) {
    ProcessStacks out;
    const std::lock_guard lock(g_gate);
    if (!g_help.open()) { out.error = "dbghelp.dll does not load"; return out; }
    const HANDLE process = reinterpret_cast<HANDLE>(handle);
    const std::string dump = (file.ends_with(".txt") ? file.substr(0, file.size() - 4) : file) + ".dmp";
    if (write_dump(process, pid, dump, out.error)) out.dump = dump;

    wchar_t program[2048] = {};
    DWORD length = static_cast<DWORD>(sizeof program / sizeof program[0]);
    if (!::QueryFullProcessImageNameW(process, 0, program, &length)) length = 0;
    const std::wstring folder = wide(parent_path(normalize(narrow(program))));
    // the symbol files beside the child's program alone: a symbol server would hold the build
    const DWORD before = g_help.options();
    (void)g_help.set_options(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_FAIL_CRITICAL_ERRORS | SYMOPT_NO_PROMPTS | SYMOPT_IGNORE_NT_SYMPATH);
    if (!g_help.begin(process, folder.c_str(), TRUE)) {
        out.error += (out.error.empty() ? "" : "; ") + std::string("the functions: the child's modules cannot be read (") + hex(::GetLastError()) + ")";
        (void)g_help.set_options(before);
        return out;
    }
    if (HANDLE all = ::CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0); all != INVALID_HANDLE_VALUE) {
        THREADENTRY32 entry{};
        entry.dwSize = sizeof entry;
        for (BOOL more = ::Thread32First(all, &entry); more; more = ::Thread32Next(all, &entry))
            if (entry.th32OwnerProcessID == pid) out.threads.push_back(thread_stack(process, entry.th32ThreadID));
        (void)::CloseHandle(all);
    }
    (void)g_help.end(process);
    (void)g_help.set_options(before);
    if (out.threads.empty() && out.error.empty()) out.error = "the child has no thread any more";
    return out;
}

}  // namespace jage::platform::detail
