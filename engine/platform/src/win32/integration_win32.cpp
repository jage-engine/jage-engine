// Windows entries: the Start menu shortcut, the uninstall key and the user's Path below HKEY_CURRENT_USER (manual 04, "System integration").
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shlobj.h>
#include <shobjidl.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "../common/integration_internal.hpp"
#include "jage/core/sha256.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/integration.hpp"
#include "jage/platform/process.hpp"

namespace jage::platform {
namespace {

constexpr int kInfoTipChars = 1024;
constexpr std::size_t kVariableMaxChars = 32767;

std::wstring wide(std::string_view s) {
    const int n = ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<std::size_t>(n > 0 ? n : 0), L'\0');
    if (n > 0) ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

std::wstring wide_backslashed(std::string_view path) {
    std::wstring w = wide(path);
    std::replace(w.begin(), w.end(), L'/', L'\\');
    return w;
}

std::string narrow_text(const wchar_t* w) {
    const int n = ::WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<std::size_t>(n > 1 ? n - 1 : 0), '\0');
    if (n > 1) ::WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), n, nullptr, nullptr);
    return s;
}

std::string narrow_path(const wchar_t* w) {
    std::string s = narrow_text(w);
    std::replace(s.begin(), s.end(), '\\', '/');
    return s;
}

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
    void** put() { return reinterpret_cast<void**>(&p); }
    T* operator->() const { return p; }
};

struct Key {
    HKEY h = nullptr;
    Key() = default;
    Key(const Key&) = delete;
    Key& operator=(const Key&) = delete;
    ~Key() { if (h != nullptr) ::RegCloseKey(h); }
};

// HKEY_CURRENT_USER, or the hive file of IntegrationRoots loaded as an application hive in its place.
class RegistryRoot {
public:
    RegistryRoot() = default;
    RegistryRoot(const RegistryRoot&) = delete;
    RegistryRoot& operator=(const RegistryRoot&) = delete;
    ~RegistryRoot() { if (owned_) ::RegCloseKey(key_); }
    [[nodiscard]] bool open(const IntegrationRoots& roots, std::string& error) {
        if (roots.registry_hive.empty()) { key_ = HKEY_CURRENT_USER; return true; }
        const LSTATUS s = ::RegLoadAppKeyW(wide_backslashed(roots.registry_hive).c_str(), &key_, KEY_ALL_ACCESS, 0, 0);
        if (s != ERROR_SUCCESS) { error = "cannot load the registry hive " + roots.registry_hive + " (error " + std::to_string(s) + ")"; key_ = nullptr; return false; }
        owned_ = true;
        return true;
    }
    [[nodiscard]] HKEY get() const { return key_; }
private:
    HKEY key_ = nullptr;
    bool owned_ = false;
};

bool env_lookup(std::string_view name, std::string& value, void*) { return get_env(name, value); }

std::string programs_folder(bool (*lookup)(std::string_view, std::string&, void*), void* user) {
    PWSTR w = nullptr;
    std::string r;
    if (SUCCEEDED(::SHGetKnownFolderPath(FOLDERID_Programs, KF_FLAG_DEFAULT, nullptr, &w))) r = narrow_path(w);
    if (w != nullptr) ::CoTaskMemFree(w);
    if (!r.empty()) return normalize(r);
    std::string appdata;
    if (!lookup("APPDATA", appdata, user) || appdata.empty() || appdata.starts_with("\\\\")) return {};
    const std::string p = normalize(appdata);
    return p.size() >= 3 && p[1] == ':' && p[2] == '/' ? join(p, "Microsoft/Windows/Start Menu/Programs") : std::string();
}

std::wstring quote(std::string_view a) {
    const std::wstring w = wide(a);
    if (!w.empty() && w.find_first_of(L" \t\"") == std::wstring::npos) return w;
    std::wstring out = L"\"";
    unsigned backslashes = 0;
    for (const wchar_t c : w) {
        if (c == L'\\') { ++backslashes; continue; }
        if (c == L'"') { out.append(backslashes * 2 + 1, L'\\'); out += c; backslashes = 0; continue; }
        out.append(backslashes, L'\\');
        backslashes = 0;
        out += c;
    }
    out.append(backslashes * 2, L'\\');
    out += L'"';
    return out;
}

// The program in quotes with backslashes, then each argument quoted as CommandLineToArgvW reads it.
std::wstring command_line(std::string_view program, const std::vector<std::string>& arguments) {
    std::wstring line = L"\"" + wide_backslashed(program) + L"\"";
    for (const std::string& a : arguments) line += L" " + quote(a);
    return line;
}

bool file_name_valid(std::string_view n) {
    if (n.empty() || n.back() == '.' || n.back() == ' ') return false;
    return std::none_of(n.begin(), n.end(), [](char c) { return static_cast<unsigned char>(c) < 0x20 || std::string_view("<>:\"/\\|?*").find(c) != std::string_view::npos; });
}

bool same_path(std::string_view a, std::string_view b) { return ::_wcsicmp(wide_backslashed(normalize(a)).c_str(), wide_backslashed(normalize(b)).c_str()) == 0; }

std::wstring shortcut_arguments(const ApplicationEntry& entry) {
    std::wstring args;
    for (const std::string& a : entry.arguments) {
        if (!args.empty()) args += L' ';
        args += quote(a);
    }
    return args;
}

std::string shortcut_icon(const ApplicationEntry& entry) { return entry.icon.empty() ? entry.target : entry.icon; }

// The shortcut at a path already says what this call would write.
bool shortcut_is(const detail::ShortcutFields& f, const ApplicationEntry& entry) {
    return same_path(f.target, entry.target) && f.arguments == narrow_text(shortcut_arguments(entry).c_str()) && same_path(f.working_directory, parent_path(entry.target)) &&
           same_path(f.icon, shortcut_icon(entry)) && f.description == entry.comment;
}

bool shortcut_bytes(const detail::ShortcutFields& fields, std::string& bytes, std::string& error) {
    const std::wstring target = wide_backslashed(fields.target), dir = wide_backslashed(fields.working_directory);
    if (target.size() >= MAX_PATH) { error = "a shortcut names a program of fewer than 260 characters: " + fields.target; return false; }
    const ComScope com;
    if (!com.usable()) { error = "COM is not available on this thread"; return false; }
    ComPtr<IShellLinkW> link;
    if (FAILED(::CoCreateInstance(__uuidof(ShellLink), nullptr, CLSCTX_INPROC_SERVER, __uuidof(IShellLinkW), link.put()))) { error = "the Shell cannot make a shortcut"; return false; }
    const std::wstring args = wide(fields.arguments), icon = wide_backslashed(fields.icon), comment = wide(fields.description);
    if (FAILED(link->SetPath(target.c_str())) || FAILED(link->SetArguments(args.c_str())) || FAILED(link->SetWorkingDirectory(dir.c_str())) || FAILED(link->SetIconLocation(icon.c_str(), 0)) ||
        (!comment.empty() && FAILED(link->SetDescription(comment.c_str())))) {
        error = "the Shell refused the shortcut's fields for " + fields.target;
        return false;
    }
    ComPtr<IPersistFile> file;
    if (FAILED(link->QueryInterface(__uuidof(IPersistFile), file.put()))) { error = "the shortcut cannot be saved"; return false; }
    const std::string scratch = temp_sibling(join(process_temp_directory(), "jage-shortcut.lnk"));
    std::vector<std::uint8_t> data;
    const bool saved = SUCCEEDED(file->Save(wide_backslashed(scratch).c_str(), TRUE)) && read_file(scratch, data);
    (void)remove_file(scratch);
    if (!saved) { error = "cannot save a shortcut into " + process_temp_directory(); return false; }
    bytes.assign(data.begin(), data.end());
    return true;
}

struct RegValue {
    std::wstring name;
    DWORD type = REG_SZ;
    std::string data;
};

std::string text_bytes(const std::wstring& text) {
    std::string out((text.size() + 1) * sizeof(wchar_t), '\0');
    std::memcpy(out.data(), text.c_str(), text.size() * sizeof(wchar_t));
    return out;
}

RegValue sz(const wchar_t* name, const std::wstring& text) { return {name, REG_SZ, text_bytes(text)}; }

RegValue dword(const wchar_t* name, DWORD value) {
    std::string data(sizeof(DWORD), '\0');
    std::memcpy(data.data(), &value, sizeof(DWORD));
    return {name, REG_DWORD, std::move(data)};
}

struct RegRead {
    bool exists = false;
    DWORD type = 0;
    std::string data;
};

// The value as stored, no expansion; false only when the system could not answer.
bool read_value(HKEY key, const wchar_t* name, RegRead& out) {
    out = {};
    DWORD type = 0, size = 0;
    LSTATUS s = ::RegQueryValueExW(key, name, nullptr, &type, nullptr, &size);
    if (s == ERROR_FILE_NOT_FOUND) return true;
    if (s != ERROR_SUCCESS) return false;
    std::string data(size, '\0');
    s = ::RegQueryValueExW(key, name, nullptr, &type, reinterpret_cast<BYTE*>(data.data()), &size);
    if (s != ERROR_SUCCESS) return false;
    data.resize(size);
    out = {true, type, std::move(data)};
    return true;
}

// A text value's characters without its terminating NULs.
std::wstring value_text(const RegRead& v) {
    std::wstring w(v.data.size() / sizeof(wchar_t), L'\0');
    std::memcpy(w.data(), v.data.data(), w.size() * sizeof(wchar_t));
    while (!w.empty() && w.back() == L'\0') w.pop_back();
    return w;
}

bool write_value(HKEY key, const std::wstring& name, DWORD type, const std::string& data) {
    return ::RegSetValueExW(key, name.c_str(), 0, type, reinterpret_cast<const BYTE*>(data.data()), static_cast<DWORD>(data.size())) == ERROR_SUCCESS;
}

std::wstring expand(const std::wstring& s) {
    DWORD n = ::ExpandEnvironmentStringsW(s.c_str(), nullptr, 0);
    if (n == 0) return s;
    std::wstring out(n, L'\0');
    n = ::ExpandEnvironmentStringsW(s.c_str(), out.data(), n);
    if (n == 0) return s;
    out.resize(n - 1);
    return out;
}

bool equal_no_case(std::wstring_view a, std::wstring_view b) {
    return ::CompareStringOrdinal(a.data(), static_cast<int>(a.size()), b.data(), static_cast<int>(b.size()), TRUE) == CSTR_EQUAL;
}

// Blanks, one pair of quotes and one trailing backslash dropped, then expanded: the form two Path elements are compared in.
std::wstring element_form(std::wstring_view e) {
    while (!e.empty() && (e.front() == L' ' || e.front() == L'\t')) e.remove_prefix(1);
    while (!e.empty() && (e.back() == L' ' || e.back() == L'\t')) e.remove_suffix(1);
    if (e.size() >= 2 && e.front() == L'"' && e.back() == L'"') e = e.substr(1, e.size() - 2);
    if (!e.empty() && e.back() == L'\\') e.remove_suffix(1);
    return expand(std::wstring(e));
}

bool same_element(std::wstring_view a, std::wstring_view b) { return equal_no_case(element_form(a), element_form(b)); }

// A folder as the user's Path names it: below %LOCALAPPDATA% by that variable, where the value's type expands one.
std::wstring path_element(const std::string& folder, DWORD type) {
    const std::wstring item = wide_backslashed(folder), local = type == REG_EXPAND_SZ ? expand(L"%LOCALAPPDATA%") : std::wstring();
    const bool below = !local.empty() && local.front() != L'%' && item.size() >= local.size() && equal_no_case(std::wstring_view(item).substr(0, local.size()), local) &&
                       (item.size() == local.size() || item[local.size()] == L'\\');
    return below ? L"%LOCALAPPDATA%" + item.substr(local.size()) : item;
}

std::vector<std::wstring> split_path(const std::wstring& text) {
    std::vector<std::wstring> out;
    std::size_t pos = 0;
    while (true) {
        const std::size_t semi = text.find(L';', pos);
        out.push_back(text.substr(pos, semi == std::wstring::npos ? std::wstring::npos : semi - pos));
        if (semi == std::wstring::npos) break;
        pos = semi + 1;
    }
    return out;
}

void broadcast_environment() {
    DWORD_PTR result = 0;
    (void)::SendMessageTimeoutW(HWND_BROADCAST, WM_SETTINGCHANGE, 0, reinterpret_cast<LPARAM>(L"Environment"), SMTO_ABORTIFHUNG, 5000, &result);
}

bool registry_kind(IntegrationChange c) {
    return c == IntegrationChange::RegistryKey || c == IntegrationChange::RegistryValue || c == IntegrationChange::RegistryListItem;
}

std::string registry_id(const IntegrationEntry& e) { return e.path + "\n" + e.name + (e.change == IntegrationChange::RegistryListItem ? "\n" + e.item : std::string()); }

// Undoes one registry change while it is still what was written; true when the entry is done with.
bool undo_registry_entry(HKEY root, const IntegrationEntry& e, bool& environment, std::string& why) {
    Key k;
    if (e.change == IntegrationChange::RegistryKey) {
        if (!e.created) return true;
        const LSTATUS s = ::RegOpenKeyExW(root, wide(e.path).c_str(), 0, KEY_READ, &k.h);
        if (s == ERROR_FILE_NOT_FOUND) return true;
        DWORD subkeys = 0, values = 0;
        if (s != ERROR_SUCCESS || ::RegQueryInfoKeyW(k.h, nullptr, nullptr, nullptr, &subkeys, nullptr, nullptr, &values, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) {
            why = "cannot read the key " + e.path;
            return false;
        }
        ::RegCloseKey(k.h);
        k.h = nullptr;
        if (subkeys == 0 && values == 0 && ::RegDeleteKeyW(root, wide(e.path).c_str()) != ERROR_SUCCESS) { why = "cannot remove the key " + e.path; return false; }
        return true;
    }
    const LSTATUS s = ::RegOpenKeyExW(root, wide(e.path).c_str(), 0, KEY_QUERY_VALUE | KEY_SET_VALUE, &k.h);
    if (s == ERROR_FILE_NOT_FOUND) return true;
    const std::wstring name = wide(e.name);
    RegRead cur;
    if (s != ERROR_SUCCESS || !read_value(k.h, name.c_str(), cur)) { why = "cannot read " + e.path + "\\" + e.name; return false; }
    if (e.change == IntegrationChange::RegistryValue) {
        if (!cur.exists || static_cast<std::int64_t>(cur.type) != e.type || detail::hex(cur.data) != e.data) {
            if (!e.pending) detail::warn(e.path + "\\" + e.name + " is left as it is: it is no longer what integration wrote there");
            return true;
        }
        std::string previous;
        const bool restore = e.previous_type >= 0;
        if (restore && !detail::unhex(e.previous_data, previous)) { why = "the record's earlier value of " + e.name + " is no hex"; return false; }
        const bool done = restore ? write_value(k.h, name, static_cast<DWORD>(e.previous_type), previous) : ::RegDeleteValueW(k.h, name.c_str()) == ERROR_SUCCESS;
        if (!done) { why = "cannot restore " + e.path + "\\" + e.name; return false; }
        return true;
    }
    if (!cur.exists) return true;
    if (cur.type != REG_SZ && cur.type != REG_EXPAND_SZ) {
        detail::warn("the user's Path is no text value any more; " + e.item + " is left in it");
        return true;
    }
    const std::wstring item = wide(e.item);
    std::vector<std::wstring> rest;
    bool removed = false;
    for (std::wstring& element : split_path(value_text(cur))) {
        if (same_element(element, item)) removed = true;
        else rest.push_back(std::move(element));
    }
    if (!removed) return true;
    std::wstring text;
    for (std::size_t i = 0; i < rest.size(); ++i) text += (i == 0 ? L"" : L";") + rest[i];
    const bool done = text.empty() && e.created ? ::RegDeleteValueW(k.h, name.c_str()) == ERROR_SUCCESS : write_value(k.h, name, cur.type, text_bytes(text));
    if (!done) { why = "cannot write the user's Path"; return false; }
    environment = true;
    return true;
}

bool undo_registry_with(HKEY root, const IntegrationRoots& roots, IntegrationGroup group, const std::vector<std::string>& kept, IntegrationRecord& record, std::string& error) {
    bool ok = true, environment = false;
    for (std::size_t i = record.entries.size(); i-- > 0;) {
        const IntegrationEntry& e = record.entries[i];
        if (e.group != group || !registry_kind(e.change) || std::find(kept.begin(), kept.end(), registry_id(e)) != kept.end()) continue;
        std::string why;
        if (!detail::entry_allowed(roots, e, why) || !undo_registry_entry(root, e, environment, why)) {
            error += (error.empty() ? "" : "; ") + why;
            ok = false;
            continue;
        }
        record.entries.erase(record.entries.begin() + static_cast<std::ptrdiff_t>(i));
        if (!detail::save_record(record, error)) return false;
    }
    if (environment && roots.register_with_system) broadcast_environment();
    return ok;
}

IntegrationEntry& at(IntegrationRecord& record, std::ptrdiff_t i) { return record.entries[static_cast<std::size_t>(i)]; }

}  // namespace

namespace detail {

IntegrationRoots integration_roots_from(bool (*lookup)(std::string_view, std::string&, void*), void* user) {
    IntegrationRoots r;
    r.applications = programs_folder(lookup, user);
    return r;
}

bool undo_registry_entries(const IntegrationRoots& roots, IntegrationGroup group, const std::vector<std::string>& kept, IntegrationRecord& record, std::string& error) {
    const bool any = std::any_of(record.entries.begin(), record.entries.end(), [&](const IntegrationEntry& e) {
        return e.group == group && registry_kind(e.change) && std::find(kept.begin(), kept.end(), registry_id(e)) == kept.end();
    });
    if (!any) return true;
    RegistryRoot root;
    if (!root.open(roots, error)) return false;
    return undo_registry_with(root.get(), roots, group, kept, record, error);
}

bool remove_empty_directory(std::string_view path, bool& not_empty) {
    not_empty = false;
    if (::RemoveDirectoryW(wide_backslashed(path).c_str()) != 0) return true;
    not_empty = ::GetLastError() == ERROR_DIR_NOT_EMPTY;
    return false;
}

bool file_mode(std::string_view, std::uint32_t&) { return false; }
bool set_file_mode(std::string_view, std::uint32_t) { return false; }
void user_database(std::string& home, std::string& shell) {
    home.clear();
    shell.clear();
}

bool read_shortcut(std::string_view path, ShortcutFields& out, std::string& error) {
    const ComScope com;
    if (!com.usable()) { error = "COM is not available on this thread"; return false; }
    ComPtr<IShellLinkW> link;
    ComPtr<IPersistFile> file;
    if (FAILED(::CoCreateInstance(__uuidof(ShellLink), nullptr, CLSCTX_INPROC_SERVER, __uuidof(IShellLinkW), link.put())) || FAILED(link->QueryInterface(__uuidof(IPersistFile), file.put())) ||
        FAILED(file->Load(wide_backslashed(path).c_str(), STGM_READ))) {
        error = "cannot read the shortcut " + std::string(path);
        return false;
    }
    wchar_t t[MAX_PATH] = {}, dir[MAX_PATH] = {}, icon[MAX_PATH] = {};
    wchar_t a[kInfoTipChars] = {}, d[kInfoTipChars] = {};
    int icon_index = 0;
    if (FAILED(link->GetPath(t, MAX_PATH, nullptr, SLGP_RAWPATH)) || FAILED(link->GetArguments(a, kInfoTipChars)) || FAILED(link->GetWorkingDirectory(dir, MAX_PATH)) ||
        FAILED(link->GetIconLocation(icon, MAX_PATH, &icon_index)) || FAILED(link->GetDescription(d, kInfoTipChars))) {
        error = "the shortcut " + std::string(path) + " names no program";
        return false;
    }
    out = {narrow_path(t), narrow_text(a), narrow_path(dir), narrow_path(icon), narrow_text(d)};
    return true;
}

}  // namespace detail

IntegrationRoots default_integration_roots() { return detail::integration_roots_from(env_lookup, nullptr); }

bool add_application_entry(const IntegrationRoots& roots, const ApplicationEntry& entry, IntegrationRecord& record, std::string& error) {
    if (roots.applications.empty()) { error = "no Start menu folder"; return false; }
    if (!file_name_valid(entry.name)) { error = "\"" + entry.name + "\" is no file name for a shortcut"; return false; }
    if (entry.target.empty() || !exists(entry.target)) { error = "the program " + entry.target + " does not exist"; return false; }
    std::string bytes;
    const detail::ShortcutFields want{entry.target, narrow_text(shortcut_arguments(entry).c_str()), std::string(parent_path(entry.target)), shortcut_icon(entry), entry.comment};
    if (!shortcut_bytes(want, bytes, error)) return false;
    const std::string lnk = join(normalize(roots.applications), entry.name + ".lnk");
    detail::ShortcutFields have;
    std::string why;
    const bool readable = detail::entry_kind(lnk) == detail::EntryKind::Plain && !is_directory(lnk) && detail::read_shortcut(lnk, have, why);
    std::vector<std::string> kept;
    if (readable && shortcut_is(have, entry)) {
        std::vector<std::uint8_t> current;
        if (!read_file(lnk, current)) { error = "cannot read " + lnk; return false; }
        bytes.assign(current.begin(), current.end());
    }
    if (!detail::place_file(IntegrationGroup::Application, lnk, bytes, record, kept, error, readable && same_path(have.target, entry.target))) return false;
    return detail::undo_group(roots, IntegrationGroup::Application, kept, record, error);
}

bool add_uninstall_entry(const IntegrationRoots& roots, const UninstallEntry& entry, IntegrationRecord& record, std::string& error) {
    if (entry.id.empty() || entry.id.find('\\') != std::string::npos || entry.id.size() > 200) { error = "\"" + entry.id + "\" is no registry key name"; return false; }
    if (entry.display_name.empty() || entry.program.empty()) { error = "an uninstall entry needs a display name and an uninstall program"; return false; }
    if (entry.program.find('"') != std::string::npos) { error = "the uninstall program " + entry.program + " holds a quote"; return false; }
    const std::wstring line = command_line(entry.program, entry.uninstall_arguments);
    std::vector<RegValue> values{sz(L"DisplayName", wide(entry.display_name)), sz(L"UninstallString", line), dword(L"NoModify", 1), dword(L"NoRepair", 1)};
    if (!entry.display_version.empty()) values.push_back(sz(L"DisplayVersion", wide(entry.display_version)));
    if (!entry.publisher.empty()) values.push_back(sz(L"Publisher", wide(entry.publisher)));
    if (!entry.display_icon.empty()) values.push_back(sz(L"DisplayIcon", wide_backslashed(entry.display_icon)));
    if (!entry.install_location.empty()) values.push_back(sz(L"InstallLocation", wide_backslashed(entry.install_location)));
    if (!entry.quiet_uninstall_arguments.empty()) values.push_back(sz(L"QuietUninstallString", command_line(entry.program, entry.quiet_uninstall_arguments)));
    if (entry.estimated_size_kib > 0) values.push_back(dword(L"EstimatedSize", entry.estimated_size_kib));
    RegistryRoot root;
    if (!root.open(roots, error)) return false;
    const std::string path = std::string(detail::kUninstallKey) + entry.id;
    const std::wstring wpath = wide(path);
    std::vector<std::string> kept{path + "\n"};
    std::ptrdiff_t key = detail::find_entry(record, IntegrationGroup::Uninstall, IntegrationChange::RegistryKey, path);
    if (key < 0) {
        bool existed = false, earlier_install = false;
        Key probe;
        if (::RegOpenKeyExW(root.get(), wpath.c_str(), 0, KEY_QUERY_VALUE, &probe.h) == ERROR_SUCCESS) {
            existed = true;
            RegRead u;
            earlier_install = read_value(probe.h, L"UninstallString", u) && u.exists && (u.type == REG_SZ || u.type == REG_EXPAND_SZ) && value_text(u) == line;
        }
        IntegrationEntry e;
        e.group = IntegrationGroup::Uninstall;
        e.change = IntegrationChange::RegistryKey;
        e.path = path;
        e.created = !existed || earlier_install;
        record.entries.push_back(std::move(e));
        key = static_cast<std::ptrdiff_t>(record.entries.size() - 1);
        if (!detail::save_record(record, error)) return false;
    }
    const bool key_ours = at(record, key).created;
    Key k;
    const LSTATUS s = ::RegCreateKeyExW(root.get(), wpath.c_str(), 0, nullptr, REG_OPTION_NON_VOLATILE, KEY_QUERY_VALUE | KEY_SET_VALUE, nullptr, &k.h, nullptr);
    if (s != ERROR_SUCCESS) { error = "cannot create the key " + path + " (error " + std::to_string(s) + ")"; return false; }
    for (const RegValue& v : values) {
        const std::string name = narrow_text(v.name.c_str()), want = detail::hex(v.data);
        kept.push_back(path + "\n" + name);
        RegRead cur;
        if (!read_value(k.h, v.name.c_str(), cur)) { error = "cannot read " + path + "\\" + name; return false; }
        const std::string have = cur.exists ? detail::hex(cur.data) : std::string();
        const bool equal = cur.exists && cur.type == v.type && cur.data == v.data;
        std::ptrdiff_t i = detail::find_entry(record, IntegrationGroup::Uninstall, IntegrationChange::RegistryValue, path, name);
        if (i < 0) {
            IntegrationEntry e;
            e.group = IntegrationGroup::Uninstall;
            e.change = IntegrationChange::RegistryValue;
            e.path = path;
            e.name = name;
            e.type = v.type;
            e.data = want;
            if (cur.exists && !key_ours) {
                e.previous_type = cur.type;
                e.previous_data = have;
            }
            e.pending = !equal;
            record.entries.push_back(std::move(e));
            i = static_cast<std::ptrdiff_t>(record.entries.size() - 1);
            if (!detail::save_record(record, error)) return false;
            if (equal) continue;
        } else {
            IntegrationEntry& e = at(record, i);
            const bool own = !cur.exists || (static_cast<std::int64_t>(cur.type) == e.type && have == e.data) ||
                             (e.pending && e.previous_type >= 0 && static_cast<std::int64_t>(cur.type) == e.previous_type && have == e.previous_data);
            if (!equal && !own) {
                e.previous_type = cur.type;
                e.previous_data = have;
                e.type = v.type;
                e.data = want;
                e.pending = true;
                if (!detail::save_record(record, error)) return false;
            }
            if (!equal && !write_value(k.h, v.name, v.type, v.data)) { error = "cannot write " + path + "\\" + name; return false; }
            if (!e.pending && e.type == static_cast<std::int64_t>(v.type) && e.data == want) continue;
            e.type = v.type;
            e.data = want;
            e.pending = false;
            if (!detail::save_record(record, error)) return false;
            continue;
        }
        if (!write_value(k.h, v.name, v.type, v.data)) { error = "cannot write " + path + "\\" + name; return false; }
        at(record, i).pending = false;
        if (!detail::save_record(record, error)) return false;
    }
    return undo_registry_with(root.get(), roots, IntegrationGroup::Uninstall, kept, record, error);
}

bool add_user_path(const IntegrationRoots& roots, const UserPath& path, IntegrationRecord& record, std::string& error) {
    const std::string& dir = path.directory;
    const std::string n = dir.empty() ? std::string() : normalize(dir);
    if (n.size() < 3 || n[1] != ':' || n[2] != '/' || dir.find_first_of(std::string_view(";\"\n\r\0", 5)) != std::string::npos) {
        error = "the PATH folder " + detail::quoted(dir) + " is no absolute path free of ';', '\"', line breaks and NUL";
        return false;
    }
    RegistryRoot root;
    if (!root.open(roots, error)) return false;
    Key k;
    const std::wstring value = wide(detail::kPathValue);
    if (::RegCreateKeyExW(root.get(), wide(detail::kEnvironmentKey).c_str(), 0, nullptr, REG_OPTION_NON_VOLATILE, KEY_QUERY_VALUE | KEY_SET_VALUE, nullptr, &k.h, nullptr) != ERROR_SUCCESS) {
        error = "cannot open the key Environment";
        return false;
    }
    RegRead cur;
    if (!read_value(k.h, value.c_str(), cur)) { error = "cannot read the user's Path"; return false; }
    if (cur.exists && cur.type != REG_SZ && cur.type != REG_EXPAND_SZ) { error = "the user's Path is no text value (type " + std::to_string(cur.type) + "); it is left alone"; return false; }
    const DWORD type = cur.exists ? cur.type : REG_EXPAND_SZ;
    const std::wstring old = cur.exists ? value_text(cur) : std::wstring();
    const std::wstring item = path_element(n, type);
    const std::string item_text = narrow_text(item.c_str());
    const std::vector<std::string> kept{std::string(detail::kEnvironmentKey) + "\n" + std::string(detail::kPathValue) + "\n" + item_text};
    std::ptrdiff_t i = -1;
    for (std::size_t j = 0; j < record.entries.size(); ++j) {
        const IntegrationEntry& e = record.entries[j];
        if (e.group == IntegrationGroup::Path && e.change == IntegrationChange::RegistryListItem && e.item == item_text) i = static_cast<std::ptrdiff_t>(j);
    }
    const std::vector<std::wstring> elements = split_path(old);
    const bool present = std::any_of(elements.begin(), elements.end(), [&](const std::wstring& e) { return same_element(e, item); });
    if (present) {
        if (i >= 0 && at(record, i).pending) {
            at(record, i).pending = false;
            if (!detail::save_record(record, error)) return false;
        }
    } else {
        std::wstring next = old;
        if (!next.empty() && next.back() != L';') next += L';';
        next += item;
        if (next.size() >= kVariableMaxChars) { error = "the user's Path would reach 32767 characters with " + item_text; return false; }
        if (i < 0) {
            IntegrationEntry e;
            e.group = IntegrationGroup::Path;
            e.change = IntegrationChange::RegistryListItem;
            e.path = detail::kEnvironmentKey;
            e.name = detail::kPathValue;
            e.item = item_text;
            record.entries.push_back(std::move(e));
            i = static_cast<std::ptrdiff_t>(record.entries.size() - 1);
        }
        at(record, i).created = at(record, i).created || !cur.exists;
        at(record, i).pending = true;
        if (!detail::save_record(record, error)) return false;
        if (!write_value(k.h, value, type, text_bytes(next))) { error = "cannot write the user's Path"; return false; }
        at(record, i).pending = false;
        if (!detail::save_record(record, error)) return false;
        if (roots.register_with_system) broadcast_environment();
    }
    return undo_registry_with(root.get(), roots, IntegrationGroup::Path, kept, record, error);
}

}  // namespace jage::platform
