#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <string>

#include "jage/platform/library.hpp"
#include "jage/platform/confine.hpp"

namespace jage::platform {
namespace {

std::wstring wide(std::string_view s) {
    const int n = ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<std::size_t>(n), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

std::string system_message(DWORD code, std::string_view name) {
    wchar_t* text = nullptr;
    const DWORD n = ::FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, code, 0,
                                     reinterpret_cast<wchar_t*>(&text), 0, nullptr);
    std::string out;
    if (n != 0 && text != nullptr) {
        const int bytes = ::WideCharToMultiByte(CP_UTF8, 0, text, static_cast<int>(n), nullptr, 0, nullptr, nullptr);
        out.resize(static_cast<std::size_t>(bytes));
        ::WideCharToMultiByte(CP_UTF8, 0, text, static_cast<int>(n), out.data(), bytes, nullptr, nullptr);
    }
    if (text != nullptr) ::LocalFree(text);
    while (!out.empty() && (out.back() == '\r' || out.back() == '\n' || out.back() == ' ' || out.back() == '.')) out.pop_back();
    // the system's texts name the file as %1
    for (std::size_t at = out.find("%1"); at != std::string::npos; at = out.find("%1", at + name.size())) out.replace(at, 2, name);
    return out;
}

}  // namespace

bool Library::open(std::string_view path, std::string& error) {
    close();
    if (detail::refused_library(path, error)) return false;
    std::wstring w = wide(path);
    for (wchar_t& c : w)
        if (c == L'/') c = L'\\';
    // a file the engine did not build may be no image at all: the load fails with an error, never with the system's box
    DWORD previous = 0;
    const bool quiet = ::SetThreadErrorMode(SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX, &previous) != 0;
    HMODULE m = ::LoadLibraryExW(w.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    const DWORD code = ::GetLastError();
    if (quiet) (void)::SetThreadErrorMode(previous, nullptr);
    if (m == nullptr) {
        const std::size_t slash = path.find_last_of("/\\");
        const std::string why = system_message(code, slash == std::string_view::npos ? path : path.substr(slash + 1));
        error = "cannot load " + std::string(path) + ": " + (why.empty() ? std::string("the system gives no reason") : why) + " (error " + std::to_string(code) + ")";
        return false;
    }
    handle_ = m;
    return true;
}

void* Library::symbol(const char* name) const noexcept JAGE_LIFETIMEBOUND {
    return handle_ != nullptr ? reinterpret_cast<void*>(::GetProcAddress(static_cast<HMODULE>(handle_), name)) : nullptr;
}

void Library::close() noexcept {
    if (handle_ != nullptr) ::FreeLibrary(static_cast<HMODULE>(handle_));
    handle_ = nullptr;
}

std::string shared_library_name(std::string_view name) { return std::string(name) + ".dll"; }

void detail::leave_working_folder_out() noexcept { (void)::SetDllDirectoryW(L""); }

}  // namespace jage::platform
