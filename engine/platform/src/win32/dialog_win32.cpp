// Win32 dialogs: the Shell common item dialogs for files and folders, MessageBoxW, the touch and haptics capability queries.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shobjidl.h>

#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "jage/platform/backend.hpp"
#include "jage/platform/termination.hpp"

namespace jage::platform::backend {
namespace {

std::wstring wide(std::string_view s) {
    const int n = ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<std::size_t>(n > 0 ? n : 0), L'\0');
    if (n > 0) ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

std::string narrow(const wchar_t* w) {
    const int n = ::WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<std::size_t>(n > 1 ? n - 1 : 0), '\0');
    if (n > 1) ::WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), n, nullptr, nullptr);
    for (char& c : s) if (c == '\\') c = '/';
    return s;
}

// COM for the calling thread; released with the object when the dialog is done.
struct ComScope {
    HRESULT hr;
    ComScope() : hr(::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE)) {}
    ~ComScope() { if (SUCCEEDED(hr)) ::CoUninitialize(); }
    ComScope(const ComScope&) = delete;
    ComScope& operator=(const ComScope&) = delete;
    [[nodiscard]] bool usable() const { return SUCCEEDED(hr) || hr == RPC_E_CHANGED_MODE; }
};

template <typename T>
struct ComPtr {
    T* p = nullptr;
    ComPtr() = default;
    ComPtr(const ComPtr&) = delete;
    ComPtr& operator=(const ComPtr&) = delete;
    ~ComPtr() { if (p != nullptr) p->Release(); }
    T** put() { return &p; }
    T* operator->() const { return p; }
};

BOOL CALLBACK first_visible(HWND window, LPARAM out) {
    if (::IsWindowVisible(window) == FALSE) return TRUE;
    *reinterpret_cast<HWND*>(out) = window;
    return FALSE;
}

// Without a named window the one of this thread the user works in: a dialog without an owner slips behind it at a click.
HWND parent_window(WindowId id) {
    if (id != 0) return static_cast<HWND>(native_surface(id).layer_or_hwnd);
    const HWND active = ::GetActiveWindow();
    if (active != nullptr && ::GetWindowThreadProcessId(active, nullptr) == ::GetCurrentThreadId()) return active;
    HWND first = nullptr;
    (void)::EnumThreadWindows(::GetCurrentThreadId(), &first_visible, reinterpret_cast<LPARAM>(&first));
    return first;
}

// The thread's other windows take no click while a dialog is open, since it turns off its owner alone.
class OthersOff {
public:
    explicit OthersOff(HWND owner) : owner_(owner) {
        if (owner != nullptr) (void)::EnumThreadWindows(::GetCurrentThreadId(), &OthersOff::turn_off, reinterpret_cast<LPARAM>(this));
    }
    ~OthersOff() {
        for (const HWND window : off_) (void)::EnableWindow(window, TRUE);
    }
    OthersOff(const OthersOff&) = delete;
    OthersOff& operator=(const OthersOff&) = delete;

private:
    static BOOL CALLBACK turn_off(HWND window, LPARAM self) {
        OthersOff& me = *reinterpret_cast<OthersOff*>(self);
        if (window == me.owner_ || ::IsWindowVisible(window) == FALSE || ::IsWindowEnabled(window) == FALSE) return TRUE;
        me.off_.push_back(window);
        (void)::EnableWindow(window, FALSE);
        return TRUE;
    }

    HWND owner_;
    std::vector<HWND> off_;
};

// "Images (*.png;*.jpg)" with the pattern list "*.png;*.jpg", per filter.
struct FilterStore {
    std::vector<std::wstring> names, specs;
    std::vector<COMDLG_FILTERSPEC> specs_view;
    explicit FilterStore(std::span<const FileFilter> filters) {
        for (const FileFilter& f : filters) {
            std::wstring spec;
            std::string_view rest = f.extensions;
            while (!rest.empty()) {
                const std::size_t comma = rest.find(',');
                const std::string_view ext = rest.substr(0, comma);
                rest = comma == std::string_view::npos ? std::string_view() : rest.substr(comma + 1);
                if (ext.empty()) continue;
                if (!spec.empty()) spec += L';';
                spec += L"*." + wide(ext);
            }
            if (spec.empty()) continue;
            names.push_back(wide(f.label) + L" (" + spec + L")");
            specs.push_back(spec);
        }
        for (std::size_t i = 0; i < names.size(); ++i) specs_view.push_back({names[i].c_str(), specs[i].c_str()});
    }
};

template <typename Dialog>
DialogOutcome run_dialog(const CLSID& clsid, const IID& iid, const FileDialogDesc& desc, DWORD extra_options, bool save, std::vector<std::string>& out) {
    ComScope com;
    if (!com.usable()) return DialogOutcome::Unavailable;
    ComPtr<Dialog> dialog;
    if (FAILED(::CoCreateInstance(clsid, nullptr, CLSCTX_INPROC_SERVER, iid, reinterpret_cast<void**>(dialog.put())))) return DialogOutcome::Unavailable;
    DWORD options = 0;
    if (FAILED(dialog->GetOptions(&options))) return DialogOutcome::Unavailable;
    dialog->SetOptions(options | FOS_FORCEFILESYSTEM | extra_options);
    if (!desc.title.empty()) dialog->SetTitle(wide(desc.title).c_str());
    if (!desc.directory.empty()) {
        std::wstring dir = wide(desc.directory);
        for (wchar_t& c : dir) if (c == L'/') c = L'\\';
        ComPtr<IShellItem> folder;
        if (SUCCEEDED(::SHCreateItemFromParsingName(dir.c_str(), nullptr, __uuidof(IShellItem), reinterpret_cast<void**>(folder.put())))) dialog->SetFolder(folder.p);
    }
    const FilterStore filters(desc.filters);
    if (!filters.specs_view.empty() && (extra_options & FOS_PICKFOLDERS) == 0) dialog->SetFileTypes(static_cast<UINT>(filters.specs_view.size()), filters.specs_view.data());
    if (save && !desc.default_name.empty()) dialog->SetFileName(wide(desc.default_name).c_str());
    HRESULT shown = E_FAIL;
    {
        const HWND owner = parent_window(desc.parent);
        const OthersOff others(owner);
        shown = dialog->Show(owner);
    }
    if (shown == HRESULT_FROM_WIN32(ERROR_CANCELLED)) return DialogOutcome::Cancelled;
    if (FAILED(shown)) return DialogOutcome::Unavailable;
    auto take = [&](IShellItem* item) {
        PWSTR name = nullptr;
        if (item != nullptr && SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &name))) { out.push_back(narrow(name)); ::CoTaskMemFree(name); }
    };
    if constexpr (std::is_same_v<Dialog, IFileOpenDialog>) {
        ComPtr<IShellItemArray> items;
        if (SUCCEEDED(dialog->GetResults(items.put()))) {
            DWORD count = 0;
            items->GetCount(&count);
            for (DWORD i = 0; i < count; ++i) {
                ComPtr<IShellItem> item;
                if (SUCCEEDED(items->GetItemAt(i, item.put()))) take(item.p);
            }
        }
    } else {
        ComPtr<IShellItem> item;
        if (SUCCEEDED(dialog->GetResult(item.put()))) take(item.p);
    }
    return out.empty() ? DialogOutcome::Cancelled : DialogOutcome::Accepted;
}

DialogOutcome open_or_pick(const FileDialogDesc& desc, bool folder, std::vector<std::string>& out) {
    DWORD extra = folder ? FOS_PICKFOLDERS : (desc.multiple ? FOS_ALLOWMULTISELECT : 0);
    return run_dialog<IFileOpenDialog>(__uuidof(FileOpenDialog), __uuidof(IFileOpenDialog), desc, extra, false, out);
}

}  // namespace

DialogOutcome native_open_file(const FileDialogDesc& desc, std::vector<std::string>& out) { return open_or_pick(desc, false, out); }

DialogOutcome native_pick_folder(const FileDialogDesc& desc, std::string& out) {
    std::vector<std::string> paths;
    const DialogOutcome r = open_or_pick(desc, true, paths);
    if (r == DialogOutcome::Accepted) out = paths.front();
    return r;
}

DialogOutcome native_save_file(const FileDialogDesc& desc, std::string& out) {
    std::vector<std::string> paths;
    const DialogOutcome r = run_dialog<IFileSaveDialog>(__uuidof(FileSaveDialog), __uuidof(IFileSaveDialog), desc, FOS_OVERWRITEPROMPT, true, paths);
    if (r == DialogOutcome::Accepted) out = paths.front();
    return r;
}

namespace {
constinit thread_local std::uint32_t t_terminations = 0;

// The box's own loop calls it: a console's request to end, which nobody else reads while the box is open, gives the safe answer.
void CALLBACK end_box_at_termination(HWND, UINT, UINT_PTR, DWORD) {
    if (termination_count() == t_terminations) return;
    (void)::EnumThreadWindows(::GetCurrentThreadId(), [](HWND box, LPARAM) -> BOOL {
        wchar_t name[8] = {};
        if (::GetClassNameW(box, name, 8) == 0 || std::wstring_view(name) != L"#32770" || ::IsWindowVisible(box) == FALSE) return TRUE;
        (void)::EndDialog(box, IDCANCEL);
        return FALSE;
    }, 0);
}

constinit thread_local ButtonNames t_names{};

// MessageBoxW takes no names for its buttons: a hook for its length puts them on the box as it comes up, before it shows.
class NamedButtons {
public:
    explicit NamedButtons(MessageButtons buttons) {
        t_names = button_names(buttons);
        if (!t_names.yes.empty()) hook_ = ::SetWindowsHookExW(WH_CBT, &NamedButtons::name, nullptr, ::GetCurrentThreadId());
    }
    ~NamedButtons() {
        if (hook_ != nullptr) (void)::UnhookWindowsHookEx(hook_);
        t_names = {};
    }
    NamedButtons(const NamedButtons&) = delete;
    NamedButtons& operator=(const NamedButtons&) = delete;

private:
    static LRESULT CALLBACK name(int code, WPARAM window, LPARAM data) {
        const HWND box = reinterpret_cast<HWND>(window);
        if (code == HCBT_ACTIVATE && !t_names.yes.empty() && ::GetDlgItem(box, IDYES) != nullptr && ::GetDlgItem(box, IDNO) != nullptr) {
            const ButtonNames names = std::exchange(t_names, {});  // one box: another one opened under it keeps its own
            (void)::SetDlgItemTextW(box, IDYES, wide(names.yes).c_str());
            (void)::SetDlgItemTextW(box, IDNO, wide(names.no).c_str());
            (void)::SetDlgItemTextW(box, IDCANCEL, wide(names.cancel).c_str());
        }
        return ::CallNextHookEx(nullptr, code, window, data);
    }

    HHOOK hook_ = nullptr;
};

bool show_message_box(const MessageBoxDesc& desc, bool fatal, MessageResult& out) {
    out = MessageResult::Ok;
    UINT flags = desc.kind == MessageKind::Error ? MB_ICONERROR : desc.kind == MessageKind::Warning ? MB_ICONWARNING : desc.kind == MessageKind::Question ? MB_ICONQUESTION : MB_ICONINFORMATION;
    switch (desc.buttons) {
        case MessageButtons::Ok: flags |= MB_OK; break;
        case MessageButtons::OkCancel: flags |= MB_OKCANCEL; break;
        // Yes and No answer to their bare letters, OK and Cancel do not
        case MessageButtons::YesNo: flags |= desc.safe_default ? MB_OKCANCEL : MB_YESNO; break;
        case MessageButtons::SaveChanges:
        case MessageButtons::Recover:
        case MessageButtons::Reload:
        case MessageButtons::ProjectPin:
        case MessageButtons::YesNoCancel: flags |= MB_YESNOCANCEL; break;
        case MessageButtons::RetryCancel: flags |= MB_RETRYCANCEL; break;
    }
    // the safe button is the box's last one
    if (desc.safe_default && desc.buttons != MessageButtons::Ok) flags |= (flags & MB_TYPEMASK) == static_cast<UINT>(MB_YESNOCANCEL) ? MB_DEFBUTTON3 : MB_DEFBUTTON2;
    HWND parent = fatal ? nullptr : parent_window(desc.parent);
    if (parent == nullptr) flags |= MB_TASKMODAL;
    if (fatal || desc.parent == 0) flags |= MB_SETFOREGROUND;
    if (fatal) flags |= MB_TOPMOST;
    t_terminations = termination_count();
    const UINT_PTR timer = ::SetTimer(nullptr, 0, 200, &end_box_at_termination);
    int answer = 0;
    {
        const OthersOff others(parent);
        const NamedButtons names(desc.buttons);
        answer = ::MessageBoxW(parent, wide(desc.text).c_str(), wide(desc.title).c_str(), flags);
    }
    if (timer != 0) (void)::KillTimer(nullptr, timer);
    switch (answer) {
        case IDOK: out = desc.buttons == MessageButtons::YesNo ? MessageResult::Yes : MessageResult::Ok; return true;
        case IDCANCEL: out = safe_answer(desc.buttons); return true;
        case IDYES: out = MessageResult::Yes; return true;
        case IDNO: out = MessageResult::No; return true;
        case IDRETRY: out = MessageResult::Retry; return true;
        default: return false;
    }
}
}  // namespace

bool native_message_box(const MessageBoxDesc& desc, bool fatal, MessageResult& out) {
    // a fatal box from another thread opens on the event thread, so the game's loop stops behind it; that thread busy, here
    if (fatal) {
        bool shown = false;
        MessageResult answer = MessageResult::Ok;
        if (win32_run_on_event_thread([&] { shown = show_message_box(desc, true, answer); }, 2000)) {
            out = answer;
            return shown;
        }
    }
    return show_message_box(desc, fatal, out);
}

CapabilityInfo native_capability(Capability c) {
    switch (c) {
        case Capability::Touch: {
            const int digitizer = ::GetSystemMetrics(SM_DIGITIZER);
            const bool touch = (digitizer & NID_READY) != 0 && (digitizer & (NID_INTEGRATED_TOUCH | NID_EXTERNAL_TOUCH)) != 0;
            return touch ? CapabilityInfo{true, "pointer", ""} : CapabilityInfo{false, "pointer", "no touch digitizer is ready"};
        }
        case Capability::MotionSensors: return {false, "null", "no Windows sensor backend; the tablet and mobile adapters carry it"};
        case Capability::Haptics: return {true, "xinput", ""};
        case Capability::FileDialogs: return has_display() ? CapabilityInfo{true, "shell", ""} : CapabilityInfo{false, "shell", "no display in this session"};
        default: return {false, "null", "unknown capability"};
    }
}

}  // namespace jage::platform::backend
