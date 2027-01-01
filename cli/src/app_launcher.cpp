// The program a person double-clicks: JAGE.app/Contents/MacOS/JAGE and JAGE.exe start the editor of the engine they carry (manual 01, "The engine as one zip").
#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <string>

namespace {

constexpr wchar_t kPicture[] = L"JageStartPicture";
constexpr ULONGLONG kPatienceMs = 120'000;

struct Engine {
    std::wstring program, line;
    PROCESS_INFORMATION started{};
    bool runs = false;
};

// Windows returns from it only when it has read the engine's program, which takes long for a file it has never seen.
DWORD WINAPI start_engine(LPVOID to) {
    Engine& engine = *static_cast<Engine*>(to);
    STARTUPINFOW info{};
    info.cb = sizeof(info);
    engine.runs = ::CreateProcessW(engine.program.c_str(), engine.line.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &info, &engine.started) != 0;
    if (engine.runs) (void)::AllowSetForegroundWindow(engine.started.dwProcessId);
    return 0;
}

int tell(const std::wstring& text) {
    (void)::MessageBoxW(nullptr, text.c_str(), L"JAGE", MB_OK | MB_ICONERROR | MB_SETFOREGROUND);
    return 2;
}

int not_started(const Engine& engine) {
    return tell(L"JAGE cannot start " + engine.program + L".\n\nKeep JAGE.exe and the folder engine together. If the folder is there, unpack the zip once more.");
}

LRESULT CALLBACK picture_proc(HWND window, UINT message, WPARAM w, LPARAM l) {
    if (message != WM_PAINT) return ::DefWindowProcW(window, message, w, l);
    const auto px = [dpi = static_cast<int>(::GetDpiForWindow(window))](int points) { return ::MulDiv(points, dpi, 96); };
    PAINTSTRUCT paint{};
    const HDC dc = ::BeginPaint(window, &paint);
    RECT area{};
    (void)::GetClientRect(window, &area);
    const int mark = px(96);
    const HANDLE icon = ::LoadImageW(::GetModuleHandleW(nullptr), MAKEINTRESOURCEW(1), IMAGE_ICON, mark, mark, LR_DEFAULTCOLOR);
    if (icon != nullptr) {
        (void)::DrawIconEx(dc, (area.right - mark) / 2, px(28), static_cast<HICON>(icon), mark, mark, 0, nullptr, DI_NORMAL);
        (void)::DestroyIcon(static_cast<HICON>(icon));
    }
    const HFONT font = ::CreateFontW(-px(16), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
    const HGDIOBJ before = ::SelectObject(dc, font);
    (void)::SetBkMode(dc, TRANSPARENT);
    (void)::SetTextColor(dc, RGB(0xd8, 0xdc, 0xe2));
    wchar_t text[128] = {};
    const int length = ::GetWindowTextW(window, text, 128);
    RECT below{px(16), px(140), area.right - px(16), area.bottom};
    (void)::DrawTextW(dc, text, length, &below, DT_CENTER | DT_NOPREFIX);
    (void)::SelectObject(dc, before);
    (void)::DeleteObject(font);
    (void)::EndPaint(window, &paint);
    return 0;
}

HWND show_picture(HINSTANCE self) {
    (void)::SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    WNDCLASSW kind{};
    kind.lpfnWndProc = &picture_proc;
    kind.hInstance = self;
    kind.hIcon = ::LoadIconW(self, MAKEINTRESOURCEW(1));
    kind.hCursor = ::LoadCursorW(nullptr, MAKEINTRESOURCEW(32650));  // IDC_APPSTARTING, which is a narrow string without UNICODE
    kind.hbrBackground = ::CreateSolidBrush(RGB(0x1b, 0x1e, 0x22));
    kind.lpszClassName = kPicture;
    if (::RegisterClassW(&kind) == 0) return nullptr;
    const int dpi = static_cast<int>(::GetDpiForSystem()), width = ::MulDiv(360, dpi, 96), height = ::MulDiv(200, dpi, 96);
    const HWND picture = ::CreateWindowExW(WS_EX_APPWINDOW, kPicture, L"JAGE is starting", WS_POPUP, (::GetSystemMetrics(SM_CXSCREEN) - width) / 2,
                                           (::GetSystemMetrics(SM_CYSCREEN) - height) / 2, width, height, nullptr, nullptr, self, nullptr);
    if (picture == nullptr) return nullptr;
    (void)::ShowWindow(picture, SW_SHOWNORMAL);
    (void)::UpdateWindow(picture);
    return picture;
}

HWND first_window(DWORD process) {
    struct Look { DWORD process; HWND found; } look{process, nullptr};
    (void)::EnumWindows([](HWND window, LPARAM to) -> BOOL {
        Look& looked = *reinterpret_cast<Look*>(to);
        DWORD owner = 0;
        (void)::GetWindowThreadProcessId(window, &owner);
        if (owner != looked.process || ::IsWindowVisible(window) == FALSE) return TRUE;
        looked.found = window;
        return FALSE;
    }, reinterpret_cast<LPARAM>(&look));
    return look.found;
}

int start_with_picture(HINSTANCE self, Engine& engine) {
    const HWND picture = show_picture(self);
    const HANDLE starter = ::CreateThread(nullptr, 0, &start_engine, &engine, 0, nullptr);
    if (starter == nullptr) (void)start_engine(&engine);
    const ULONGLONG shown = ::GetTickCount64();
    ULONGLONG since = shown;
    bool begun = false, slow = false, ended = false, late = false;
    HWND window = nullptr;
    while (window == nullptr && !ended && !late) {
        (void)::MsgWaitForMultipleObjects(0, nullptr, FALSE, 100, QS_ALLINPUT);
        for (MSG message{}; ::PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE) != 0;) (void)::DispatchMessageW(&message);
        const ULONGLONG now = ::GetTickCount64();
        if (!slow && now - shown > 3000) {
            slow = true;
            (void)::SetWindowTextW(picture, L"JAGE is starting.\nThe first start can take a minute.");
            (void)::InvalidateRect(picture, nullptr, TRUE);
        }
        if (!begun && (starter == nullptr || ::WaitForSingleObject(starter, 0) == WAIT_OBJECT_0)) {
            begun = true;
            since = now;
        }
        if (begun && engine.runs) window = first_window(engine.started.dwProcessId);
        ended = begun && window == nullptr && (!engine.runs || ::WaitForSingleObject(engine.started.hProcess, 0) == WAIT_OBJECT_0);
        late = now - since > kPatienceMs;
    }
    if (window != nullptr && ::GetForegroundWindow() == picture) (void)::SetForegroundWindow(window);
    if (picture != nullptr) (void)::DestroyWindow(picture);
    if (window != nullptr) return 0;
    if (!ended) {
        const int told = tell(L"JAGE has shown no window for two minutes. It may still come.\n\nIf it does not, end jage.exe in the Task Manager and start JAGE once more.");
        if (starter != nullptr) (void)::WaitForSingleObject(starter, INFINITE);  // the end of this process would end the start with it
        return told;
    }
    if (!engine.runs) return not_started(engine);
    DWORD code = 0;
    (void)::GetExitCodeProcess(engine.started.hProcess, &code);
    if (code == 0) return 0;
    return tell(L"JAGE ended before it showed a window (code " + std::to_wstring(code) + L").\n\nStart it once more. If it ends again, unpack the zip once more into a new folder. What JAGE wrote before lies in %APPDATA%\\JAGE\\logs.");
}

}  // namespace

int WINAPI wWinMain(HINSTANCE self, HINSTANCE, PWSTR given, int) {
    std::wstring here(32768, L'\0');
    here.resize(::GetModuleFileNameW(nullptr, here.data(), static_cast<DWORD>(here.size())));
    here.resize(here.find_last_of(L'\\') + 1);
    Engine engine;
    engine.program = here + L"engine\\bin\\jage.exe";
    engine.line = L"\"" + engine.program + L"\" editor";
    if (given == nullptr || *given == L'\0') return start_with_picture(self, engine);
    engine.line += L" " + std::wstring(given);
    (void)start_engine(&engine);
    if (!engine.runs) return not_started(engine);
    DWORD code = 0;  // a script that passes arguments wants the result
    ::WaitForSingleObject(engine.started.hProcess, INFINITE);
    ::GetExitCodeProcess(engine.started.hProcess, &code);
    return static_cast<int>(code);
}
#else
#include <mach-o/dyld.h>
#include <sys/stat.h>
#include <unistd.h>

#include <climits>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>
#include <vector>

namespace {

// An option or a command's name, never what the Finder gives a program or a project or file to open.
bool for_command_line(std::string_view first) {
    if (first.starts_with("-psn_") || first.empty() || first == "." || first == "..") return false;
    if (first.starts_with('-')) return true;
    if (first.find('/') != std::string_view::npos) return false;
    struct stat found{};
    const std::string path(first);
    if (::stat(path.c_str(), &found) != 0) return true;
    return S_ISDIR(found.st_mode) && ::access((path + "/project.json").c_str(), F_OK) != 0;
}

}  // namespace

int main(int argc, char** argv) {
    char raw[PATH_MAX], real[PATH_MAX];
    std::uint32_t size = sizeof(raw);
    if (_NSGetExecutablePath(raw, &size) != 0 || ::realpath(raw, real) == nullptr) return 2;
    std::string contents(real);
    for (int up = 0; up < 2; ++up) contents.resize(contents.rfind('/'));
    std::string program = contents + "/Resources/engine/bin/jage", editor = "editor";
    std::vector<char*> args{program.data()};
    if (argc < 2 || !for_command_line(argv[1])) args.push_back(editor.data());
    for (int i = 1; i < argc; ++i) args.push_back(argv[i]);
    args.push_back(nullptr);
    ::execv(program.c_str(), args.data());
    std::perror(program.c_str());
    return 2;
}
#endif
