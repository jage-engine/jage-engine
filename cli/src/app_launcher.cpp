// The program a person double-clicks: JAGE.app/Contents/MacOS/JAGE and JAGE.exe start the editor of the engine they carry (manual 01, "The engine as one zip").
#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <memory>
#include <string>
#include <string_view>
#include <utility>

#include "jage/core/version.hpp"
#include "jage/platform/start_window.hpp"
#include "start_picture.hpp"

namespace {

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

// The engine's own start window at the same place, drawn by the same code: the engine's takes over above it (manual 14, "The start window").
void show_picture(const std::wstring& here) {
    const std::wstring share = here + L"engine\\share\\jage";
    std::string path(static_cast<std::size_t>(::WideCharToMultiByte(CP_UTF8, 0, share.data(), static_cast<int>(share.size()), nullptr, 0, nullptr, nullptr)), '\0');
    (void)::WideCharToMultiByte(CP_UTF8, 0, share.data(), static_cast<int>(share.size()), path.data(), static_cast<int>(path.size()), nullptr, nullptr);
    jage::platform::StartWindowDesc desc;
    desc.title = std::string(jage::core::kProductName);
    desc.width = jage::editor::kStartPictureWidth;
    desc.height = jage::editor::kStartPictureHeight;
    desc.painter = std::make_unique<jage::editor::StartPicture>(jage::editor::start_picture_files(path), std::string(jage::core::version_name()));
    (void)jage::platform::open_start_window(std::move(desc));
    jage::platform::set_start_window_line(jage::editor::start_line(jage::editor::StartStep::Program, {}), 0);
}

struct Windows {
    DWORD process;
    bool start = false, other = false;  // its start window, and any window after it: the terms, a message or the editor
};

Windows windows_of(DWORD process) {
    Windows look{process};
    (void)::EnumWindows([](HWND window, LPARAM to) -> BOOL {
        Windows& looked = *reinterpret_cast<Windows*>(to);
        DWORD owner = 0;
        (void)::GetWindowThreadProcessId(window, &owner);
        if (owner != looked.process || ::IsWindowVisible(window) == FALSE) return TRUE;
        wchar_t kind[32] = {};
        (void)::GetClassNameW(window, kind, 32);
        (std::wstring_view(kind) == L"JageStartWindow" ? looked.start : looked.other) = true;  // start_window_win32.cpp
        return TRUE;
    }, reinterpret_cast<LPARAM>(&look));
    return look;
}

int start_with_picture(const std::wstring& here, Engine& engine) {
    show_picture(here);
    const HANDLE starter = ::CreateThread(nullptr, 0, &start_engine, &engine, 0, nullptr);
    if (starter == nullptr) (void)start_engine(&engine);
    const ULONGLONG shown = ::GetTickCount64();
    ULONGLONG since = shown;
    bool begun = false, slow = false, ended = false, late = false;
    Windows stands{0};
    while (!stands.other && !ended && !late) {
        ::Sleep(20);
        const ULONGLONG now = ::GetTickCount64();
        if (!slow && now - shown > 3000) {
            slow = true;
            jage::platform::set_start_window_line("Starting " + std::string(jage::core::kProductName) + ". The first start can take a minute.", 0);
        }
        if (!begun && (starter == nullptr || ::WaitForSingleObject(starter, 0) == WAIT_OBJECT_0)) {
            begun = true;
            since = now;
        }
        if (begun && engine.runs) stands = windows_of(engine.started.dwProcessId);
        if (stands.start) jage::platform::close_start_window();  // the engine's stands in its place; this program still waits for what comes after it
        ended = begun && !stands.other && (!engine.runs || ::WaitForSingleObject(engine.started.hProcess, 0) == WAIT_OBJECT_0);
        late = !stands.start && now - since > kPatienceMs;
    }
    jage::platform::close_start_window();
    if (stands.other) return 0;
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

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR given, int) {
    std::wstring here(32768, L'\0');
    here.resize(::GetModuleFileNameW(nullptr, here.data(), static_cast<DWORD>(here.size())));
    here.resize(here.find_last_of(L'\\') + 1);
    Engine engine;
    engine.program = here + L"engine\\bin\\jage.exe";
    engine.line = L"\"" + engine.program + L"\" editor";
    if (given == nullptr || *given == L'\0') return start_with_picture(here, engine);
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
