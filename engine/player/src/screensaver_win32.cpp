// The screensaver's settings dialog on Windows (/c): quality, sound and interaction, from a template made in memory.
#include "jage/player/screensaver.hpp"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace jage::player::screensaver {
namespace {
constexpr int kQuality = 100, kSound = 101, kInteraction = 102;
constexpr WORD kButton = 0x0080, kStatic = 0x0082, kCombo = 0x0085;

class Template {
public:
    void align() { while (bytes_.size() % 4 != 0) bytes_.push_back(0); }
    void word(WORD w) { bytes_.push_back(static_cast<std::uint8_t>(w & 0xff)); bytes_.push_back(static_cast<std::uint8_t>(w >> 8)); }
    void dword(DWORD d) { word(static_cast<WORD>(d & 0xffff)); word(static_cast<WORD>(d >> 16)); }
    void text(std::wstring_view s) { for (const wchar_t c : s) word(static_cast<WORD>(c)); word(0); }
    void item(DWORD style, short x, short y, short cx, short cy, WORD id, WORD kind, std::wstring_view title) {
        align();
        dword(style | static_cast<DWORD>(WS_CHILD | WS_VISIBLE));
        dword(0);
        word(static_cast<WORD>(x)); word(static_cast<WORD>(y)); word(static_cast<WORD>(cx)); word(static_cast<WORD>(cy));
        word(id);
        word(0xffff); word(kind);
        text(title);
        word(0);
    }
    const DLGTEMPLATE* get() const { return reinterpret_cast<const DLGTEMPLATE*>(bytes_.data()); }
    std::vector<std::uint8_t> bytes_;
};

std::wstring wide(std::string_view s) {
    if (s.empty()) return {};
    const int n = ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring out(static_cast<std::size_t>(n), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

INT_PTR CALLBACK dialog_proc(HWND dlg, UINT msg, WPARAM wp, LPARAM lp) {
    auto* s = reinterpret_cast<Settings*>(::GetWindowLongPtrW(dlg, DWLP_USER));
    switch (msg) {
        case WM_INITDIALOG: {
            ::SetWindowLongPtrW(dlg, DWLP_USER, lp);
            s = reinterpret_cast<Settings*>(lp);
            const HWND combo = ::GetDlgItem(dlg, kQuality);
            const wchar_t* names[] = {L"Low", L"Medium", L"High"};
            for (std::size_t i = 0; i < 3; ++i) {
                ::SendMessageW(combo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(names[i]));
                if (s->quality == kQualities[i]) ::SendMessageW(combo, CB_SETCURSEL, static_cast<WPARAM>(i), 0);
            }
            ::CheckDlgButton(dlg, kSound, s->sound ? BST_CHECKED : BST_UNCHECKED);
            ::CheckDlgButton(dlg, kInteraction, s->interaction ? BST_CHECKED : BST_UNCHECKED);
            return TRUE;
        }
        case WM_COMMAND:
            if (LOWORD(wp) == IDOK && s != nullptr) {
                const LRESULT pick = ::SendMessageW(::GetDlgItem(dlg, kQuality), CB_GETCURSEL, 0, 0);
                if (pick >= 0 && pick < 3) s->quality = std::string(kQualities[static_cast<std::size_t>(pick)]);
                s->sound = ::IsDlgButtonChecked(dlg, kSound) == BST_CHECKED;
                s->interaction = ::IsDlgButtonChecked(dlg, kInteraction) == BST_CHECKED;
                ::EndDialog(dlg, IDOK);
                return TRUE;
            }
            if (LOWORD(wp) == IDCANCEL) { ::EndDialog(dlg, IDCANCEL); return TRUE; }
            break;
        default: break;
    }
    return FALSE;
}
}  // namespace

bool settings_dialog(std::string_view title, Settings& settings, void* parent) {
    Template t;
    t.dword(static_cast<DWORD>(DS_MODALFRAME | DS_CENTER | DS_SETFONT | WS_POPUP | WS_CAPTION | WS_SYSMENU));
    t.dword(0);
    t.word(6);
    t.word(0); t.word(0); t.word(190); t.word(92);
    t.word(0);
    t.word(0);
    t.text(wide(title) + L" settings");
    t.word(9);
    t.text(L"Segoe UI");
    t.item(static_cast<DWORD>(SS_LEFT), 10, 12, 60, 10, 0xffff, kStatic, L"Quality");
    t.item(static_cast<DWORD>(CBS_DROPDOWNLIST | WS_TABSTOP | WS_VSCROLL), 74, 10, 106, 60, kQuality, kCombo, L"");
    t.item(static_cast<DWORD>(BS_AUTOCHECKBOX | WS_TABSTOP), 10, 32, 170, 12, kSound, kButton, L"Play sound");
    t.item(static_cast<DWORD>(BS_AUTOCHECKBOX | WS_TABSTOP), 10, 48, 170, 12, kInteraction, kButton, L"React to the mouse");
    t.item(static_cast<DWORD>(BS_DEFPUSHBUTTON | WS_TABSTOP), 74, 70, 50, 14, IDOK, kButton, L"OK");
    t.item(static_cast<DWORD>(BS_PUSHBUTTON | WS_TABSTOP), 130, 70, 50, 14, IDCANCEL, kButton, L"Cancel");
    Settings edited = settings;
    const INT_PTR answer = ::DialogBoxIndirectParamW(::GetModuleHandleW(nullptr), t.get(), static_cast<HWND>(parent), &dialog_proc, reinterpret_cast<LPARAM>(&edited));
    if (answer != IDOK) return false;
    settings = edited;
    return true;
}

}  // namespace jage::player::screensaver
