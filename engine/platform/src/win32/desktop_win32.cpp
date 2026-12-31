// Windows backend of desktop.hpp: the Recycle Bin, Explorer and the programs for text through the Shell, files dragged in through an OLE drop target and out as an OLE drag.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <ole2.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <shobjidl.h>

#include <atomic>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "jage/platform/backend.hpp"
#include "jage/platform/desktop.hpp"
#include "jage/platform/thread.hpp"

namespace jage::platform {
namespace {

std::wstring wide(std::string_view s) {
    const int n = ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<std::size_t>(n > 0 ? n : 0), L'\0');
    if (n > 0) ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}
std::wstring native(std::string_view path) {
    std::wstring w = wide(path);
    for (wchar_t& c : w) if (c == L'/') c = L'\\';
    return w;
}
std::string narrow(const std::wstring& w) {
    const int n = ::WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<std::size_t>(n > 0 ? n : 0), '\0');
    if (n > 0) ::WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    for (char& c : s) if (c == '\\') c = '/';
    return s;
}
HWND handle(WindowId id) noexcept { return static_cast<HWND>(native_surface(id).layer_or_hwnd); }
std::atomic<bool> g_dragging_out{false};  // this program's own files are on their way out: its windows take none of them

class DropTarget final : public IDropTarget {
public:
    explicit DropTarget(WindowId id) : id_(id) {}
    ~DropTarget() = default;
    std::atomic<bool> accepts{false};
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (iid != __uuidof(IUnknown) && iid != __uuidof(IDropTarget)) { *out = nullptr; return E_NOINTERFACE; }
        *out = static_cast<IDropTarget*>(this);
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++count_; }
    ULONG STDMETHODCALLTYPE Release() override { const ULONG left = --count_; if (left == 0) delete this; return left; }
    HRESULT STDMETHODCALLTYPE DragEnter(IDataObject* data, DWORD keys, POINTL at, DWORD* effect) override {
        files_ = !g_dragging_out && read(data);
        if (!files_) { *effect = DROPEFFECT_NONE; return S_OK; }
        return DragOver(keys, at, effect);
    }
    HRESULT STDMETHODCALLTYPE DragOver(DWORD keys, POINTL at, DWORD* effect) override {
        if (!files_) { *effect = DROPEFFECT_NONE; return S_OK; }
        send(EventType::FileDragMove, keys, at);
        *effect = accepts ? DROPEFFECT_COPY : DROPEFFECT_NONE;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE DragLeave() override {
        if (files_) { Event e; e.type = EventType::FileDragLeave; e.window = id_; backend::queue_event(e); }
        files_ = false;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Drop(IDataObject* data, DWORD keys, POINTL at, DWORD* effect) override {
        *effect = DROPEFFECT_NONE;
        if (!read(data)) return S_OK;
        send(EventType::FileDrop, keys, at);
        files_ = false;
        *effect = DROPEFFECT_COPY;
        return S_OK;
    }

private:
    static bool read(IDataObject* data) {
        FORMATETC format{CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
        STGMEDIUM medium{};
        if (data == nullptr || FAILED(data->GetData(&format, &medium))) return false;
        const HDROP drop = static_cast<HDROP>(medium.hGlobal);
        std::vector<std::string> files;
        for (UINT i = 0, n = ::DragQueryFileW(drop, 0xFFFFFFFFu, nullptr, 0); i < n; ++i) {
            std::wstring path(::DragQueryFileW(drop, i, nullptr, 0) + 1u, L'\0');
            path.resize(::DragQueryFileW(drop, i, path.data(), static_cast<UINT>(path.size())));
            files.push_back(narrow(path));
        }
        ::ReleaseStgMedium(&medium);
        const bool any = !files.empty();
        set_dragged_files(std::move(files));
        return any;
    }
    void send(EventType type, DWORD keys, POINTL at) const {
        POINT p{at.x, at.y};
        ::ScreenToClient(handle(id_), &p);
        const float scale = dpi_scale(id_);
        Event e;
        e.type = type;
        e.window = id_;
        e.x = static_cast<float>(p.x) / scale;
        e.y = static_cast<float>(p.y) / scale;
        e.mods.shift = (keys & MK_SHIFT) != 0;
        e.mods.control = (keys & MK_CONTROL) != 0;
        backend::queue_event(e);
    }
    WindowId id_;
    std::atomic<ULONG> count_{1};
    bool files_ = false;
};

std::unordered_map<WindowId, DropTarget*>& targets() { static std::unordered_map<WindowId, DropTarget*> t; return t; }

// The source's side of a drag of files out: Escape ends it, the left button's release drops.
class DropSource final : public IDropSource {
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (iid != __uuidof(IUnknown) && iid != __uuidof(IDropSource)) { *out = nullptr; return E_NOINTERFACE; }
        *out = static_cast<IDropSource*>(this);
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return 1; }  // lives on the stack of the one call
    ULONG STDMETHODCALLTYPE Release() override { return 1; }
    HRESULT STDMETHODCALLTYPE QueryContinueDrag(BOOL escape, DWORD keys) override { return escape != FALSE ? DRAGDROP_S_CANCEL : (keys & MK_LBUTTON) == 0 ? DRAGDROP_S_DROP : S_OK; }
    HRESULT STDMETHODCALLTYPE GiveFeedback(DWORD) override { return DRAGDROP_S_USEDEFAULTCURSORS; }
};
// BHID_DataObject, spelled out so that no library of GUIDs is linked for it.
constexpr GUID kDataObjectOfItems{0xB8C0BD9F, 0xED24, 0x455C, {0x83, 0xE6, 0xD5, 0x39, 0x0C, 0x4F, 0xE8, 0xC4}};

}  // namespace

namespace {
// Refuses the deletion as soon as the shell says an item would not go to the Recycle Bin.
class RecycleOnly final : public IFileOperationProgressSink {
public:
    explicit RecycleOnly(std::wstring item) : path(std::move(item)) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (iid != __uuidof(IUnknown) && iid != __uuidof(IFileOperationProgressSink)) { *out = nullptr; return E_NOINTERFACE; }
        *out = static_cast<IFileOperationProgressSink*>(this);
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return 1; }  // lives on the stack of the one call
    ULONG STDMETHODCALLTYPE Release() override { return 1; }
    HRESULT STDMETHODCALLTYPE StartOperations() override { return S_OK; }
    HRESULT STDMETHODCALLTYPE FinishOperations(HRESULT) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PreRenameItem(DWORD, IShellItem*, LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PostRenameItem(DWORD, IShellItem*, LPCWSTR, HRESULT, IShellItem*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PreMoveItem(DWORD, IShellItem*, IShellItem*, LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PostMoveItem(DWORD, IShellItem*, IShellItem*, LPCWSTR, HRESULT, IShellItem*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PreCopyItem(DWORD, IShellItem*, IShellItem*, LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PostCopyItem(DWORD, IShellItem*, IShellItem*, LPCWSTR, HRESULT, IShellItem*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PreDeleteItem(DWORD flags, IShellItem*) override { if ((flags & TSF_DELETE_RECYCLE_IF_POSSIBLE) != 0) return S_OK; refused = true; return E_ABORT; }
    HRESULT STDMETHODCALLTYPE PostDeleteItem(DWORD, IShellItem* item, HRESULT, IShellItem* bin) override {
        // a folder's content goes with it and has no place of its own there
        PWSTR name = nullptr;
        if (bin == nullptr && (item == nullptr || FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &name)) || ::CompareStringOrdinal(name, -1, path.c_str(), -1, TRUE) == CSTR_EQUAL)) refused = true;
        if (name != nullptr) ::CoTaskMemFree(name);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE PreNewItem(DWORD, IShellItem*, LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PostNewItem(DWORD, IShellItem*, LPCWSTR, LPCWSTR, DWORD, HRESULT, IShellItem*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE UpdateProgress(UINT, UINT) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE ResetTimer() override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PauseTimer() override { return S_OK; }
    HRESULT STDMETHODCALLTYPE ResumeTimer() override { return S_OK; }
    const std::wstring path;
    bool refused = false;
};
// Only a fixed drive has a Recycle Bin: a network, USB or memory drive deletes for good.
bool has_bin(const std::wstring& path) {
    wchar_t root[MAX_PATH + 1]{};
    return ::GetVolumePathNameW(path.c_str(), root, MAX_PATH) != 0 && ::GetDriveTypeW(root) == DRIVE_FIXED;
}
}  // namespace
namespace backend {
namespace {
struct Recycle { std::wstring file; bool ok = false; };
void recycle(void* user) {
    Recycle& job = *static_cast<Recycle*>(user);
    const std::wstring& file = job.file;
    const HRESULT com = ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    IFileOperation* run = nullptr;
    IShellItem* item = nullptr;
    RecycleOnly sink(file);
    BOOL aborted = FALSE;
    HRESULT hr = ::CoCreateInstance(__uuidof(FileOperation), nullptr, CLSCTX_ALL, __uuidof(IFileOperation), reinterpret_cast<void**>(&run));
    if (SUCCEEDED(hr)) hr = run->SetOperationFlags(FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_SILENT | FOF_NOERRORUI | FOFX_RECYCLEONDELETE | FOFX_EARLYFAILURE);
    if (SUCCEEDED(hr)) hr = ::SHCreateItemFromParsingName(file.c_str(), nullptr, __uuidof(IShellItem), reinterpret_cast<void**>(&item));
    if (SUCCEEDED(hr)) hr = run->DeleteItem(item, &sink);
    if (SUCCEEDED(hr)) hr = run->PerformOperations();
    if (SUCCEEDED(hr)) hr = run->GetAnyOperationsAborted(&aborted);
    if (item != nullptr) item->Release();
    if (run != nullptr) run->Release();
    if (SUCCEEDED(com)) ::CoUninitialize();
    job.ok = SUCCEEDED(hr) && aborted == FALSE && !sink.refused;
}
}  // namespace
bool native_trash(std::string_view path, std::string*, std::string& error) {
    Recycle job;
    job.file = native(path);
    if (!has_bin(job.file)) { error = "this drive has no Recycle Bin"; return false; }
    // the shell's file operation needs an apartment of its own, whatever the caller's thread has
    ThreadHandle thread;
    if (!start_thread_with_stack(ThreadKind::Work, std::size_t{1} << 20, &recycle, &job, thread)) { error = "no thread for the Recycle Bin"; return false; }
    join_thread(thread);
    if (!job.ok) error = "the Recycle Bin refused " + std::string(path);
    return job.ok;
}
bool native_reveal(std::string_view path, std::string& error) {
    const std::wstring args = L"/select,\"" + native(path) + L"\"";
    if (reinterpret_cast<INT_PTR>(::ShellExecuteW(nullptr, L"open", L"explorer.exe", args.c_str(), nullptr, SW_SHOWNORMAL)) > 32) return true;
    error = "Explorer did not open " + std::string(path);
    return false;
}
bool native_open_text(std::string_view path, bool text_editor, std::string& program) {
    const std::wstring file = native(path);
    const auto shell = [](const wchar_t* verb, const std::wstring& what, const wchar_t* args) {
        return reinterpret_cast<INT_PTR>(::ShellExecuteW(nullptr, verb, what.c_str(), args, nullptr, SW_SHOWNORMAL)) > 32;
    };
    if (!text_editor) {
        const std::size_t dot = file.find_last_of(L".\\");
        wchar_t name[256]{};
        DWORD size = 256;
        // a type without a program has no name; without IGNOREUNKNOWN the shell names its "How do you want to open this?"
        if (dot != std::wstring::npos && file[dot] == L'.' && SUCCEEDED(::AssocQueryStringW(ASSOCF_INIT_IGNOREUNKNOWN, ASSOCSTR_FRIENDLYAPPNAME, file.c_str() + dot, L"open", name, &size)))
            program = narrow(name);
        return shell(L"open", file, nullptr);
    }
    wchar_t folder[MAX_PATH + 1]{};
    const UINT n = ::GetSystemDirectoryW(folder, MAX_PATH);
    const std::wstring quoted = L"\"" + file + L"\"";
    if (n > 0 && n < MAX_PATH && shell(L"open", std::wstring(folder) + L"\\notepad.exe", quoted.c_str())) { program = "Notepad"; return true; }
    program = "the program you choose";
    return shell(L"openas", file, nullptr);
}
bool native_drag_files_out(WindowId window, const std::vector<std::string>& files, std::string& error) {
    const HWND hwnd = handle(window);
    if (hwnd == nullptr) { error = "no window"; return false; }
    // without the held button the drag would drop at once, wherever the pointer is
    if ((::GetAsyncKeyState(::GetSystemMetrics(SM_SWAPBUTTON) != 0 ? VK_RBUTTON : VK_LBUTTON) & 0x8000) == 0) { error = "the left button is not held"; return false; }
    if (FAILED(::OleInitialize(nullptr))) { error = "OLE does not start on this thread"; return false; }
    std::vector<PIDLIST_ABSOLUTE> ids;
    HRESULT hr = S_OK;
    for (const std::string& f : files) {
        PIDLIST_ABSOLUTE id = nullptr;
        hr = ::SHParseDisplayName(native(f).c_str(), nullptr, &id, 0, nullptr);
        if (FAILED(hr)) { error = "the shell does not know " + f; break; }
        ids.push_back(id);
    }
    IShellItemArray* items = nullptr;
    IDataObject* data = nullptr;
    std::vector<PCIDLIST_ABSOLUTE> listed(ids.begin(), ids.end());
    if (SUCCEEDED(hr)) hr = ::SHCreateShellItemArrayFromIDLists(static_cast<UINT>(listed.size()), listed.data(), &items);
    if (SUCCEEDED(hr)) hr = items->BindToHandler(nullptr, kDataObjectOfItems, __uuidof(IDataObject), reinterpret_cast<void**>(&data));
    if (SUCCEEDED(hr)) {
        DropSource source;
        DWORD effect = DROPEFFECT_NONE;
        g_dragging_out = true;
        hr = ::DoDragDrop(data, &source, DROPEFFECT_COPY, &effect);
        g_dragging_out = false;
        // the drag took the button's release: the window hears of it as of any other
        POINT p{};
        ::GetCursorPos(&p);
        ::ScreenToClient(hwnd, &p);
        ::PostMessageW(hwnd, WM_LBUTTONUP, 0, MAKELPARAM(p.x, p.y));
    }
    if (data != nullptr) data->Release();
    if (items != nullptr) items->Release();
    for (const PIDLIST_ABSOLUTE id : ids) ::ILFree(id);
    ::OleUninitialize();
    if (FAILED(hr) && error.empty()) error = "the system did not begin the drag";
    return SUCCEEDED(hr);
}
}  // namespace backend
std::string_view file_manager_name() noexcept { return "Explorer"; }

void set_file_drops(WindowId window, FileDrops mode) {
    const auto it = targets().find(window);
    const HWND hwnd = handle(window);
    if (mode == FileDrops::Off || hwnd == nullptr) {
        if (it == targets().end()) return;
        if (hwnd != nullptr) (void)::RevokeDragDrop(hwnd);
        it->second->Release();
        targets().erase(it);
        return;
    }
    if (it != targets().end()) { it->second->accepts = mode == FileDrops::Accept; return; }
    if (FAILED(::OleInitialize(nullptr))) return;
    auto* target = new DropTarget(window);
    target->accepts = mode == FileDrops::Accept;
    if (FAILED(::RegisterDragDrop(hwnd, target))) { target->Release(); return; }
    targets().emplace(window, target);
}

bool window_to_screen(WindowId window, float& x, float& y) {
    const HWND hwnd = handle(window);
    if (hwnd == nullptr) return false;
    const float scale = dpi_scale(window);
    POINT p{static_cast<LONG>(x * scale), static_cast<LONG>(y * scale)};
    ::ClientToScreen(hwnd, &p);
    x = static_cast<float>(p.x);
    y = static_cast<float>(p.y);
    return true;
}
bool screen_to_window(WindowId window, float& x, float& y) {
    const HWND hwnd = handle(window);
    if (hwnd == nullptr) return false;
    POINT p{static_cast<LONG>(x), static_cast<LONG>(y)};
    ::ScreenToClient(hwnd, &p);
    x = static_cast<float>(p.x) / dpi_scale(window);
    y = static_cast<float>(p.y) / dpi_scale(window);
    return true;
}

}  // namespace jage::platform
