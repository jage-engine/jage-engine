#include "jage/platform/system_font.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <string>

namespace jage::platform {
namespace {

std::string narrow(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<std::size_t>(n > 0 ? n : 0), '\0');
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), out.data(), n, nullptr, nullptr);
    return out;
}

// The file the font registry names for "<face> (TrueType)", per user first, then the machine's, as a full path.
std::wstring registered_file(const std::wstring& face) {
    const std::wstring value = face + L" (TrueType)";
    for (HKEY root : {HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE}) {
        wchar_t data[MAX_PATH] = {};
        DWORD size = static_cast<DWORD>(sizeof data);
        if (RegGetValueW(root, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\Fonts", value.c_str(), RRF_RT_REG_SZ, nullptr, data, &size) != ERROR_SUCCESS) continue;
        std::wstring file(data);
        if (file.find(L'\\') != std::wstring::npos || file.find(L'/') != std::wstring::npos) return file;
        wchar_t windows[MAX_PATH] = {};
        const UINT n = GetWindowsDirectoryW(windows, MAX_PATH);
        if (n == 0 || n >= MAX_PATH) return {};
        return std::wstring(windows) + L"\\Fonts\\" + file;
    }
    return {};
}

}  // namespace

bool system_ui_font(SystemFont& out) {
    out = SystemFont{};
    NONCLIENTMETRICSW metrics{};
    metrics.cbSize = static_cast<UINT>(sizeof metrics);
    if (!SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, metrics.cbSize, &metrics, 0)) return false;
    const std::wstring face(metrics.lfMessageFont.lfFaceName);
    const std::wstring regular = registered_file(face);
    if (regular.empty() || GetFileAttributesW(regular.c_str()) == INVALID_FILE_ATTRIBUTES) return false;
    out.family = narrow(face);
    out.regular = narrow(regular);
    const std::wstring bold = registered_file(face + L" Bold");
    if (!bold.empty() && bold != regular && GetFileAttributesW(bold.c_str()) != INVALID_FILE_ATTRIBUTES) out.bold = narrow(bold);
    return true;
}

}  // namespace jage::platform
