// Win32 backend of file.hpp: UTF-8 paths convert to UTF-16 at the boundary.
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "jage/core/profile_stream.hpp"
#include <windows.h>
#include <aclapi.h>
#include <sddl.h>
#include <shlobj.h>
#include <winioctl.h>
#include <winternl.h>

#include <fcntl.h>
#include <io.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include <optional>

#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/file_reads.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/secret.hpp"
#include "inherited_handles.hpp"
#include "../common/file_internal.hpp"
#include "../common/role_folder_internal.hpp"

namespace jage::platform {
namespace {

std::wstring wide(std::string_view s) {
    std::wstring w;
    if (s.empty()) return w;
    const int n = ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    w.resize(static_cast<std::size_t>(n));
    ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    for (wchar_t& c : w) if (c == L'/') c = L'\\';
    return w;
}

constexpr std::size_t kShortPath = MAX_PATH - 12;  // CreateDirectoryW leaves room for an 8.3 name

// `path` absolute and normalised with / separators: a drive or //server/share path, else as it came.
std::string rooted_absolute_path(std::string_view path) {
    const std::string p = normalize(path);
    if ((p.size() >= 3 && p[1] == ':' && p[2] == '/') || p.starts_with("//")) return p;
    if (p.size() >= 2 && p[1] == ':') return p;
    const std::string cwd = current_directory();
    if (p.starts_with("/")) return cwd.size() >= 2 && cwd[1] == ':' ? normalize(cwd.substr(0, 2) + p) : p;
    return normalize(join(cwd, p));
}

// The folder a test took away, as given and as the system spells it; never freed, since any thread may be reading it.
struct GoneFolder { std::string given, resolved; };
std::atomic<const GoneFolder*> g_gone{nullptr};
bool gone(std::string_view path) {
    const GoneFolder* const folder = g_gone.load(std::memory_order_acquire);
    if (folder == nullptr) return false;
    const std::string full = rooted_absolute_path(path);
    return detail::root_contains(full, folder->given) || detail::root_contains(full, folder->resolved);
}

// A path for the file API: as it is below MAX_PATH, beyond it absolute with the extended-length prefix \\?\.
std::wstring wide_path(std::string_view path) {
    if (gone(path)) return L"\\\\?\\Volume{00000000-0000-0000-0000-000000000000}\\gone\\path";
    std::wstring w = wide(path);
    if (w.starts_with(L"\\\\?\\") || w.starts_with(L"\\\\.\\")) return w;
    const bool rooted = (w.size() >= 3 && w[1] == L':' && w[2] == L'\\') || w.starts_with(L"\\\\");
    if (rooted && w.size() < kShortPath) return w;
    const std::string full = rooted_absolute_path(path);
    if (full.size() < kShortPath) return w;
    if (full.starts_with("//")) return L"\\\\?\\UNC\\" + wide(std::string_view(full).substr(2));
    if (full.size() >= 3 && full[1] == ':') return L"\\\\?\\" + wide(full);
    return w;
}

std::string narrow(const wchar_t* w) {
    const int n = ::WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<std::size_t>(n > 0 ? n - 1 : 0), '\0');
    if (n > 1) ::WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), n, nullptr, nullptr);
    for (char& c : s) if (c == '\\') c = '/';
    return s;
}

std::int64_t filetime_ns(FILETIME ft) {
    ULARGE_INTEGER u{};
    u.LowPart = ft.dwLowDateTime;
    u.HighPart = ft.dwHighDateTime;
    return (static_cast<std::int64_t>(u.QuadPart) - 116444736000000000LL) * 100;
}

struct RenameInfoEx {  // FILE_RENAME_INFO with its Flags member, which older SDK headers hide
    DWORD flags;
    HANDLE root;
    DWORD name_bytes;
    WCHAR name[1];
};
static_assert(offsetof(RenameInfoEx, root) == offsetof(FILE_RENAME_INFO, RootDirectory) && offsetof(RenameInfoEx, name_bytes) == offsetof(FILE_RENAME_INFO, FileNameLength) && offsetof(RenameInfoEx, name) == offsetof(FILE_RENAME_INFO, FileName));
constexpr DWORD kRenameReplaceIfExists = 0x1;  // FILE_RENAME_FLAG_REPLACE_IF_EXISTS
constexpr DWORD kRenamePosixSemantics = 0x2;   // FILE_RENAME_FLAG_POSIX_SEMANTICS
constexpr auto kFileRenameInfoEx = static_cast<FILE_INFO_BY_HANDLE_CLASS>(22);  // FileRenameInfoEx

bool transient(DWORD e) { return e == ERROR_SHARING_VIOLATION || e == ERROR_USER_MAPPED_FILE || e == ERROR_ACCESS_DENIED; }

// a temp file's handle lives on under the target's name until it closes: read sharing lets a reader open the new file meanwhile
constexpr DWORD kRenamedShare = FILE_SHARE_READ;
std::atomic<std::uint64_t> g_read_retries{0}, g_rename_fallbacks{0};
std::atomic<bool> g_fallback_said{false};

// SetFileInformationByHandle rejects a relative name with a root handle. Keep that handle on both native paths.
DWORD rename_relative(HANDLE h, RenameInfoEx* info, DWORD bytes) {
    using SetInfo = NTSTATUS (NTAPI*)(HANDLE, PIO_STATUS_BLOCK, void*, ULONG, ULONG);
    static const HMODULE module = ::GetModuleHandleW(L"ntdll.dll");
    static const auto set = reinterpret_cast<SetInfo>(reinterpret_cast<void*>(::GetProcAddress(module, "NtSetInformationFile")));
    static const auto error = reinterpret_cast<decltype(&::RtlNtStatusToDosError)>(reinterpret_cast<void*>(::GetProcAddress(module, "RtlNtStatusToDosError")));
    if (set == nullptr || error == nullptr) return ERROR_PROC_NOT_FOUND;
    constexpr ULONG rename_ex = 65, rename = 10;  // FileRenameInformationEx, FileRenameInformation
    IO_STATUS_BLOCK io{};
    const NTSTATUS status = set(h, &io, info, bytes, (info->flags & kRenamePosixSemantics) != 0 ? rename_ex : rename);
    if (status == 0) return ERROR_SUCCESS;
    if (static_cast<ULONG>(status) == 0xc0000003u) return ERROR_NOT_SUPPORTED;  // STATUS_INVALID_INFO_CLASS
    return error(status);
}

// Close the temp file, replacing a full path or a leaf in the held folder.
bool place_over(HANDLE h, const std::wstring& tmp, const std::wstring& target, HANDLE folder = nullptr) {
    const std::size_t bytes = sizeof(RenameInfoEx) + target.size() * sizeof(wchar_t);
    std::vector<std::uint64_t> buffer((bytes + 7) / 8, 0);  // 8-byte aligned for the HANDLE member
    RenameInfoEx* info = reinterpret_cast<RenameInfoEx*>(buffer.data());
    info->flags = kRenameReplaceIfExists | kRenamePosixSemantics;
    info->root = folder;
    info->name_bytes = static_cast<DWORD>(target.size() * sizeof(wchar_t));
    std::memcpy(info->name, target.c_str(), info->name_bytes);
    bool fallback = false;
    DWORD failed = ERROR_SUCCESS;
    for (int attempt = 0; attempt < 100; ++attempt) {
        DWORD e = ERROR_SUCCESS;
        if (folder != nullptr) e = rename_relative(h, info, static_cast<DWORD>(bytes));
        else if (!::SetFileInformationByHandle(h, kFileRenameInfoEx, info, static_cast<DWORD>(bytes))) e = ::GetLastError();
        if (e == ERROR_SUCCESS) { ::CloseHandle(h); return true; }
        failed = e;
        if (!fallback && (e == ERROR_INVALID_PARAMETER || e == ERROR_NOT_SUPPORTED)) {
            fallback = true;
            g_rename_fallbacks.fetch_add(1, std::memory_order_relaxed);
            if (!g_fallback_said.exchange(true))
                core::emit(core::Severity::Warning, "platform", "replacing open files is unavailable here. If saving fails, close other programs using the file and retry.");
            if (folder == nullptr) break;
            info->flags = kRenameReplaceIfExists;
            continue;
        }
        if (!transient(e)) break;
        ::Sleep(10);
    }
    ::CloseHandle(h);
    if (fallback && folder == nullptr) {
        for (int attempt = 0; attempt < 100; ++attempt) {
            if (::MoveFileExW(tmp.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return true;
            failed = ::GetLastError();
            if (!transient(failed)) break;
            ::Sleep(10);
        }
    }
    ::DeleteFileW(tmp.c_str());
    ::SetLastError(failed);
    return false;
}

bool commit_over(HANDLE h, const std::wstring& tmp, const std::wstring& target, HANDLE folder = nullptr) {
    if (!::FlushFileBuffers(h)) {
        const detail::KeepSystemError keep;
        ::CloseHandle(h);
        ::DeleteFileW(tmp.c_str());
        return false;
    }
    return place_over(h, tmp, target, folder);
}

// This thread's token for TOKEN_QUERY: its impersonation token (opened as the process, which may always open it), else the process token.
HANDLE open_own_token(bool& impersonating) {
    HANDLE token = nullptr;
    impersonating = ::OpenThreadToken(::GetCurrentThread(), TOKEN_QUERY, TRUE, &token) != 0;
    if (impersonating) return token;
    if (::GetLastError() != ERROR_NO_TOKEN) return nullptr;
    return ::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &token) != 0 ? token : nullptr;
}

// Whether this thread acts as an administrator: its token is elevated and holds the Administrators group enabled, not deny-only.
bool acting_as_administrator() {
    bool impersonating = false;
    const HANDLE token = open_own_token(impersonating);
    if (token == nullptr) return false;
    TOKEN_ELEVATION elevation{};
    DWORD size = 0;
    alignas(SID) BYTE administrators[SECURITY_MAX_SID_SIZE] = {};
    DWORD bytes = sizeof(administrators);
    BOOL member = FALSE;
    // CheckTokenMembership takes an impersonation token, or nullptr for a copy of the process token
    const bool acting = ::GetTokenInformation(token, TokenElevation, &elevation, sizeof(elevation), &size) != 0 && elevation.TokenIsElevated != 0 &&
                        ::CreateWellKnownSid(WinBuiltinAdministratorsSid, nullptr, administrators, &bytes) != 0 &&
                        ::CheckTokenMembership(impersonating ? token : nullptr, administrators, &member) != 0 && member != FALSE;
    ::CloseHandle(token);
    return acting;
}

// The owner an owner-only file may have: the user, or the Administrators group (by SID) while this thread acts as an administrator.
bool owner_accepted(PSID owner, PSID user) {
    if (owner == nullptr) return false;
    if (::EqualSid(owner, user) != 0) return true;
    return ::IsWellKnownSid(owner, WinBuiltinAdministratorsSid) != 0 && acting_as_administrator();
}

// An access list granting the user of this process everything and nobody else anything, inherited below a directory and by nothing from above.
struct OwnerOnly {
    std::vector<std::uint8_t> user;  // TOKEN_USER with its SID
    std::vector<std::uint8_t> list;  // the ACL
    SECURITY_DESCRIPTOR descriptor{};
    SECURITY_ATTRIBUTES attributes{};
    bool make(bool directory) {
        bool impersonating = false;
        const HANDLE token = open_own_token(impersonating);
        if (token == nullptr) return false;
        DWORD size = 0;
        (void)::GetTokenInformation(token, TokenUser, nullptr, 0, &size);
        user.assign(size, 0);
        const bool got = size != 0 && ::GetTokenInformation(token, TokenUser, user.data(), size, &size) != 0;
        ::CloseHandle(token);
        if (!got) return false;
        PSID sid = reinterpret_cast<TOKEN_USER*>(user.data())->User.Sid;
        const DWORD bytes = static_cast<DWORD>(sizeof(ACL) + sizeof(ACCESS_ALLOWED_ACE) + ::GetLengthSid(sid));
        list.assign(bytes, 0);
        PACL acl = reinterpret_cast<PACL>(list.data());
        const DWORD inherit = directory ? static_cast<DWORD>(OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE) : 0u;
        if (::InitializeAcl(acl, bytes, ACL_REVISION) == 0 || ::AddAccessAllowedAceEx(acl, ACL_REVISION, inherit, FILE_ALL_ACCESS, sid) == 0) return false;
        if (::InitializeSecurityDescriptor(&descriptor, SECURITY_DESCRIPTOR_REVISION) == 0 || ::SetSecurityDescriptorDacl(&descriptor, TRUE, acl, FALSE) == 0) return false;
        // the user owns what is created, also in an elevated process, whose default owner is the Administrators group
        if (::SetSecurityDescriptorOwner(&descriptor, sid, FALSE) == 0) return false;
        if (::SetSecurityDescriptorControl(&descriptor, SE_DACL_PROTECTED, SE_DACL_PROTECTED) == 0) return false;
        attributes.nLength = sizeof(attributes);
        attributes.lpSecurityDescriptor = &descriptor;
        attributes.bInheritHandle = FALSE;
        return true;
    }
    [[nodiscard]] PACL acl() { return reinterpret_cast<PACL>(list.data()); }
    [[nodiscard]] PSID user_sid() { return reinterpret_cast<TOKEN_USER*>(user.data())->User.Sid; }
    // whether a descriptor's access list is protected and its one entry is this user
    [[nodiscard]] bool holds(PSECURITY_DESCRIPTOR sd, PACL dacl) {
        SECURITY_DESCRIPTOR_CONTROL control = 0;
        DWORD revision = 0;
        bool only = ::GetSecurityDescriptorControl(sd, &control, &revision) != 0 && (control & SE_DACL_PROTECTED) != 0 && dacl != nullptr && dacl->AceCount == 1;
        void* ace = nullptr;
        if (only && ::GetAce(dacl, 0, &ace) != 0 && static_cast<ACE_HEADER*>(ace)->AceType == ACCESS_ALLOWED_ACE_TYPE)
            only = ::EqualSid(reinterpret_cast<PSID>(&static_cast<ACCESS_ALLOWED_ACE*>(ace)->SidStart), user_sid()) != 0;
        else only = false;
        return only;
    }
    // whether the object of `h` has an accepted owner and holds this user's list alone
    [[nodiscard]] bool owns_alone(HANDLE h) {
        PSID owner = nullptr;
        PACL dacl = nullptr;
        PSECURITY_DESCRIPTOR sd = nullptr;
        if (::GetSecurityInfo(h, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION, &owner, nullptr, &dacl, nullptr, &sd) != ERROR_SUCCESS) return false;
        const bool only = owner_accepted(owner, user_sid()) && holds(sd, dacl);
        ::LocalFree(sd);
        return only;
    }
};

// Whether `sid` is the token's owner or a group it may own objects with, as the Administrators group of an elevated process.
bool token_may_own(PSID sid) {
    bool impersonating = false;
    const HANDLE token = open_own_token(impersonating);
    if (token == nullptr) return false;
    const auto read = [&](TOKEN_INFORMATION_CLASS what, std::vector<std::uint8_t>& out) {
        DWORD size = 0;
        (void)::GetTokenInformation(token, what, nullptr, 0, &size);
        out.assign(size, 0);
        return size != 0 && ::GetTokenInformation(token, what, out.data(), size, &size) != 0;
    };
    std::vector<std::uint8_t> owner, groups;
    bool found = read(TokenOwner, owner) && ::EqualSid(reinterpret_cast<TOKEN_OWNER*>(owner.data())->Owner, sid) != 0;
    if (!found && read(TokenGroups, groups)) {
        const auto* list = reinterpret_cast<const TOKEN_GROUPS*>(groups.data());
        for (DWORD k = 0; k < list->GroupCount && !found; ++k)
            found = (list->Groups[k].Attributes & SE_GROUP_OWNER) != 0 && ::EqualSid(list->Groups[k].Sid, sid) != 0;
    }
    ::CloseHandle(token);
    return found;
}

// An account as an error names it: DOMAIN\name and the SID string, either one when the other cannot be read.
std::string account_text(PSID sid) {
    wchar_t name[256] = {}, domain[256] = {};
    DWORD name_size = 256, domain_size = 256;
    SID_NAME_USE use{};
    std::string out;
    if (::LookupAccountSidW(nullptr, sid, name, &name_size, domain, &domain_size, &use) != 0) out = narrow(domain) + "\\" + narrow(name);
    LPWSTR text = nullptr;
    if (::ConvertSidToStringSidW(sid, &text) != 0) {
        out += (out.empty() ? "" : " ") + std::string("(") + narrow(text) + ")";
        ::LocalFree(text);
    }
    return out.empty() ? std::string("an account whose SID cannot be read") : out;
}

// The object at the name itself, a reparse point never followed, a folder included.
HANDLE open_at_name(const std::wstring& w, DWORD access) {
    return ::CreateFileW(w.c_str(), access, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                         FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
}

// a symbolic link, a junction or another reparse point that names another file; a cloud placeholder, a deduplicated or compressed file names none
bool names_another(const FILE_ATTRIBUTE_TAG_INFO& tag) {
    return (tag.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0 && detail::reparse_tag_names_another(tag.ReparseTag);
}

bool held_directory(HANDLE h) {
    FILE_ATTRIBUTE_TAG_INFO tag{};
    if (::GetFileInformationByHandleEx(h, FileAttributeTagInfo, &tag, sizeof tag) != 0)
        return (tag.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 && !names_another(tag);
    // Without tag support accept only ordinary directories on the same handle.
    BY_HANDLE_FILE_INFORMATION info{};
    return ::GetFileInformationByHandle(h, &info) != 0 &&
           (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) == FILE_ATTRIBUTE_DIRECTORY;
}

struct DispositionInfoEx {  // FILE_DISPOSITION_INFO_EX, which older SDK headers hide
    DWORD flags;
};
constexpr auto kFileDispositionInfoEx = static_cast<FILE_INFO_BY_HANDLE_CLASS>(21);  // FileDispositionInfoEx
constexpr DWORD kDispositionDelete = 0x1;           // FILE_DISPOSITION_FLAG_DELETE
constexpr DWORD kDispositionPosixSemantics = 0x2;   // FILE_DISPOSITION_FLAG_POSIX_SEMANTICS
constexpr DWORD kDispositionIgnoreReadOnly = 0x10;  // FILE_DISPOSITION_FLAG_IGNORE_READONLY_ATTRIBUTE

// Deletes the entry behind `h`, its name free at once while other handles stay open, a read-only file too; ERROR_SUCCESS or the error.
DWORD delete_by_handle(HANDLE h) {
    DispositionInfoEx posix{kDispositionDelete | kDispositionPosixSemantics | kDispositionIgnoreReadOnly};
    if (::SetFileInformationByHandle(h, kFileDispositionInfoEx, &posix, sizeof posix) != 0) return ERROR_SUCCESS;
    const DWORD e = ::GetLastError();
    if (e != ERROR_INVALID_PARAMETER && e != ERROR_NOT_SUPPORTED && e != ERROR_INVALID_FUNCTION) return e;
    // a volume without POSIX deletes (FAT, older ReFS, a share): the name goes when the last handle closes
    FILE_DISPOSITION_INFO legacy{TRUE};
    return ::SetFileInformationByHandle(h, FileDispositionInfo, &legacy, sizeof legacy) != 0 ? static_cast<DWORD>(ERROR_SUCCESS) : ::GetLastError();
}

}  // namespace

namespace {
// read_file_bounded's open and read; `error` the failing call's
bool read_opened(std::string_view path, std::uint64_t max_bytes, std::vector<std::uint8_t>& out, DWORD& error) {
    // FILE_SHARE_DELETE: a writer may swap a new file in; FILE_SHARE_WRITE: an appended file
    HANDLE h = ::CreateFileW(wide_path(path).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) { error = ::GetLastError(); return false; }
    LARGE_INTEGER size{};
    if (!::GetFileSizeEx(h, &size)) { error = ::GetLastError(); ::CloseHandle(h); return false; }
    if (size.QuadPart < 0 || static_cast<std::uint64_t>(size.QuadPart) > max_bytes) { error = ERROR_FILE_TOO_LARGE; ::CloseHandle(h); return false; }
    out.resize(static_cast<std::size_t>(size.QuadPart));
    std::size_t done = 0;
    while (done < out.size()) {
        DWORD n = 0;
        const DWORD want = static_cast<DWORD>(std::min<std::size_t>(out.size() - done, 1u << 30));
        if (!::ReadFile(h, out.data() + done, want, &n, nullptr)) { error = ::GetLastError(); ::CloseHandle(h); return false; }
        if (n == 0) break;
        done += n;
    }
    ::CloseHandle(h);
    out.resize(done);
    if (!out.empty()) core::profile_point(core::TraceKind::Counter, "file-read-bytes", "platform", static_cast<std::int64_t>(out.size()));
    detail::count_file_read(out.size());
    return true;
}
}  // namespace

bool read_file_bounded(std::string_view path, std::uint64_t max_bytes, std::vector<std::uint8_t>& out) {
    if (detail::refused_path(path, detail::FileUse::Read)) return false;
    if (const detail::MountHit m = detail::mounted(path)) {
        FileInfo info;
        if (!detail::mount_stat(m, info) || info.size > max_bytes) return false;
        return detail::mount_read(m, out) && out.size() <= max_bytes;
    }
    DWORD error = ERROR_SUCCESS;
    bool ok = false;
    {
        JAGE_PROFILE_ZONE("file.read", "platform");
        ok = read_opened(path, max_bytes, out, error);
    }
    // the failing call's error, past the zone's end and the handle's close
    if (!ok) ::SetLastError(error);
    return ok;
}

detail::KeepSystemError::KeepSystemError() noexcept : error_(::GetLastError()) {}
detail::KeepSystemError::~KeepSystemError() { ::SetLastError(error_); }

namespace {
std::string system_words(DWORD err) {
    wchar_t text[512];
    DWORD n = ::FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, err, 0, text, 512, nullptr);
    while (n > 0 && (text[n - 1] == L'\r' || text[n - 1] == L'\n' || text[n - 1] == L' ' || text[n - 1] == L'.')) --n;
    text[n] = L'\0';
    return (n > 0 ? narrow(text) : std::string("no text for it")) + " (error " + std::to_string(err) + ")";
}
}  // namespace

std::string read_failure(std::string_view path) {
    const DWORD err = ::GetLastError();
    if (refused_by_confinement()) return "it lies outside the folders this MCP server may use";
    if (detail::mounted(path)) return "the mounted package does not hold it, or its entry does not read";
    return system_words(err);
}

std::string write_failure(std::string_view path) {
    const DWORD err = ::GetLastError();
    if (refused_by_confinement()) return "it lies outside the folders this MCP server may use";
    if (const detail::MountHit m = detail::mounted(path)) return "it lies below " + m.root + ", a read-only mount";
    if (std::string why; newer_engine_file(path, why)) return why;
    return system_words(err);
}

bool read_disk_file(std::string_view path, std::vector<std::uint8_t>& out) {
    JAGE_PROFILE_ZONE("file.read", "platform");
    DWORD error = ERROR_SUCCESS;
    return read_opened(path, ~std::uint64_t{0}, out, error);
}

std::optional<bool> detail::read_stream(std::string_view path, std::vector<std::uint8_t>& out) {
    if (detail::refused_path(path, detail::FileUse::Read)) return false;
    if (detail::mounted(path)) return {};
    const HANDLE h = ::CreateFileW(wide_path(path).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return {};
    if (::GetFileType(h) == FILE_TYPE_DISK) { ::CloseHandle(h); return {}; }
    out.clear();
    std::uint8_t part[65536];
    DWORD n = 0;
    bool more = false;
    while ((more = ::ReadFile(h, part, sizeof part, &n, nullptr) != 0) && n > 0) out.insert(out.end(), part, part + n);
    const bool ended = more || ::GetLastError() == ERROR_BROKEN_PIPE || ::GetLastError() == ERROR_HANDLE_EOF;
    ::CloseHandle(h);
    return ended;
}

bool read_file(std::string_view path, std::vector<std::uint8_t>& out) {
    if (detail::refused_path(path, detail::FileUse::Read)) return false;
    return read_file_bounded(path, ~std::uint64_t{0}, out);
}

void detail::set_gone_folder(std::string_view folder) {
    g_gone.store(nullptr, std::memory_order_release);
    if (folder.empty()) return;
    const std::string given = rooted_absolute_path(folder), resolved = resolved_path(folder);
    g_gone.store(new GoneFolder{given, resolved.empty() ? given : resolved}, std::memory_order_release);
}

detail::ReplaceCounts detail::replace_counts() noexcept {
    return {g_read_retries.load(std::memory_order_relaxed), g_rename_fallbacks.load(std::memory_order_relaxed)};
}

bool read_file_below(std::string_view root, std::string_view relative, std::uint64_t max_bytes, std::vector<std::uint8_t>& out, BelowRead mode) {
    if (detail::refused_path(join(root, relative), detail::FileUse::Read)) return false;
    constexpr int kReadRetries = 20;
    out.clear();
    if (detail::mounted(join(root, relative))) return false;
    JAGE_PROFILE_ZONE("file.read", "platform");
    // each folder held without delete sharing until the file is read, so none on the way is renamed or replaced meanwhile
    std::vector<HANDLE> held;
    const auto release = [&] { for (const HANDLE h : held) ::CloseHandle(h); };
    std::string at(root);
    HANDLE h = ::CreateFileW(wide_path(at).c_str(), FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    held.push_back(h);
    std::size_t i = 0;
    for (;;) {
        const std::size_t j = std::min(relative.find('/', i), relative.size());
        const std::string_view part = relative.substr(i, j - i);
        if (part.empty() || part == "." || part == "..") { release(); return false; }
        at = join(at, part);
        const bool leaf = j == relative.size();
        const DWORD access = leaf ? static_cast<DWORD>(GENERIC_READ) : static_cast<DWORD>(FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES);
        const DWORD share = leaf ? static_cast<DWORD>(FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE) : static_cast<DWORD>(FILE_SHARE_READ | FILE_SHARE_WRITE);
        const DWORD flags = leaf ? static_cast<DWORD>(FILE_FLAG_OPEN_REPARSE_POINT) : static_cast<DWORD>(FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS);
        h = ::CreateFileW(wide_path(at).c_str(), access, share, nullptr, OPEN_EXISTING, flags, nullptr);
        // a replace that went the MoveFileExW way, or another program's writer: a few short waits, each counted
        for (int attempt = 0; leaf && h == INVALID_HANDLE_VALUE && attempt < kReadRetries; ++attempt) {
            const DWORD e = ::GetLastError();
            if (e != ERROR_SHARING_VIOLATION && e != ERROR_ACCESS_DENIED) break;
            g_read_retries.fetch_add(1, std::memory_order_relaxed);
            ::Sleep(1);
            h = ::CreateFileW(wide_path(at).c_str(), access, share, nullptr, OPEN_EXISTING, flags, nullptr);
        }
        if (h == INVALID_HANDLE_VALUE) { release(); return false; }
        held.push_back(h);
        BY_HANDLE_FILE_INFORMATION info{};
        FILE_ATTRIBUTE_TAG_INFO tag{};
        const bool plain = ::GetFileInformationByHandle(h, &info) != 0 && ::GetFileInformationByHandleEx(h, FileAttributeTagInfo, &tag, sizeof tag) != 0 &&
                           (leaf ? (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0 : !names_another(tag)) && ((info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) == !leaf;
        if (!plain) { release(); return false; }
        if (!leaf) { i = j + 1; continue; }
        const std::uint64_t size = (static_cast<std::uint64_t>(info.nFileSizeHigh) << 32) | info.nFileSizeLow;
        const bool head = mode == BelowRead::Head;
        bool ok = head || (info.nNumberOfLinks <= 1 && size <= max_bytes);
        if (ok) out.resize(static_cast<std::size_t>(head ? std::min(size, max_bytes) : size));
        std::size_t done = 0;
        while (ok && done < out.size()) {
            DWORD n = 0;
            const DWORD want = static_cast<DWORD>(std::min<std::size_t>(out.size() - done, std::size_t{1} << 30));
            ok = ::ReadFile(h, out.data() + done, want, &n, nullptr) != 0;
            if (ok && n == 0) break;
            done += n;
        }
        release();
        out.resize(ok ? done : 0);
        if (!out.empty()) core::profile_point(core::TraceKind::Counter, "file-read-bytes", "platform", static_cast<std::int64_t>(out.size()));
        detail::count_file_read(out.size());
        return ok;
    }
}

bool read_text(std::string_view path, std::string& out) {
    if (detail::refused_path(path, detail::FileUse::Read)) return false;
    std::vector<std::uint8_t> bytes;
    if (read_file(path, bytes)) {
        out.assign(reinterpret_cast<const char*>(bytes.data()), bytes.size());
        return true;
    }
    // the buffer freed before the read's error is put back, so the caller's GetLastError is the read's
    const DWORD error = ::GetLastError();
    std::vector<std::uint8_t>().swap(bytes);
    ::SetLastError(error);
    return false;
}

namespace {
bool write_whole(std::string_view path, std::span<const std::uint8_t> data) {
    const std::wstring target = wide_path(path);
    const std::wstring tmp = wide_path(temp_sibling(path));
    HANDLE h = ::CreateFileW(tmp.c_str(), GENERIC_WRITE | DELETE, kRenamedShare, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    std::size_t done = 0;
    while (done < data.size()) {
        DWORD n = 0;
        const DWORD want = static_cast<DWORD>(std::min<std::size_t>(data.size() - done, 1u << 30));
        if (!::WriteFile(h, data.data() + done, want, &n, nullptr)) {
            const detail::KeepSystemError keep;
            ::CloseHandle(h);
            ::DeleteFileW(tmp.c_str());
            return false;
        }
        done += n;
    }
    detail::flush_pause(path);
    return commit_over(h, tmp, target);
}
}  // namespace

bool write_file(std::string_view path, std::span<const std::uint8_t> data) {
    if (detail::refused_path(path, detail::FileUse::Write)) return false;
    if (const detail::MountHit m = detail::mounted(path)) return detail::refuse_write(m, path, "write");
    if (detail::newer_engine_wrote(path)) return false;
    if (const std::optional<bool> r = detail::route_write(path, data)) return *r;
    detail::write_pause(path);
    DWORD failed = ERROR_SUCCESS;
    {
        JAGE_PROFILE_ZONE("file.write", "platform");
        if (write_whole(path, data)) return true;
        failed = ::GetLastError();
    }
    // the failing call's error, past the zone's end
    ::SetLastError(failed);
    return detail::refuse_full_disk(path, data.size());
}

std::string temp_sibling(std::string_view path) {
    static std::atomic<std::uint64_t> counter{0};
    return std::string(path) + ".tmp-" + std::to_string(::GetCurrentProcessId()) + "-" + std::to_string(counter.fetch_add(1, std::memory_order_relaxed));
}

namespace {
bool replace_with(std::string_view from, std::string_view to, bool flush) {
    if (detail::refused_path(from, detail::FileUse::WriteLink)) return false;
    if (detail::refused_path(to, detail::FileUse::WriteLink)) return false;
    if (const detail::MountHit m = detail::mounted(to)) { (void)remove_file(from); return detail::refuse_write(m, to, "replace"); }
    if (detail::newer_engine_wrote(to)) { (void)remove_file(from); return false; }
    JAGE_PROFILE_ZONE("file.replace", "platform");
    const std::wstring f = wide_path(from);
    HANDLE h = ::CreateFileW(f.c_str(), GENERIC_WRITE | DELETE, kRenamedShare, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) { ::DeleteFileW(f.c_str()); return false; }
    if (!flush) return place_over(h, f, wide_path(to));
    detail::flush_pause(to);
    return commit_over(h, f, wide_path(to));
}
}  // namespace

bool replace_file(std::string_view from, std::string_view to) { return replace_with(from, to, true); }
bool replace_flushed_file(std::string_view from, std::string_view to) { return replace_with(from, to, false); }

bool write_text(std::string_view path, std::string_view text) {
    return write_file(path, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(text.data()), text.size()));
}

bool exists(std::string_view path) {
    if (detail::refused_path(path, detail::FileUse::Look)) return false;
    if (const detail::MountHit m = detail::mounted(path)) { FileInfo info; return detail::mount_stat(m, info); }
    return ::GetFileAttributesW(wide_path(path).c_str()) != INVALID_FILE_ATTRIBUTES;
}

bool is_directory(std::string_view path) {
    if (detail::refused_path(path, detail::FileUse::Look)) return false;
    if (const detail::MountHit m = detail::mounted(path)) return detail::mount_is_directory(m);
    const DWORD a = ::GetFileAttributesW(wide_path(path).c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

std::string canonical_path(std::string_view path) {
    if (detail::refused_path(path, detail::FileUse::Look)) return {};
    if (detail::mounted(path) || !exists(path)) return {};
    wchar_t* full = ::_wfullpath(nullptr, wide(path).c_str(), 0);
    if (full == nullptr) {
        std::string out = rooted_absolute_path(path);  // beyond _MAX_PATH, which _wfullpath allocates
        for (char& c : out) if (c == '/') c = '\\';
        return out;
    }
    const int n = ::WideCharToMultiByte(CP_UTF8, 0, full, -1, nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<std::size_t>(n > 0 ? n - 1 : 0), '\0');
    if (n > 1) ::WideCharToMultiByte(CP_UTF8, 0, full, -1, out.data(), n, nullptr, nullptr);
    std::free(full);
    return out;
}

bool is_regular_file(std::string_view path) {
    if (detail::refused_path(path, detail::FileUse::Look)) return false;
    if (detail::mounted(path)) return false;
    const DWORD a = ::GetFileAttributesW(wide_path(path).c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DEVICE)) == 0;
}

bool is_link(std::string_view path) {
    if (detail::refused_path(path, detail::FileUse::LookLink)) return false;
    if (detail::mounted(path)) return false;
    std::wstring w = wide_path(path);
    while (w.size() > 3 && (w.back() == L'\\' || w.back() == L'/')) w.pop_back();
    const DWORD a = ::GetFileAttributesW(w.c_str());
    if (a == INVALID_FILE_ATTRIBUTES || (a & FILE_ATTRIBUTE_REPARSE_POINT) == 0) return false;
    WIN32_FIND_DATAW fd{};
    HANDLE h = ::FindFirstFileW(w.c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return false;
    ::FindClose(h);
    return (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0 &&
           (fd.dwReserved0 == IO_REPARSE_TAG_SYMLINK || fd.dwReserved0 == IO_REPARSE_TAG_MOUNT_POINT);
}

detail::EntryKind detail::entry_kind(std::string_view path) {
    std::wstring w = wide_path(path);
    while (w.size() > 3 && w.back() == L'\\') w.pop_back();
    const DWORD a = ::GetFileAttributesW(w.c_str());
    if (a == INVALID_FILE_ATTRIBUTES) {
        const DWORD e = ::GetLastError();
        if (e == ERROR_INVALID_NAME) return EntryKind::Invalid;
        return e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND ? EntryKind::Missing : EntryKind::Unknown;
    }
    if ((a & FILE_ATTRIBUTE_REPARSE_POINT) == 0) return EntryKind::Plain;
    return is_link(path) ? EntryKind::Link : EntryKind::Reparse;
}

bool stat(std::string_view path, FileInfo& out) {
    if (detail::refused_path(path, detail::FileUse::Look)) return false;
    if (const detail::MountHit m = detail::mounted(path)) return detail::mount_stat(m, out);
    return stat_beneath(path, path, out);
}
namespace {
// the file at `path` itself through one handle: a name surrogate is refused, any other reparse point (a cloud placeholder, a deduplicated or
// compressed file) is opened as its file by a second open that must reach the same file index
HANDLE open_no_link(std::string_view path, DWORD access) {
    const std::wstring w = wide_path(path);
    const DWORD share = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
    const HANDLE h = ::CreateFileW(w.c_str(), access, share, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) return h;
    FILE_ATTRIBUTE_TAG_INFO tag{};
    BY_HANDLE_FILE_INFORMATION first{};
    if (::GetFileInformationByHandleEx(h, FileAttributeTagInfo, &tag, sizeof tag) == 0 || ::GetFileInformationByHandle(h, &first) == 0 ||
        (tag.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 || names_another(tag)) {
        ::CloseHandle(h);
        return INVALID_HANDLE_VALUE;
    }
    if ((tag.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0) return h;
    const HANDLE data = ::CreateFileW(w.c_str(), access, share, nullptr, OPEN_EXISTING, 0, nullptr);
    BY_HANDLE_FILE_INFORMATION second{};
    const bool same = data != INVALID_HANDLE_VALUE && ::GetFileInformationByHandle(data, &second) != 0 && second.dwVolumeSerialNumber == first.dwVolumeSerialNumber &&
                      second.nFileIndexHigh == first.nFileIndexHigh && second.nFileIndexLow == first.nFileIndexLow;
    ::CloseHandle(h);
    if (same) return data;
    if (data != INVALID_HANDLE_VALUE) ::CloseHandle(data);
    return INVALID_HANDLE_VALUE;
}

FILETIME as_filetime(const LARGE_INTEGER& t) {
    FILETIME out{};
    out.dwLowDateTime = t.LowPart;
    out.dwHighDateTime = static_cast<DWORD>(t.HighPart);
    return out;
}

bool handle_identity(HANDLE h, FileIdentity& out) {
    BY_HANDLE_FILE_INFORMATION info{};
    FILE_BASIC_INFO basic{};
    if (::GetFileInformationByHandle(h, &info) == 0 || ::GetFileInformationByHandleEx(h, FileBasicInfo, &basic, sizeof basic) == 0 ||
        (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
        return false;
    out.size = (static_cast<std::uint64_t>(info.nFileSizeHigh) << 32) | info.nFileSizeLow;
    out.modified_ns = filetime_ns(info.ftLastWriteTime);
    out.changed_ns = filetime_ns(as_filetime(basic.ChangeTime));
    out.volume = info.dwVolumeSerialNumber;
    out.file = (static_cast<std::uint64_t>(info.nFileIndexHigh) << 32) | info.nFileIndexLow;
    return true;
}
}  // namespace

bool stat_with_change_time(std::string_view path, FileInfo& out) {
    if (!stat(path, out)) return false;
    if (detail::mounted(path)) return true;
    // the entry itself, as stat reads it
    const HANDLE h = ::CreateFileW(wide_path(path).c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                   FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) return true;
    FILE_BASIC_INFO basic{};
    if (::GetFileInformationByHandleEx(h, FileBasicInfo, &basic, sizeof basic) != 0 && basic.ChangeTime.QuadPart != 0) out.changed_ns = filetime_ns(as_filetime(basic.ChangeTime));
    ::CloseHandle(h);
    return true;
}

bool file_identity(std::string_view path, FileIdentity& out) {
    if (detail::refused_path(path, detail::FileUse::Look)) return false;
    out = {};
    const HANDLE h = open_no_link(path, FILE_READ_ATTRIBUTES);
    if (h == INVALID_HANDLE_VALUE) return false;
    const bool ok = handle_identity(h, out);
    ::CloseHandle(h);
    if (!ok) out = {};
    return ok;
}

bool read_file_identity(std::string_view path, std::uint64_t max_bytes, std::vector<std::uint8_t>& out, FileIdentity& id) {
    if (detail::refused_path(path, detail::FileUse::Read)) return false;
    out.clear();
    id = {};
    if (detail::mounted(path)) return false;
    const HANDLE h = open_no_link(path, GENERIC_READ | FILE_READ_ATTRIBUTES);
    if (h == INVALID_HANDLE_VALUE) return false;
    FileIdentity after;
    bool ok = handle_identity(h, id) && id.size <= max_bytes;
    if (ok) {
        out.resize(static_cast<std::size_t>(id.size));
        std::size_t done = 0;
        while (ok && done < out.size()) {
            DWORD n = 0;
            const DWORD want = static_cast<DWORD>(std::min<std::size_t>(out.size() - done, std::size_t{1} << 30));
            ok = ::ReadFile(h, out.data() + done, want, &n, nullptr) != 0;
            if (ok && n == 0) break;
            done += n;
        }
        ok = ok && done == out.size() && handle_identity(h, after) && after == id;
    }
    ::CloseHandle(h);
    if (!ok) {
        out.clear();
        id = {};
    }
    return ok;
}

bool stat_beneath(std::string_view path, std::string_view root, FileInfo& out) {
    if (detail::refused_path(path, detail::FileUse::Look)) return false;
    if (const detail::MountHit m = detail::mounted_beneath(path, root)) return detail::mount_stat(m, out);
    out = {};
    WIN32_FILE_ATTRIBUTE_DATA d{};
    if (!::GetFileAttributesExW(wide_path(path).c_str(), GetFileExInfoStandard, &d)) return false;
    out.name = std::string(file_name(path));
    out.size = (static_cast<std::uint64_t>(d.nFileSizeHigh) << 32) | d.nFileSizeLow;
    out.modified_ns = filetime_ns(d.ftLastWriteTime);
    out.directory = (d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    return true;
}

bool create_directories(std::string_view path) {
    if (detail::refused_path(path, detail::FileUse::Write)) return false;
    if (const detail::MountHit m = detail::mounted(path)) return detail::mount_is_directory(m) || detail::refuse_write(m, path, "create the directory");
    if (const std::optional<bool> r = detail::route_make(path)) return *r;
    const std::string p = normalize(path);
    for (std::size_t i = 1; i <= p.size(); ++i) {
        if (i == p.size() || p[i] == '/') {
            const std::string part = p.substr(0, i);
            if (part.size() <= 2 && part.size() >= 1 && part.back() == ':') continue;  // drive letter
            if (!::CreateDirectoryW(wide_path(part).c_str(), nullptr) && ::GetLastError() != ERROR_ALREADY_EXISTS) return false;
        }
    }
    return is_directory(p);
}

bool remove_file(std::string_view path) {
    if (detail::refused_path(path, detail::FileUse::WriteLink)) return false;
    if (const detail::MountHit m = detail::mounted(path)) return detail::refuse_write(m, path, "remove");
    if (const std::optional<bool> r = detail::route_remove(path, false)) return *r;
    detail::remove_pause(path);
    const std::wstring w = wide_path(path);
    if (::DeleteFileW(w.c_str()) != 0) return true;
    if (::GetLastError() != ERROR_ACCESS_DENIED) return false;
    // before Windows 11 24H2 DeleteFile refuses a mapped file; a read-only one and a folder stay refused
    const HANDLE h = ::CreateFileW(w.c_str(), DELETE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DispositionInfoEx posix{kDispositionDelete | kDispositionPosixSemantics};
    const bool gone_now = ::SetFileInformationByHandle(h, kFileDispositionInfoEx, &posix, sizeof posix) != 0;
    ::CloseHandle(h);
    return gone_now;
}

HeldFolder::~HeldFolder() { close(); }

void HeldFolder::close() noexcept {
    if (handle_ != -1) ::CloseHandle(reinterpret_cast<HANDLE>(handle_));
    handle_ = -1;
    path_.clear();
}

bool HeldFolder::open(std::string_view path, std::string& error) {
    if (detail::refused_path(path, detail::FileUse::Read)) { error = detail::outside_text(path); return false; }
    close();
    const std::string p(path);
    // held without delete sharing, so the folder is neither renamed nor replaced while it is held
    const HANDLE h = ::CreateFileW(wide_path(p).c_str(), FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                                   FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        const DWORD e = ::GetLastError();
        error = "the folder " + detail::quoted(p) + " cannot be opened (Windows error " + std::to_string(e) + ")";
        return false;
    }
    if (!held_directory(h)) {
        ::CloseHandle(h);
        error = "the folder " + detail::quoted(p) + " is a link or no folder";
        return false;
    }
    handle_ = reinterpret_cast<std::intptr_t>(h);
    path_ = p;
    return true;
}

namespace {
// Both handles name one file: the volume and the 128-bit file id.
bool same_file_id(HANDLE a, HANDLE b) {
    FILE_ID_INFO first{};
    FILE_ID_INFO second{};
    return ::GetFileInformationByHandleEx(a, FileIdInfo, &first, sizeof first) != 0 && ::GetFileInformationByHandleEx(b, FileIdInfo, &second, sizeof second) != 0 &&
           first.VolumeSerialNumber == second.VolumeSerialNumber && std::memcmp(&first.FileId, &second.FileId, sizeof first.FileId) == 0;
}

void close_all(std::vector<HANDLE>& handles) noexcept {
    for (const HANDLE h : handles) ::CloseHandle(h);
    handles.clear();
}

// Each folder of `folder` ("a/b") below the held `root` held without delete sharing, made where missing with `make`, one naming another file refused;
// the innermost handle (`root` for an empty `folder`) and its path in `at`, or null with `error`.
HANDLE hold_folders(HANDLE root, const std::string& root_path, std::string_view folder, bool make, std::vector<HANDLE>& held, std::string& at, std::string& error,
                    bool* missing = nullptr) {
    at = root_path;
    HANDLE last = root;
    for (std::size_t i = 0; i < folder.size();) {
        const std::size_t j = std::min(folder.find('/', i), folder.size());
        const std::string_view part = folder.substr(i, j - i);
        if (part.empty() || part == "." || part == "..") { error = "path " + detail::quoted(folder) + " names no folder below " + detail::quoted(root_path); return nullptr; }
        at = join(at, part);
        const std::wstring w = wide_path(at);
        const auto open_folder = [&w] {
            return ::CreateFileW(w.c_str(), FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                                 FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
        };
        HANDLE h = open_folder();
        DWORD e = h == INVALID_HANDLE_VALUE ? ::GetLastError() : static_cast<DWORD>(ERROR_SUCCESS);
        if (h == INVALID_HANDLE_VALUE && (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND) && make && (::CreateDirectoryW(w.c_str(), nullptr) != 0 || ::GetLastError() == ERROR_ALREADY_EXISTS)) {
            h = open_folder();
            e = h == INVALID_HANDLE_VALUE ? ::GetLastError() : static_cast<DWORD>(ERROR_SUCCESS);
        }
        if (h == INVALID_HANDLE_VALUE) {
            if (missing != nullptr) *missing = e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND;
            error = "the folder " + detail::quoted(at) + " cannot be opened (Windows error " + std::to_string(e) + ")";
            return nullptr;
        }
        held.push_back(h);
        if (!held_directory(h)) {
            error = "the folder " + detail::quoted(at) + " is a link or no folder now";
            return nullptr;
        }
        last = h;
        i = j + 1;
    }
    return last;
}

// The tree at `at`, whose folders above are held, removed: a link or junction as itself, a folder held without delete sharing while its entries go.
bool remove_tree_held(const std::string& at, std::string& error) {
    const HANDLE h = ::CreateFileW(wide_path(at).c_str(), DELETE | FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                                   FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        const DWORD e = ::GetLastError();
        if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND) return true;
        error = "cannot remove " + detail::quoted(at) + " (Windows error " + std::to_string(e) + ")";
        return false;
    }
    FILE_ATTRIBUTE_TAG_INFO tag{};
    bool ok = ::GetFileInformationByHandleEx(h, FileAttributeTagInfo, &tag, sizeof tag) != 0;
    if (ok && (tag.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 && !names_another(tag)) {
        WIN32_FIND_DATAW found{};
        const HANDLE find = ::FindFirstFileExW(wide_path(join(at, "*")).c_str(), FindExInfoBasic, &found, FindExSearchNameMatch, nullptr, 0);
        if (find != INVALID_HANDLE_VALUE) {
            do {
                const std::wstring entry(found.cFileName);
                if (entry == L"." || entry == L"..") continue;
                ok = remove_tree_held(join(at, narrow(entry.c_str())), error);
            } while (ok && ::FindNextFileW(find, &found) != 0);
            ::FindClose(find);
        }
    }
    const DWORD e = ok ? delete_by_handle(h) : static_cast<DWORD>(ERROR_SUCCESS);
    ::CloseHandle(h);
    if (ok && e != ERROR_SUCCESS) {
        error = "cannot remove " + detail::quoted(at) + " (Windows error " + std::to_string(e) + ")";
        return false;
    }
    if (!ok && error.empty()) error = "cannot read the attributes of " + detail::quoted(at);
    return ok;
}
}  // namespace

bool HeldFolder::same(std::string_view path) const {
    if (handle_ == -1) return false;
    const HANDLE now = ::CreateFileW(wide_path(path).c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (now == INVALID_HANDLE_VALUE) return false;
    const bool match = same_file_id(reinterpret_cast<HANDLE>(handle_), now);
    ::CloseHandle(now);
    return match;
}

bool HeldFolder::remove_below(std::string_view relative, std::string& error, bool folder) const {
    const std::string full = join(path_, relative), name = "path " + detail::quoted(relative);
    if (handle_ == -1) { error = name + ": no folder is held"; return false; }
    if (detail::refused_path(full, detail::FileUse::WriteLink)) { error = detail::outside_text(full); return false; }
    if (const detail::MountHit m = detail::mounted(full)) return detail::refuse_write(m, full, "remove");
    detail::remove_pause(full);
    std::string_view on_the_way;
    std::string leaf, at, why;
    if (!detail::split_below(relative, on_the_way, leaf)) { error = name + " names no entry below " + detail::quoted(path_); return false; }
    // each folder on the way held without delete sharing until the entry is gone, so none is renamed or replaced meanwhile
    std::vector<HANDLE> parts;
    if (hold_folders(reinterpret_cast<HANDLE>(handle_), path_, on_the_way, false, parts, at, why) == nullptr) {
        close_all(parts);
        error = name + ": " + why;
        return false;
    }
    const HANDLE h = ::CreateFileW(wide_path(join(at, leaf)).c_str(), DELETE | FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                   FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    FILE_ATTRIBUTE_TAG_INFO tag{};
    bool ok = h != INVALID_HANDLE_VALUE && ::GetFileInformationByHandleEx(h, FileAttributeTagInfo, &tag, sizeof tag) != 0;
    const bool link = names_another(tag), directory = (tag.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    // a link or junction goes as itself, a file as it is; with `folder` only a folder that names no other, which must be empty
    ok = ok && !(folder ? (link || !directory) : (!link && directory));
    const DWORD e = ok ? delete_by_handle(h) : static_cast<DWORD>(ERROR_SUCCESS);
    if (h != INVALID_HANDLE_VALUE) ::CloseHandle(h);
    close_all(parts);
    if (ok && e == ERROR_SUCCESS) return true;
    error = "cannot remove " + detail::quoted(full) + (e != ERROR_SUCCESS ? " (Windows error " + std::to_string(e) + ")" : folder ? ": no empty folder" : ": no file or link");
    return false;
}

bool HeldFolder::write_below(std::string_view relative, std::span<const std::uint8_t> data, std::string& error, bool) const {
    const std::string full = join(path_, relative), name = "path " + detail::quoted(relative);
    if (handle_ == -1) { error = name + ": no folder is held"; return false; }
    if (detail::refused_path(full, detail::FileUse::Write)) { error = detail::outside_text(full); return false; }
    if (const detail::MountHit m = detail::mounted(full)) return detail::refuse_write(m, full, "write");
    if (std::string newer; detail::newer_engine_wrote(full, &newer)) { error = full + ": " + newer; return false; }
    JAGE_PROFILE_ZONE("file.write", "platform");
    detail::write_pause(full);
    std::string_view on_the_way;
    std::string leaf, at, why;
    if (!detail::split_below(relative, on_the_way, leaf)) { error = name + " names no file"; return false; }
    std::vector<HANDLE> parts;
    const HANDLE dir = hold_folders(reinterpret_cast<HANDLE>(handle_), path_, on_the_way, true, parts, at, why);
    if (dir == nullptr) {
        close_all(parts);
        error = name + ": " + why;
        return false;
    }
    const std::wstring tmp = wide_path(temp_sibling(join(at, leaf)));
    const HANDLE h = ::CreateFileW(tmp.c_str(), GENERIC_WRITE | DELETE, kRenamedShare, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    bool ok = h != INVALID_HANDLE_VALUE;
    for (std::size_t done = 0; ok && done < data.size();) {
        DWORD n = 0;
        const DWORD want = static_cast<DWORD>(std::min<std::size_t>(data.size() - done, std::size_t{1} << 30));
        ok = ::WriteFile(h, data.data() + done, want, &n, nullptr) != 0;
        done += n;
    }
    if (ok) {
        ok = commit_over(h, tmp, wide(leaf), dir);
    } else if (h != INVALID_HANDLE_VALUE) {
        ::CloseHandle(h);
        ::DeleteFileW(tmp.c_str());
    }
    close_all(parts);
    if (!ok) error = "cannot write " + full + detail::full_disk(full, data.size());
    return ok;
}

bool HeldFolder::create_below(std::string_view relative, std::span<const std::uint8_t> data, bool& there, std::string& error) const {
    const std::string full = join(path_, relative), name = "path " + detail::quoted(relative);
    there = false;
    if (handle_ == -1) { error = name + ": no folder is held"; return false; }
    if (detail::refused_path(full, detail::FileUse::Write)) { error = detail::outside_text(full); return false; }
    if (const detail::MountHit m = detail::mounted(full)) return detail::refuse_write(m, full, "create");
    detail::write_pause(full);
    std::string_view on_the_way;
    std::string leaf, at, why;
    if (!detail::split_below(relative, on_the_way, leaf)) { error = name + " names no file"; return false; }
    std::vector<HANDLE> parts;
    if (hold_folders(reinterpret_cast<HANDLE>(handle_), path_, on_the_way, true, parts, at, why) == nullptr) {
        close_all(parts);
        error = name + ": " + why;
        return false;
    }
    const std::wstring w = wide_path(join(at, leaf));
    const HANDLE h = ::CreateFileW(w.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        const DWORD e = ::GetLastError();
        there = e == ERROR_FILE_EXISTS || e == ERROR_ALREADY_EXISTS;
    }
    bool ok = h != INVALID_HANDLE_VALUE;
    for (std::size_t done = 0; ok && done < data.size();) {
        DWORD n = 0;
        const DWORD want = static_cast<DWORD>(std::min<std::size_t>(data.size() - done, std::size_t{1} << 30));
        ok = ::WriteFile(h, data.data() + done, want, &n, nullptr) != 0;
        done += n;
    }
    ok = ok && ::FlushFileBuffers(h) != 0;
    if (h != INVALID_HANDLE_VALUE) {
        ::CloseHandle(h);
        if (!ok) ::DeleteFileW(w.c_str());
    }
    close_all(parts);
    if (!ok) error = "cannot create " + full + (there ? ": something is at its name" : detail::full_disk(full, data.size()));
    return ok;
}

bool HeldFolder::copy_below(std::string_view from, std::string_view relative, bool& there, bool* cloned, std::string& error) const {
    if (detail::refused_path(from, detail::FileUse::Read)) { error = detail::outside_text(from); return false; }
    const std::string full = join(path_, relative), name = "path " + detail::quoted(relative);
    there = false;
    if (cloned != nullptr) *cloned = false;
    if (handle_ == -1) { error = name + ": no folder is held"; return false; }
    if (detail::refused_path(full, detail::FileUse::Write)) { error = detail::outside_text(full); return false; }
    if (const detail::MountHit m = detail::mounted(full)) return detail::refuse_write(m, full, "copy");
    detail::write_pause(full);
    std::string_view on_the_way;
    std::string leaf, at, why;
    if (!detail::split_below(relative, on_the_way, leaf)) { error = name + " names no file"; return false; }
    if (detail::mounted(from)) {
        std::vector<std::uint8_t> bytes;
        if (!read_file(from, bytes)) { error = "cannot read " + std::string(from); return false; }
        return create_below(relative, bytes, there, error);
    }
    std::vector<HANDLE> parts;
    if (hold_folders(reinterpret_cast<HANDLE>(handle_), path_, on_the_way, true, parts, at, why) == nullptr) {
        close_all(parts);
        error = name + ": " + why;
        return false;
    }
    // the folders on the way are held, so the copy by the path lands in them; the system clones where the volume does
    const std::string target = join(at, leaf);
    bool ok = ::CopyFileExW(wide_path(from).c_str(), wide_path(target).c_str(), nullptr, nullptr, nullptr, COPY_FILE_FAIL_IF_EXISTS) != 0;
    if (!ok) {
        const DWORD e = ::GetLastError();
        there = e == ERROR_FILE_EXISTS || e == ERROR_ALREADY_EXISTS;
    }
    if (ok && !sync_file(target)) {
        (void)::DeleteFileW(wide_path(target).c_str());
        ok = false;
    }
    close_all(parts);
    if (!ok) {
        FileInfo info;
        const std::uint64_t bytes = stat(from, info) ? info.size : 0;
        error = "cannot copy " + std::string(from) + " to " + full + (there ? ": something is at its name" : detail::full_disk(full, bytes));
    }
    return ok;
}

bool HeldFolder::make_below(std::string_view relative, std::string& error) const {
    if (handle_ == -1) { error = "path " + detail::quoted(relative) + ": no folder is held"; return false; }
    std::vector<HANDLE> parts;
    std::string at, why;
    const bool made = hold_folders(reinterpret_cast<HANDLE>(handle_), path_, relative, true, parts, at, why) != nullptr;
    close_all(parts);
    if (!made) error = "path " + detail::quoted(relative) + ": " + why;
    return made;
}

bool HeldFolder::mark_executable_below(std::string_view relative, std::string& error) const {
    const std::string full = join(path_, relative);
    if (handle_ == -1 || !exists(full)) { error = "cannot mark " + full + " executable"; return false; }
    return true;
}

bool HeldFolder::remove_tree_below(std::string_view relative, std::string& error) const {
    const std::string full = join(path_, relative), name = "path " + detail::quoted(relative);
    if (handle_ == -1) { error = name + ": no folder is held"; return false; }
    if (detail::refused_path(full, detail::FileUse::WriteLink)) { error = detail::outside_text(full); return false; }
    if (const detail::MountHit m = detail::mounted(full)) return detail::refuse_write(m, full, "remove");
    JAGE_PROFILE_ZONE("file.remove-tree", "platform");
    detail::remove_pause(full);
    std::string_view on_the_way;
    std::string leaf, at, why;
    if (!detail::split_below(relative, on_the_way, leaf)) { error = name + " names no entry below " + detail::quoted(path_); return false; }
    std::vector<HANDLE> parts;
    bool missing = false;
    if (hold_folders(reinterpret_cast<HANDLE>(handle_), path_, on_the_way, false, parts, at, why, &missing) == nullptr) {
        close_all(parts);
        if (missing) return true;
        error = name + ": " + why;
        return false;
    }
    const bool removed = remove_tree_held(join(at, leaf), error);
    close_all(parts);
    return removed;
}

bool remove_directory(std::string_view path) {
    if (detail::refused_path(path, detail::FileUse::WriteLink)) return false;
    if (const detail::MountHit m = detail::mounted(path)) return detail::refuse_write(m, path, "remove the directory");
    if (const std::optional<bool> r = detail::route_remove_tree(path)) return *r;
    JAGE_PROFILE_ZONE("file.remove-tree", "platform");
    if (is_link(path)) return remove_link(path);  // a junction or link goes, never what it points to
    std::vector<FileInfo> entries;
    if (!list_directory(path, entries)) return false;
    for (const FileInfo& e : entries) {
        const std::string child = join(path, e.name);
        if (is_link(child)) { if (!remove_link(child)) return false; continue; }
        if (e.directory) { if (!remove_directory(child)) return false; continue; }
        // read-only files (git's object store) refuse DeleteFile until the attribute is cleared
        (void)::SetFileAttributesW(wide_path(child).c_str(), FILE_ATTRIBUTE_NORMAL);
        if (!remove_file(child)) return false;
    }
    const std::wstring wp = wide_path(path);
    const DWORD attrs = ::GetFileAttributesW(wp.c_str());
    if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_READONLY) != 0)
        (void)::SetFileAttributesW(wp.c_str(), attrs & ~static_cast<DWORD>(FILE_ATTRIBUTE_READONLY));
    return ::RemoveDirectoryW(wp.c_str()) != 0;
}

bool remove_empty_directory(std::string_view path) {
    if (detail::refused_path(path, detail::FileUse::WriteLink)) return false;
    if (const detail::MountHit m = detail::mounted(path)) return detail::refuse_write(m, path, "remove the directory");
    if (const std::optional<bool> r = detail::route_remove(path, true)) return *r;
    if (path.empty() || is_link(path)) return false;
    return ::RemoveDirectoryW(wide_path(path).c_str()) != 0;
}

namespace {
bool rename_transient(DWORD e, const std::wstring& source, const std::wstring& target) {
    if (e == ERROR_SHARING_VIOLATION || e == ERROR_LOCK_VIOLATION || e == ERROR_USER_MAPPED_FILE) return true;
    if (e != ERROR_ACCESS_DENIED) return false;
    const DWORD attrs = ::GetFileAttributesW(target.c_str());
    if (attrs != INVALID_FILE_ATTRIBUTES) return (attrs & (FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_DIRECTORY)) == 0;
    // a folder stays while another program, such as a scanner, has one of its files open
    const DWORD from = ::GetFileAttributesW(source.c_str());
    return from != INVALID_FILE_ATTRIBUTES && (from & FILE_ATTRIBUTE_DIRECTORY) != 0;
}
}  // namespace

bool rename(std::string_view from, std::string_view to, std::string* error) {
    if (detail::refused_path(from, detail::FileUse::WriteLink)) { if (error != nullptr) *error = detail::outside_text(from); return false; }
    if (detail::refused_path(to, detail::FileUse::WriteLink)) { if (error != nullptr) *error = detail::outside_text(to); return false; }
    if (const detail::MountHit m = detail::mounted(from)) {
        if (error != nullptr) *error = "read-only mount renaming " + std::string(from) + " to " + std::string(to);
        return detail::refuse_write(m, from, "rename");
    }
    if (const detail::MountHit m = detail::mounted(to)) {
        if (error != nullptr) *error = "read-only mount renaming " + std::string(from) + " to " + std::string(to);
        return detail::refuse_write(m, to, "rename onto");
    }
    if (std::string newer; detail::newer_engine_wrote(to, &newer)) {
        if (error != nullptr) *error = std::string(to) + ": " + newer;
        return false;
    }
    const std::wstring f = wide_path(from), t = wide_path(to);
    DWORD last_err = 0;
    // transient locks (sharing/lock violation, mapped file, access denied on an existing writable target or for a folder) clear within a short window; permanent errors fail at once
    for (int attempt = 0; attempt < 200; ++attempt) {
        if (::MoveFileExW(f.c_str(), t.c_str(), MOVEFILE_REPLACE_EXISTING) != 0) return true;
        last_err = ::GetLastError();
        if (!rename_transient(last_err, f, t)) break;
        ::Sleep(10);
    }
    if (error != nullptr) *error = "Win32 error " + std::to_string(last_err) + " renaming " + std::string(from) + " to " + std::string(to);
    return false;
}

bool detail::list_names(std::string_view path, std::vector<FileInfo>& out) { return list_directory(path, out); }
bool list_directory(std::string_view path, std::vector<FileInfo>& out, std::vector<std::string>* unseen) {
    if (detail::refused_path(path, detail::FileUse::Read)) return false;
    if (const detail::MountHit m = detail::mounted(path)) { out.clear(); return m.tree->list(m.relative, out); }
    return list_directory_beneath(path, {}, out, unseen);
}
namespace {
// The listing by the folder's handle, whose entries hold the change time; false where the volume does not answer it.
bool list_with_change_time(std::string_view path, std::vector<FileInfo>& out) {
    const HANDLE h = ::CreateFileW(wide_path(path).c_str(), FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    std::vector<std::uint64_t> block(8192);
    const DWORD bytes = static_cast<DWORD>(block.size() * sizeof(std::uint64_t));
    while (::GetFileInformationByHandleEx(h, FileFullDirectoryInfo, block.data(), bytes) != 0) {
        const std::uint8_t* at = static_cast<const std::uint8_t*>(static_cast<const void*>(block.data()));
        for (;;) {
            const FILE_FULL_DIR_INFO* e = static_cast<const FILE_FULL_DIR_INFO*>(static_cast<const void*>(at));
            FileInfo info;
            info.name = narrow(std::wstring(e->FileName, e->FileNameLength / sizeof(wchar_t)).c_str());
            if (info.name != "." && info.name != "..") {
                if (!out.empty() && detail::listing_breaks(path)) {
                    ::CloseHandle(h);
                    return false;
                }
                info.size = static_cast<std::uint64_t>(e->EndOfFile.QuadPart);
                info.modified_ns = filetime_ns(as_filetime(e->LastWriteTime));
                if (e->ChangeTime.QuadPart != 0) info.changed_ns = filetime_ns(as_filetime(e->ChangeTime));
                info.directory = (e->FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
                // a reparse point's entry holds its tag where another file's holds the size of its extended attributes
                info.link = (e->FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0 && (e->EaSize == IO_REPARSE_TAG_SYMLINK || e->EaSize == IO_REPARSE_TAG_MOUNT_POINT);
                out.push_back(std::move(info));
            }
            if (e->NextEntryOffset == 0) break;
            at += e->NextEntryOffset;
        }
    }
    const bool whole = ::GetLastError() == ERROR_NO_MORE_FILES;
    ::CloseHandle(h);
    std::sort(out.begin(), out.end(), [](const FileInfo& a, const FileInfo& b) { return a.name < b.name; });
    return whole;
}
}  // namespace
// the listing follows no link, so a dangling one is in it already
bool list_directory_all(std::string_view path, std::vector<FileInfo>& out) {
    if (detail::refused_path(path, detail::FileUse::Read)) return false;
    return list_directory(path, out);
}
bool list_directory_beneath(std::string_view path, std::string_view root, std::vector<FileInfo>& out, [[maybe_unused]] std::vector<std::string>* unseen) {
    if (detail::refused_path(path, detail::FileUse::Read)) return false;
    if (const detail::MountHit m = root.empty() ? detail::mounted(path) : detail::mounted_beneath(path, root)) { out.clear(); return m.tree->list(m.relative, out); }
    JAGE_PROFILE_ZONE("file.list", "platform");
    out.clear();
    if (list_with_change_time(path, out)) return true;
    out.clear();
    WIN32_FIND_DATAW fd{};
    HANDLE h = ::FindFirstFileW((wide_path(path) + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return false;
    bool whole = true;
    do {
        const std::string name = narrow(fd.cFileName);
        if (name == "." || name == "..") continue;
        if (!out.empty() && detail::listing_breaks(path)) { whole = false; break; }
        FileInfo info;
        info.name = name;
        info.size = (static_cast<std::uint64_t>(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow;
        info.modified_ns = filetime_ns(fd.ftLastWriteTime);
        info.directory = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        info.link = (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0 && (fd.dwReserved0 == IO_REPARSE_TAG_SYMLINK || fd.dwReserved0 == IO_REPARSE_TAG_MOUNT_POINT);
        out.push_back(std::move(info));
    } while (::FindNextFileW(h, &fd) != 0);
    // read before another call sets it: any end but this one is a read error
    whole = whole && ::GetLastError() == ERROR_NO_MORE_FILES;
    ::FindClose(h);
    std::sort(out.begin(), out.end(), [](const FileInfo& a, const FileInfo& b) { return a.name < b.name; });
    return whole;
}

enum class Expect : std::uint8_t { Directory, Either };

// Makes the user the owner and the only entry of the object at `p`, through handles of the name itself; a change only when one is due.
bool narrow_to_user(const std::string& p, Expect expect, const std::string& who, FILE_ID_INFO* narrowed = nullptr) {
    // one handle of the name itself: a junction or link is refused, and owner and list are read and set on this object only
    const std::wstring w = wide_path(p);
    const HANDLE h = open_at_name(w, READ_CONTROL | FILE_READ_ATTRIBUTES);
    if (h == INVALID_HANDLE_VALUE) {
        const unsigned long error = ::GetLastError();
        core::emit(core::Severity::Error, "platform", who + ": " + p + " cannot be opened to read its owner (Windows error " + std::to_string(error) + ")");
        return false;
    }
    BY_HANDLE_FILE_INFORMATION info{};
    bool ok = ::GetFileInformationByHandle(h, &info) != 0 && (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0;
    if (ok && narrowed != nullptr && ::GetFileInformationByHandleEx(h, FileIdInfo, narrowed, sizeof *narrowed) == 0) {
        const unsigned long error = ::GetLastError();
        core::emit(core::Severity::Error, "platform", who + ": the file id of " + p + " cannot be read (Windows error " + std::to_string(error) + ")");
        ok = false;
    }
    const bool directory = (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    ok = ok && (expect == Expect::Either || directory);
    OwnerOnly owner;
    ok = ok && owner.make(directory);
    PSID current = nullptr;
    PACL dacl = nullptr;
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (ok) {
        const DWORD got = ::GetSecurityInfo(h, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION, &current, nullptr, &dacl, nullptr, &sd);
        if (got != ERROR_SUCCESS)
            core::emit(core::Severity::Error, "platform", who + ": the owner and access list of " + p + " cannot be read (Windows error " + std::to_string(got) + ")");
        ok = got == ERROR_SUCCESS && current != nullptr;
    }
    const bool mine = ok && ::EqualSid(current, owner.user_sid()) != 0;
    if (ok && !mine && !token_may_own(current)) {
        core::emit(core::Severity::Error, "platform", who + ": " + p + " is owned by " + account_text(current) +
                                                          ", neither this user nor a group this process may own with; its owner and access list stay as they are");
        ok = false;
    } else if (ok && (!mine || !owner.holds(sd, dacl))) {
        DWORD access = READ_CONTROL | FILE_READ_ATTRIBUTES | WRITE_DAC;
        SECURITY_INFORMATION what = DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION;
        if (!mine) {
            access |= WRITE_OWNER;
            what |= OWNER_SECURITY_INFORMATION;
        }
        // a second open of the same object, checked by its file id, kind and owner
        const HANDLE o = open_at_name(w, access);
        if (o == INVALID_HANDLE_VALUE) {
            const unsigned long error = ::GetLastError();
            core::emit(core::Severity::Error, "platform", who + ": " + p + ", owned by " + account_text(current) + ", cannot be opened to set its " +
                                                              (mine ? "access list" : "owner and access list") + " (Windows error " + std::to_string(error) + ")");
            ok = false;
        } else {
            FILE_ID_INFO first{};
            FILE_ID_INFO second{};
            BY_HANDLE_FILE_INFORMATION again{};
            PSID now = nullptr;
            PSECURITY_DESCRIPTOR now_sd = nullptr;
            DWORD failed = ERROR_SUCCESS;
            if (::GetFileInformationByHandleEx(h, FileIdInfo, &first, sizeof first) == 0 || ::GetFileInformationByHandleEx(o, FileIdInfo, &second, sizeof second) == 0 ||
                ::GetFileInformationByHandle(o, &again) == 0)
                failed = ::GetLastError();
            else
                failed = ::GetSecurityInfo(o, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION, &now, nullptr, nullptr, nullptr, &now_sd);
            const bool same = failed == ERROR_SUCCESS && first.VolumeSerialNumber == second.VolumeSerialNumber &&
                              std::memcmp(&first.FileId, &second.FileId, sizeof first.FileId) == 0 && ((again.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) == directory &&
                              (again.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0 && now != nullptr && ::EqualSid(now, current) != 0;
            if (failed != ERROR_SUCCESS) {
                core::emit(core::Severity::Error, "platform", who + ": " + p + " cannot be checked after its second open (Windows error " +
                                                                  std::to_string(failed) + "); its owner and access list stay as they are");
                ok = false;
            } else if (!same) {
                core::emit(core::Severity::Error, "platform", who + ": " + p +
                                                                  " was replaced, became a reparse point or changed its owner between its two opens; its owner and access list stay as they are");
                ok = false;
            } else {
                const DWORD applied = ::SetSecurityInfo(o, SE_FILE_OBJECT, what, mine ? nullptr : owner.user_sid(), nullptr, owner.acl(), nullptr);
                if (applied != ERROR_SUCCESS)
                    core::emit(core::Severity::Error, "platform", who + ": " + p + " keeps its " + (mine ? "access list" : "owner and access list") +
                                                                      " (Windows error " + std::to_string(applied) + ")");
                ok = applied == ERROR_SUCCESS;
            }
            if (now_sd != nullptr) ::LocalFree(now_sd);
            ::CloseHandle(o);
        }
    }
    if (sd != nullptr) ::LocalFree(sd);
    ::CloseHandle(h);
    return ok;
}

bool set_executable(std::string_view path) {
    if (detail::refused_path(path, detail::FileUse::Write)) return false;
    if (const std::optional<bool> r = detail::route_executable(path)) return *r;
    return exists(path);  // Windows runs any .exe
}
bool rename_new(std::string_view from, std::string_view to, bool* exists_out, std::string* error) {
    if (detail::refused_path(from, detail::FileUse::WriteLink)) { if (error != nullptr) *error = detail::outside_text(from); return false; }
    if (detail::refused_path(to, detail::FileUse::WriteLink)) { if (error != nullptr) *error = detail::outside_text(to); return false; }
    if (exists_out != nullptr) *exists_out = false;
    if (detail::mounted(from) || detail::mounted(to)) return rename(from, to, error);
    const std::wstring f = wide_path(from), t = wide_path(to);
    DWORD last = 0;
    for (int attempt = 0; attempt < 200; ++attempt) {
        if (::MoveFileExW(f.c_str(), t.c_str(), 0) != 0) return true;
        last = ::GetLastError();
        if (last != ERROR_SHARING_VIOLATION && last != ERROR_LOCK_VIOLATION && last != ERROR_ACCESS_DENIED) break;
        if (last == ERROR_ACCESS_DENIED && ::GetFileAttributesW(t.c_str()) != INVALID_FILE_ATTRIBUTES) { last = ERROR_ALREADY_EXISTS; break; }
        ::Sleep(10);
    }
    if (exists_out != nullptr) *exists_out = last == ERROR_ALREADY_EXISTS || last == ERROR_FILE_EXISTS;
    if (error != nullptr) *error = "Windows error " + std::to_string(last) + " renaming " + std::string(from) + " to " + std::string(to);
    return false;
}
bool copy_file(std::string_view from, std::string_view to, bool* cloned) {
    if (detail::refused_path(from, detail::FileUse::Read)) return false;
    if (detail::refused_path(to, detail::FileUse::Write)) return false;
    if (cloned != nullptr) *cloned = false;  // CopyFile does not say whether the volume cloned
    if (const std::optional<bool> r = detail::route_copy(from, to, cloned)) return *r;
    if (detail::mounted(from) || detail::mounted(to)) return false;
    if (::CopyFileExW(wide_path(from).c_str(), wide_path(to).c_str(), nullptr, nullptr, nullptr, COPY_FILE_FAIL_IF_EXISTS) == 0) {
        const DWORD e = ::GetLastError();
        FileInfo info;
        if (e != ERROR_FILE_EXISTS && e != ERROR_ALREADY_EXISTS) (void)detail::refuse_full_disk(to, stat(from, info) ? info.size : 0);
        ::SetLastError(e);
        return false;
    }
    if (sync_file(to)) return true;
    (void)::DeleteFileW(wide_path(to).c_str());
    return false;
}
bool clones_files(std::string_view) { return false; }
std::string detail::volume_serial(std::string_view folder) {
    const HANDLE h = ::CreateFileW(wide_path(folder).c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE) return {};
    BY_HANDLE_FILE_INFORMATION info{};
    const bool ok = ::GetFileInformationByHandle(h, &info) != 0;
    ::CloseHandle(h);
    return ok ? std::to_string(info.dwVolumeSerialNumber) : std::string();
}
bool on_local_volume(std::string_view path) {
    wchar_t root[MAX_PATH + 1]{};
    if (!exists(path) || ::GetVolumePathNameW(wide_path(path).c_str(), root, MAX_PATH) == 0) return false;
    const UINT kind = ::GetDriveTypeW(root);
    return kind == DRIVE_FIXED || kind == DRIVE_REMOVABLE || kind == DRIVE_RAMDISK;
}
bool sync_file(std::string_view path) {
    if (detail::refused_path(path, detail::FileUse::Write)) return false;
    const HANDLE h = ::CreateFileW(wide_path(path).c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return ::GetLastError() == ERROR_ACCESS_DENIED && (::GetFileAttributesW(wide_path(path).c_str()) & FILE_ATTRIBUTE_READONLY) != 0;  // a read-only copy: closed, the system writes it
    detail::flush_pause(path);
    const bool ok = ::FlushFileBuffers(h) != 0;
    ::CloseHandle(h);
    return ok;
}
bool writable(std::string_view path) {
    if (detail::refused_path(path, detail::FileUse::Look)) return false;
    if (detail::mounted(path)) return false;
    const DWORD attrs = ::GetFileAttributesW(wide_path(path).c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && ((attrs & FILE_ATTRIBUTE_DIRECTORY) != 0 || (attrs & FILE_ATTRIBUTE_READONLY) == 0);
}
std::uint32_t file_mode(std::string_view) { return 0; }
bool set_file_mode(std::string_view, std::uint32_t) { return true; }

bool set_read_only(std::string_view path) {
    if (detail::refused_path(path, detail::FileUse::Write)) return false;
    if (const detail::MountHit m = detail::mounted(path)) return detail::refuse_write(m, path, "make read-only");
    const std::wstring w = wide_path(path);
    const DWORD attrs = ::GetFileAttributesW(w.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && ::SetFileAttributesW(w.c_str(), attrs | FILE_ATTRIBUTE_READONLY) != 0;
}
namespace {
// A file's read-only attribute cleared through one handle of the name, which must still be the object narrowed; a folder or a writable file stays as it is.
bool clear_read_only(const std::string& p, const FILE_ID_INFO& narrowed) {
    const HANDLE h = open_at_name(wide_path(p), FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES);
    if (h == INVALID_HANDLE_VALUE) {
        const unsigned long error = ::GetLastError();
        core::emit(core::Severity::Error, "platform", "set_owner_only: " + p + " cannot be opened to clear its read-only attribute (Windows error " + std::to_string(error) + ")");
        return false;
    }
    FILE_ID_INFO id{};
    if (::GetFileInformationByHandleEx(h, FileIdInfo, &id, sizeof id) == 0) {
        const unsigned long error = ::GetLastError();
        core::emit(core::Severity::Error, "platform", "set_owner_only: the file id of " + p + " cannot be read to clear its read-only attribute (Windows error " + std::to_string(error) + ")");
        ::CloseHandle(h);
        return false;
    }
    if (id.VolumeSerialNumber != narrowed.VolumeSerialNumber || std::memcmp(&id.FileId, &narrowed.FileId, sizeof id.FileId) != 0) {
        core::emit(core::Severity::Error, "platform", "set_owner_only: " + p + " was replaced after its owner and access list were set; its read-only attribute stays as it is");
        ::CloseHandle(h);
        return false;
    }
    FILE_BASIC_INFO basic{};
    bool ok = ::GetFileInformationByHandleEx(h, FileBasicInfo, &basic, sizeof basic) != 0 && (basic.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0;
    if (ok && (basic.FileAttributes & (FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_DIRECTORY)) == FILE_ATTRIBUTE_READONLY) {
        constexpr DWORD settable = FILE_ATTRIBUTE_ARCHIVE | FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_NOT_CONTENT_INDEXED | FILE_ATTRIBUTE_OFFLINE | FILE_ATTRIBUTE_SYSTEM |
                                   FILE_ATTRIBUTE_TEMPORARY | FILE_ATTRIBUTE_PINNED | FILE_ATTRIBUTE_UNPINNED | FILE_ATTRIBUTE_INTEGRITY_STREAM | FILE_ATTRIBUTE_NO_SCRUB_DATA;
        FILE_BASIC_INFO next{};
        next.FileAttributes = basic.FileAttributes & settable;
        if (next.FileAttributes == 0) next.FileAttributes = FILE_ATTRIBUTE_NORMAL;
        ok = ::SetFileInformationByHandle(h, FileBasicInfo, &next, sizeof next) != 0;
        if (!ok) {
            const unsigned long error = ::GetLastError();
            core::emit(core::Severity::Error, "platform", "set_owner_only: " + p + " keeps its read-only attribute (Windows error " + std::to_string(error) + ")");
        }
    }
    ::CloseHandle(h);
    return ok;
}
}  // namespace

bool set_owner_only(std::string_view path) {
    if (detail::refused_path(path, detail::FileUse::Write)) return false;
    if (const detail::MountHit m = detail::mounted(path)) return detail::refuse_write(m, path, "restrict");
    const std::string p = normalize(path);
    FILE_ID_INFO narrowed{};
    return exists(path) && narrow_to_user(p, Expect::Either, "set_owner_only", &narrowed) && clear_read_only(p, narrowed);
}

bool is_owner_only(std::string_view path) {
    if (detail::refused_path(path, detail::FileUse::Look)) return false;
    if (detail::mounted(path)) return false;
    // attributes, owner and list all come from one handle of the name itself
    const HANDLE h = open_at_name(wide_path(path), READ_CONTROL | FILE_READ_ATTRIBUTES);
    if (h == INVALID_HANDLE_VALUE) return false;
    BY_HANDLE_FILE_INFORMATION info{};
    OwnerOnly owner;
    const bool ok = ::GetFileInformationByHandle(h, &info) != 0 && (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0 &&
                    owner.make((info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) && owner.owns_alone(h);
    ::CloseHandle(h);
    return ok;
}

bool owned_by_another(std::string_view path) {
    if (detail::refused_path(path, detail::FileUse::Look) || detail::mounted(path)) return false;
    // an owner may always read who owns the object, so a refusal is an answer too
    const HANDLE h = open_at_name(wide_path(path), READ_CONTROL | FILE_READ_ATTRIBUTES);
    if (h == INVALID_HANDLE_VALUE) return ::GetLastError() == ERROR_ACCESS_DENIED;
    OwnerOnly user;
    PSID owner = nullptr;
    PSECURITY_DESCRIPTOR sd = nullptr;
    const bool read = user.make(false) && ::GetSecurityInfo(h, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION, &owner, nullptr, nullptr, nullptr, &sd) == ERROR_SUCCESS && owner != nullptr;
    const bool another = read && ::EqualSid(owner, user.user_sid()) == 0 && !token_may_own(owner);
    if (sd != nullptr) ::LocalFree(sd);
    ::CloseHandle(h);
    return another;
}

std::string process_user_sid() {
    OwnerOnly owner;
    LPWSTR text = nullptr;
    if (!owner.make(false) || ::ConvertSidToStringSidW(owner.user_sid(), &text) == 0) return {};
    std::string out = narrow(text);
    ::LocalFree(text);
    return out;
}

bool read_owner_only_bounded(std::string_view path, std::uint64_t max_bytes, std::vector<std::uint8_t>& out) {
    if (detail::refused_path(path, detail::FileUse::Read)) return false;
    if (detail::mounted(path)) return false;
    OwnerOnly owner;
    if (!owner.make(false)) return false;
    // the reparse point itself is opened, never what it names, and every check reads this handle
    HANDLE h = ::CreateFileW(wide_path(path).c_str(), GENERIC_READ | READ_CONTROL, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    BY_HANDLE_FILE_INFORMATION info{};
    const bool ok = ::GetFileInformationByHandle(h, &info) != 0 && (info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) == 0 && owner.owns_alone(h);
    LARGE_INTEGER size{};
    if (!ok || !::GetFileSizeEx(h, &size) || size.QuadPart < 0 || static_cast<std::uint64_t>(size.QuadPart) > max_bytes) { ::CloseHandle(h); return false; }
    out.resize(static_cast<std::size_t>(size.QuadPart));
    std::size_t done = 0;
    while (done < out.size()) {
        DWORD n = 0;
        const DWORD want = static_cast<DWORD>(std::min<std::size_t>(out.size() - done, 1u << 30));
        if (!::ReadFile(h, out.data() + done, want, &n, nullptr)) { ::CloseHandle(h); wipe(out); return false; }
        if (n == 0) break;
        done += n;
    }
    ::CloseHandle(h);
    out.resize(done);
    return true;
}

namespace {
// A key file's handle: one name, owned by the user or by Administrators when acting as one, and every allow entry, whatever it grants, names
// the owner, the user, SYSTEM or Administrators; an entry of another kind or a missing list refuses.
KeyFileFault key_fault(HANDLE h, KeyFileCheck* check) {
    BY_HANDLE_FILE_INFORMATION info{};
    if (::GetFileInformationByHandle(h, &info) == 0) return KeyFileFault::Open;
    if ((info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) return KeyFileFault::Link;
    if ((info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) return KeyFileFault::NotRegular;
    OwnerOnly user;
    if (!user.make(false)) return KeyFileFault::Open;
    PSID owner = nullptr;
    PACL dacl = nullptr;
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (::GetSecurityInfo(h, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION, &owner, nullptr, &dacl, nullptr, &sd) != ERROR_SUCCESS) return KeyFileFault::Open;
    KeyFileFault fault = KeyFileFault::None;
    if (!owner_accepted(owner, user.user_sid())) {
        fault = KeyFileFault::Owner;
        if (check != nullptr) {
            check->owner = owner != nullptr ? account_text(owner) : std::string("no owner");
            check->user = account_text(user.user_sid());
        }
    } else if (info.nNumberOfLinks > 1) {
        fault = KeyFileFault::Names;
    } else if (dacl == nullptr) {
        fault = KeyFileFault::Open;
    }
    for (DWORD k = 0; fault == KeyFileFault::None && k < dacl->AceCount; ++k) {
        void* ace = nullptr;
        if (::GetAce(dacl, k, &ace) == 0) { fault = KeyFileFault::Open; break; }
        const ACE_HEADER* head = static_cast<const ACE_HEADER*>(ace);
        if ((head->AceFlags & INHERIT_ONLY_ACE) != 0 || head->AceType == ACCESS_DENIED_ACE_TYPE) continue;
        if (head->AceType != ACCESS_ALLOWED_ACE_TYPE) { fault = KeyFileFault::Open; break; }
        const ACCESS_ALLOWED_ACE* allowed = static_cast<const ACCESS_ALLOWED_ACE*>(ace);
        if (allowed->Mask == 0) continue;
        PSID sid = reinterpret_cast<PSID>(const_cast<DWORD*>(&allowed->SidStart));
        const bool known = ::EqualSid(sid, owner) != 0 || ::EqualSid(sid, user.user_sid()) != 0 || ::IsWellKnownSid(sid, WinLocalSystemSid) != 0 ||
                           ::IsWellKnownSid(sid, WinBuiltinAdministratorsSid) != 0;
        if (!known) fault = KeyFileFault::Open;
    }
    ::LocalFree(sd);
    return fault;
}
}  // namespace

KeyFileCheck check_key_file(std::string_view path) {
    if (detail::refused_path(path, detail::FileUse::Look)) { KeyFileCheck outside; outside.fault = KeyFileFault::Missing; return outside; }
    KeyFileCheck c;
    if (detail::mounted(path)) { c.fault = KeyFileFault::NotRegular; return c; }
    const std::wstring w = wide_path(path);
    const DWORD attributes = ::GetFileAttributesW(w.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES) { c.fault = KeyFileFault::Missing; return c; }
    if ((attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) { c.fault = KeyFileFault::Link; return c; }
    const HANDLE h = open_at_name(w, READ_CONTROL | FILE_READ_ATTRIBUTES);
    if (h == INVALID_HANDLE_VALUE) { c.fault = KeyFileFault::Open; return c; }
    c.fault = key_fault(h, &c);
    ::CloseHandle(h);
    return c;
}

bool is_key_file(std::string_view path) {
    if (detail::refused_path(path, detail::FileUse::Look)) return false;
    return check_key_file(path).fault == KeyFileFault::None;
}

bool read_key_file(std::string_view path, std::uint64_t max_bytes, std::vector<std::uint8_t>& out) {
    if (detail::refused_path(path, detail::FileUse::Read)) return false;
    wipe(out);
    if (detail::mounted(path)) return false;
    HANDLE h = ::CreateFileW(wide_path(path).c_str(), GENERIC_READ | READ_CONTROL, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size{};
    const bool ok = key_fault(h, nullptr) == KeyFileFault::None && ::GetFileSizeEx(h, &size) != 0 && size.QuadPart >= 0 && static_cast<std::uint64_t>(size.QuadPart) <= max_bytes;
    if (!ok) { ::CloseHandle(h); return false; }
    out.resize(static_cast<std::size_t>(size.QuadPart));
    std::size_t done = 0;
    while (done < out.size()) {
        DWORD n = 0;
        const DWORD want = static_cast<DWORD>(std::min<std::size_t>(out.size() - done, 1u << 30));
        if (!::ReadFile(h, out.data() + done, want, &n, nullptr)) { ::CloseHandle(h); wipe(out); return false; }
        if (n == 0) break;
        done += n;
    }
    ::CloseHandle(h);
    out.resize(done);
    return true;
}

bool detail::create_private_directory(std::string_view path, bool& taken) {
    taken = false;
    if (detail::refused_path(path, detail::FileUse::Write)) return false;
    if (const detail::MountHit m = detail::mounted(path)) return detail::refuse_write(m, path, "create the directory");
    OwnerOnly owner;
    if (!owner.make(true)) return false;
    if (::CreateDirectoryW(wide_path(path).c_str(), &owner.attributes) != 0) return true;
    taken = ::GetLastError() == ERROR_ALREADY_EXISTS;
    return false;
}
bool create_private_directories(std::string_view path) {
    if (detail::refused_path(path, detail::FileUse::Write)) return false;
    if (const detail::MountHit m = detail::mounted(path)) return detail::refuse_write(m, path, "create the directory");
    const detail::PathChecked parents;
    const std::string p = normalize(path);
    OwnerOnly owner;
    if (!owner.make(true)) return false;
    const std::wstring w = wide_path(p);
    // the folder made with its access list from its creation; one that is there is narrowed only when it is wider
    if (!is_directory(p)) {
        const std::string parent(parent_path(p));
        if (!parent.empty() && !create_directories(parent)) return false;
        if (::CreateDirectoryW(w.c_str(), &owner.attributes) != 0) return true;
        if (::GetLastError() != ERROR_ALREADY_EXISTS) return false;
    }
    return narrow_to_user(p, Expect::Directory, "create_private_directories");
}

bool is_executable(std::string_view) { return false; }

bool free_disk_bytes(std::string_view path, std::uint64_t& out) {
    out = 0;
    ULARGE_INTEGER available{};
    if (::GetDiskFreeSpaceExW(wide_path(path).c_str(), &available, nullptr, nullptr) == 0) return false;
    out = available.QuadPart;
    return true;
}

namespace {
// The system's name for an open file or folder, in the form resolved_path gives; empty when it cannot say.
std::string final_path_of(HANDLE h) {
    std::wstring buf(32768, L'\0');
    const DWORD n = ::GetFinalPathNameByHandleW(h, buf.data(), static_cast<DWORD>(buf.size()), FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (n == 0 || n >= buf.size()) return {};
    buf.resize(n);
    if (buf.starts_with(L"\\\\?\\UNC\\")) buf = L"\\\\" + buf.substr(8);
    else if (buf.starts_with(L"\\\\?\\")) buf = buf.substr(4);
    return narrow(buf.c_str());
}
}  // namespace

std::string resolved_path(std::string_view path) {
    if (detail::refused_path(path, detail::FileUse::Look)) return {};
    if (detail::mounted(path)) return {};
    const HANDLE h = ::CreateFileW(wide_path(path).c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE) return {};
    std::string out = final_path_of(h);
    ::CloseHandle(h);
    return out;
}

namespace {
// The program a Store alias names: the third of its zero-ended strings, after the package and the application (IO_REPARSE_TAG_APPEXECLINK).
bool store_alias_program(const std::wstring& path, std::string& program) {
    constexpr DWORD kAliasTag = 0x8000001Bu;
    const HANDLE h = ::CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    std::vector<std::uint8_t> buf(16 * 1024);
    DWORD got = 0;
    const bool ok = ::DeviceIoControl(h, FSCTL_GET_REPARSE_POINT, nullptr, 0, buf.data(), static_cast<DWORD>(buf.size()), &got, nullptr) != 0;
    ::CloseHandle(h);
    constexpr std::size_t kStrings = 12;  // the tag, two lengths and the version
    DWORD tag = 0;
    if (ok && got > kStrings) std::memcpy(&tag, buf.data(), sizeof tag);
    if (tag != kAliasTag) return false;
    std::wstring strings((got - kStrings) / sizeof(wchar_t), L'\0');
    std::memcpy(strings.data(), buf.data() + kStrings, strings.size() * sizeof(wchar_t));
    std::size_t at = 0;
    for (int skip = 0; skip < 2; ++skip) {
        at = strings.find(L'\0', at);
        if (at == std::wstring::npos) return false;
        ++at;
    }
    const std::size_t end = strings.find(L'\0', at);
    if (end == std::wstring::npos || end == at) return false;
    program = normalize(narrow(strings.substr(at, end - at).c_str()));
    return is_absolute(program);
}
}  // namespace

bool detail::disk_number(std::string_view path, std::uint64_t& volume, std::uint64_t& file) {
    const HANDLE h = ::CreateFileW(wide_path(path).c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    BY_HANDLE_FILE_INFORMATION info{};
    const bool ok = ::GetFileInformationByHandle(h, &info) != 0;
    ::CloseHandle(h);
    volume = info.dwVolumeSerialNumber;
    file = (static_cast<std::uint64_t>(info.nFileIndexHigh) << 32) | info.nFileIndexLow;
    return ok && file != 0 && file != ~std::uint64_t{0};
}

bool detail::linked_program(std::string_view path, std::string& target) {
    target.clear();
    if (detail::mounted(path)) return false;
    const std::wstring w = wide_path(path);
    const DWORD a = ::GetFileAttributesW(w.c_str());
    if (a == INVALID_FILE_ATTRIBUTES || (a & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_DEVICE)) != 0) return false;
    if ((a & FILE_ATTRIBUTE_REPARSE_POINT) == 0) {
        target = std::string(path);
        return true;
    }
    if (store_alias_program(w, target)) {
        if (entry_kind(target) == EntryKind::Missing) return false;  // the package is gone, its alias stayed
        if (std::string file = resolved_path(target); !file.empty()) target = std::move(file);
        return true;
    }
    target = resolved_path(path);
    return !target.empty() && !is_directory(target);
}

namespace {
// The folder that holds `full`'s file, held without delete sharing so it stays, and its system name `now` below `r`; INVALID_HANDLE_VALUE with `error` otherwise.
HANDLE open_parent_below(const std::string& r, std::string_view relative, const std::string& full, bool make_folders, std::string& now, std::string& error) {
    const std::string name = "path " + detail::quoted(relative);
    const std::string folder(parent_path(full));
    // folders made through a link out stay empty: the check below refuses the write
    if (make_folders) (void)create_directories(folder);
    const HANDLE dir = ::CreateFileW(wide_path(folder).c_str(), FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (dir == INVALID_HANDLE_VALUE) { error = name + ": the folder " + detail::quoted(folder) + " cannot be opened"; return INVALID_HANDLE_VALUE; }
    now = final_path_of(dir);
    if (now.empty() || !detail::root_contains(now, r)) {
        ::CloseHandle(dir);
        error = name + ": the folder " + detail::quoted(folder) + " leads to " + detail::quoted(now) + ", outside its root " + detail::quoted(r);
        return INVALID_HANDLE_VALUE;
    }
    return dir;
}
}  // namespace

bool write_file_below(std::string_view root, std::string_view relative, std::span<const std::uint8_t> data, std::string& error, bool make_folders) {
    if (detail::refused_path(join(root, relative), detail::FileUse::Write)) { error = detail::outside_text(join(root, relative)); return false; }
    detail::write_below_pause();
    const std::string full = join(root, relative);
    if (detail::refused_path(full, detail::FileUse::Write)) { error = detail::outside_text(full); return false; }
    if (const detail::MountHit m = detail::mounted(full)) return detail::refuse_write(m, full, "write");
    if (std::string newer; detail::newer_engine_wrote(full, &newer)) { error = full + ": " + newer; return false; }
    JAGE_PROFILE_ZONE("file.write", "platform");
    std::string now;
    // the rename goes relative to the held folder
    const HANDLE dir = open_parent_below(std::string(root), relative, full, make_folders, now, error);
    if (dir == INVALID_HANDLE_VALUE) return false;
    const std::wstring tmp = wide_path(temp_sibling(join(now, file_name(full))));
    const HANDLE h = ::CreateFileW(tmp.c_str(), GENERIC_WRITE | DELETE, kRenamedShare, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) { ::CloseHandle(dir); error = "cannot write " + full + detail::full_disk(full, data.size()); return false; }
    std::size_t done = 0;
    bool ok = parent_path(final_path_of(h)) == std::string_view(now);
    while (ok && done < data.size()) {
        DWORD n = 0;
        const DWORD want = static_cast<DWORD>(std::min<std::size_t>(data.size() - done, 1u << 30));
        ok = ::WriteFile(h, data.data() + done, want, &n, nullptr) != 0;
        done += n;
    }
    if (!ok) {
        ::CloseHandle(h);
        ::DeleteFileW(tmp.c_str());
        ::CloseHandle(dir);
        error = "cannot write " + full + detail::full_disk(full, data.size());
        return false;
    }
    ok = commit_over(h, tmp, wide(file_name(full)), dir);
    ::CloseHandle(dir);
    if (!ok) error = "cannot write " + full + detail::full_disk(full, data.size());
    return ok;
}

namespace {
// a mount point's reparse data for `target` (absolute, or relative to the link's folder); empty when the path does not fit
std::vector<std::uint8_t> junction_data(std::string_view target, std::string_view link) {
    const std::string t(target);
    const bool absolute = (t.size() > 1 && t[1] == ':') || t.starts_with("/") || t.starts_with("\\");
    const std::string whole = absolute ? t : join(parent_path(link), t);
    wchar_t* full = ::_wfullpath(nullptr, wide(whole).c_str(), 0);
    std::wstring print = full != nullptr ? std::wstring(full) : wide(rooted_absolute_path(whole));
    std::free(full);
    while (print.size() > 3 && print.back() == L'\\') print.pop_back();
    const std::wstring substitute = L"\\??\\" + print;
    const std::size_t sub_bytes = substitute.size() * sizeof(wchar_t), print_bytes = print.size() * sizeof(wchar_t);
    const std::size_t data = 8 + sub_bytes + sizeof(wchar_t) + print_bytes + sizeof(wchar_t);
    if (data > 0x3FF0) return {};
    std::vector<std::uint8_t> buf(8 + data, 0);
    const auto put16 = [&](std::size_t at, std::size_t v) { buf[at] = static_cast<std::uint8_t>(v); buf[at + 1] = static_cast<std::uint8_t>(v >> 8); };
    const DWORD tag = IO_REPARSE_TAG_MOUNT_POINT;
    std::memcpy(buf.data(), &tag, sizeof tag);
    put16(4, data);
    put16(8, 0);
    put16(10, sub_bytes);
    put16(12, sub_bytes + sizeof(wchar_t));
    put16(14, print_bytes);
    std::memcpy(buf.data() + 16, substitute.data(), sub_bytes);
    std::memcpy(buf.data() + 16 + sub_bytes + sizeof(wchar_t), print.data(), print_bytes);
    return buf;
}

// the failing call's error stays in GetLastError past the handle's close
bool set_junction(std::string_view link, std::vector<std::uint8_t>& data) {
    const HANDLE h = ::CreateFileW(wide_path(link).c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD returned = 0;
    const bool ok = ::DeviceIoControl(h, FSCTL_SET_REPARSE_POINT, data.data(), static_cast<DWORD>(data.size()), nullptr, 0, &returned, nullptr) != 0;
    const DWORD e = ok ? static_cast<DWORD>(ERROR_SUCCESS) : ::GetLastError();
    ::CloseHandle(h);
    ::SetLastError(e);
    return ok;
}

bool is_junction(std::string_view path) {
    std::wstring w = wide_path(path);
    while (w.size() > 3 && (w.back() == L'\\' || w.back() == L'/')) w.pop_back();
    WIN32_FIND_DATAW fd{};
    const HANDLE f = ::FindFirstFileW(w.c_str(), &fd);
    if (f == INVALID_HANDLE_VALUE) return false;
    ::FindClose(f);
    return (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0 && fd.dwReserved0 == IO_REPARSE_TAG_MOUNT_POINT;
}
}  // namespace

bool create_directory_link(std::string_view target, std::string_view link) {
    if (detail::refused_path(link, detail::FileUse::WriteLink)) return false;
    // every failure leaves its reason in GetLastError
    if (const detail::MountHit m = detail::mounted(link)) {
        const bool refused = detail::refuse_write(m, link, "link");
        ::SetLastError(ERROR_WRITE_PROTECT);
        return refused;
    }
    // a junction: a mount point reparse point, which any user may set on an empty folder of their own
    std::vector<std::uint8_t> data = junction_data(target, link);
    if (data.empty()) { ::SetLastError(ERROR_FILENAME_EXCED_RANGE); return false; }
    if (!::CreateDirectoryW(wide_path(link).c_str(), nullptr)) return false;
    if (set_junction(link, data)) return true;
    const DWORD e = ::GetLastError();
    (void)::RemoveDirectoryW(wide_path(link).c_str());
    ::SetLastError(e);
    return false;
}

bool read_directory_link(std::string_view link, std::string& target) {
    if (detail::refused_path(link, detail::FileUse::LookLink)) return false;
    target.clear();
    if (detail::mounted(link)) return false;
    // the reparse data itself, never followed: a junction this process may not traverse (error 448) still reads
    const HANDLE h = ::CreateFileW(wide_path(link).c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                   FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    std::vector<std::uint8_t> buf(16 * 1024);
    DWORD got = 0;
    const bool ok = ::DeviceIoControl(h, FSCTL_GET_REPARSE_POINT, nullptr, 0, buf.data(), static_cast<DWORD>(buf.size()), &got, nullptr) != 0;
    ::CloseHandle(h);
    if (!ok || got < 16) return false;
    DWORD tag = 0;
    std::memcpy(&tag, buf.data(), sizeof tag);
    const std::size_t names = tag == IO_REPARSE_TAG_MOUNT_POINT ? 16 : tag == IO_REPARSE_TAG_SYMLINK ? 20 : 0;
    if (names == 0) return false;
    const auto get16 = [&](std::size_t at) { return static_cast<std::size_t>(buf[at]) | (static_cast<std::size_t>(buf[at + 1]) << 8); };
    const auto name_at = [&](std::size_t offset, std::size_t bytes) {
        std::wstring w;
        if (bytes % sizeof(wchar_t) != 0 || names + offset + bytes > got) return w;
        w.resize(bytes / sizeof(wchar_t));
        std::memcpy(w.data(), buf.data() + names + offset, bytes);
        return w;
    };
    std::wstring w = name_at(get16(12), get16(14));
    if (w.empty()) {
        w = name_at(get16(8), get16(10));
        if (w.starts_with(L"\\??\\")) w = w.substr(4);
    }
    if (w.empty()) return false;
    target = narrow(w.c_str());
    std::replace(target.begin(), target.end(), '\\', '/');
    return true;
}

bool retarget_directory_link(std::string_view target, std::string_view link) {
    if (detail::refused_path(link, detail::FileUse::WriteLink)) return false;
    if (const detail::MountHit m = detail::mounted(link)) return detail::refuse_write(m, link, "link");
    if (!is_junction(link)) return exists(link) || is_link(link) ? false : create_directory_link(target, link);
    // the reparse data of the open junction replaced in one call: a reader resolves the old target or the new one, never nothing
    std::vector<std::uint8_t> data = junction_data(target, link);
    return !data.empty() && set_junction(link, data);
}

bool create_symlink(std::string_view target, std::string_view link) {
    if (detail::refused_path(link, detail::FileUse::WriteLink)) return false;
    if (const detail::MountHit m = detail::mounted(link)) return detail::refuse_write(m, link, "link");
    constexpr DWORD kUnprivileged = 0x2;  // SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE
    // the system resolves a link's target with backslashes only, and a folder's link needs the folder flag
    std::string native(target);
    std::replace(native.begin(), native.end(), '/', '\\');
    const bool folder = is_directory(is_absolute(target) ? std::string(target) : join(parent_path(link), target));
    const DWORD flags = kUnprivileged | (folder ? SYMBOLIC_LINK_FLAG_DIRECTORY : 0);
    return ::CreateSymbolicLinkW(wide_path(link).c_str(), wide(native).c_str(), flags) != 0;
}

bool remove_link(std::string_view link) {
    if (detail::refused_path(link, detail::FileUse::WriteLink)) return false;
    if (const detail::MountHit m = detail::mounted(link)) return detail::refuse_write(m, link, "remove the link");
    if (const std::optional<bool> r = detail::route_remove(link, false)) return *r;
    detail::remove_pause(link);
    const DWORD a = ::GetFileAttributesW(wide_path(link).c_str());
    if (a == INVALID_FILE_ATTRIBUTES) return false;
    return (a & FILE_ATTRIBUTE_DIRECTORY) != 0 ? ::RemoveDirectoryW(wide_path(link).c_str()) != 0 : ::DeleteFileW(wide_path(link).c_str()) != 0;
}

namespace {
bool write_all(HANDLE h, const std::uint8_t* data, std::size_t size) {
    std::size_t done = 0;
    while (done < size) {
        const DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(size - done, 1u << 30));
        DWORD n = 0;
        if (!::WriteFile(h, data + done, chunk, &n, nullptr)) return false;
        done += n;
    }
    return true;
}
}  // namespace

bool create_exclusive(std::string_view path, std::span<const std::uint8_t> data, bool* exists_out, bool sync) {
    if (detail::refused_path(path, detail::FileUse::Write)) return false;
    if (const detail::MountHit m = detail::mounted(path)) { if (exists_out != nullptr) *exists_out = false; return detail::refuse_write(m, path, "create"); }
    if (const std::optional<bool> r = detail::route_create(path, data, exists_out)) return *r;
    JAGE_PROFILE_ZONE("file.create-exclusive", "platform");
    if (exists_out != nullptr) *exists_out = false;
    const std::wstring w = wide_path(path);
    HANDLE h = ::CreateFileW(w.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        const DWORD e = ::GetLastError();
        if (exists_out != nullptr) *exists_out = e == ERROR_FILE_EXISTS || e == ERROR_ALREADY_EXISTS;
        return false;
    }
    const bool ok = write_all(h, data.data(), data.size()) && (!sync || ::FlushFileBuffers(h) != 0);
    ::CloseHandle(h);
    if (!ok) { ::DeleteFileW(w.c_str()); return false; }
    return true;
}

bool create_private(std::string_view path, std::span<const std::uint8_t> data) {
    if (detail::refused_path(path, detail::FileUse::Write)) return false;
    if (const detail::MountHit m = detail::mounted(path)) return detail::refuse_write(m, path, "create");
    OwnerOnly owner;
    if (!owner.make(false)) return false;
    const std::wstring w = wide_path(path);
    // CREATE_NEW refuses any name that is there, a link included; the access list is the file's from its creation
    HANDLE h = ::CreateFileW(w.c_str(), GENERIC_WRITE, 0, &owner.attributes, CREATE_NEW, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    const bool ok = write_all(h, data.data(), data.size()) && ::FlushFileBuffers(h) != 0;
    ::CloseHandle(h);
    if (!ok) { ::DeleteFileW(w.c_str()); return false; }
    return true;
}

bool sync_directory(std::string_view path) { return is_directory(path); }

bool touch_modified_time(std::string_view path) {
    if (detail::refused_path(path, detail::FileUse::Write)) return false;
    if (detail::mounted(path)) return false;
    HANDLE h = ::CreateFileW(wide_path(path).c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    FILETIME ft{};
    ::GetSystemTimeAsFileTime(&ft);
    const bool ok = ::SetFileTime(h, nullptr, nullptr, &ft) != 0;
    ::CloseHandle(h);
    return ok;
}

bool set_modified_time(std::string_view path, std::int64_t modified_ns) {
    if (detail::refused_path(path, detail::FileUse::Write)) return false;
    if (detail::mounted(path)) return false;
    // the inverse of filetime_ns: 100 ns ticks since 1601, rounded down
    std::int64_t ticks = modified_ns / 100;
    if (modified_ns % 100 < 0) --ticks;
    ticks += 116444736000000000LL;
    if (ticks < 0) return false;
    ULARGE_INTEGER u{};
    u.QuadPart = static_cast<ULONGLONG>(ticks);
    FILETIME ft{};
    ft.dwLowDateTime = u.LowPart;
    ft.dwHighDateTime = u.HighPart;
    // the backup flag opens a folder too
    HANDLE h = ::CreateFileW(wide_path(path).c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    const bool ok = ::SetFileTime(h, nullptr, nullptr, &ft) != 0;
    ::CloseHandle(h);
    return ok;
}

FileLock::~FileLock() { release(); }

bool FileLock::acquire(std::string_view path, bool* busy_out) { return acquire_impl(path, busy_out, false); }
bool FileLock::acquire_shared(std::string_view path, bool* busy_out) { return acquire_impl(path, busy_out, true); }

bool FileLock::acquire_impl(std::string_view path, bool* busy_out, bool shared) {
    if (detail::refused_path(path, shared ? detail::FileUse::Read : detail::FileUse::Write)) return false;
    release();
    if (busy_out != nullptr) *busy_out = false;
    if (const detail::MountHit m = detail::mounted(path)) return !shared && detail::refuse_write(m, path, "lock");
    // the lock is the open itself: while any handle of it exists (one a child process inherited included) no other open asks for writing, and reading stays possible
    HANDLE h = ::CreateFileW(wide_path(path).c_str(), shared ? GENERIC_READ : GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, nullptr, shared ? OPEN_EXISTING : OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        if (busy_out != nullptr) *busy_out = ::GetLastError() == ERROR_SHARING_VIOLATION;
        return false;
    }
    // a link or junction at the lock's path is refused, never followed: the note would overwrite what it names
    BY_HANDLE_FILE_INFORMATION info{};
    if (::GetFileInformationByHandle(h, &info) == 0 || (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
        ::CloseHandle(h);
        return false;
    }
    handle_ = reinterpret_cast<std::intptr_t>(h);
    return true;
}

bool FileLock::write_note(std::string_view text) {
    if (handle_ == -1) return false;
    HANDLE h = reinterpret_cast<HANDLE>(handle_);
    LARGE_INTEGER start{};
    // written before it is cut: a power cut in between leaves the old text or the new one, never none
    return ::SetFilePointerEx(h, start, nullptr, FILE_BEGIN) != 0 && write_all(h, reinterpret_cast<const std::uint8_t*>(text.data()), text.size()) && ::SetEndOfFile(h) != 0;
}

bool FileLock::read_note(std::string_view path, std::string& out) { return read_text(path, out); }

bool FileLock::set_inheritable(bool on) noexcept {
    if (handle_ == -1 || ::SetHandleInformation(reinterpret_cast<HANDLE>(handle_), HANDLE_FLAG_INHERIT, on ? HANDLE_FLAG_INHERIT : 0) == 0) return false;
    detail::hand_to_children(reinterpret_cast<HANDLE>(handle_), on);
    return true;
}

void FileLock::release() noexcept {
    if (handle_ == -1) return;
    detail::hand_to_children(reinterpret_cast<HANDLE>(handle_), false);
    ::CloseHandle(reinterpret_cast<HANDLE>(handle_));
    handle_ = -1;
}

AppendFile::~AppendFile() { close(); }

bool AppendFile::open(std::string_view path) {
    if (detail::refused_path(path, detail::FileUse::Write)) return false;
    close();
    if (const detail::MountHit m = detail::mounted(path)) return detail::refuse_write(m, path, "append to");
    // FILE_APPEND_DATA without FILE_WRITE_DATA: every write lands at the end, as POSIX O_APPEND
    HANDLE h = ::CreateFileW(wide_path(path).c_str(), FILE_APPEND_DATA | SYNCHRONIZE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_ALWAYS,
                             FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    handle_ = reinterpret_cast<std::intptr_t>(h);
    path_ = std::string(path);
    return true;
}

namespace {
struct HandleCloser {
    HANDLE h = INVALID_HANDLE_VALUE;
    explicit HandleCloser(HANDLE x = INVALID_HANDLE_VALUE) : h(x) {}
    HandleCloser(const HandleCloser&) = delete;
    HandleCloser& operator=(const HandleCloser&) = delete;
    ~HandleCloser() { if (h != INVALID_HANDLE_VALUE) ::CloseHandle(h); }
    HANDLE release() { HANDLE r = h; h = INVALID_HANDLE_VALUE; return r; }
};

// A ':' past the drive names an alternate data stream of a file ("a.txt:s"), never a file of its own.
bool names_a_stream(std::string_view path) {
    if (path.starts_with("\\\\?\\") || path.starts_with("\\\\.\\") || path.starts_with("//?/") || path.starts_with("//./")) path.remove_prefix(4);
    if (path.size() >= 2 && path[1] == ':') path.remove_prefix(2);
    return path.find(':') != std::string_view::npos;
}

// A new file at `w` (CREATE_NEW, a link at the name refused); `exists_out` when anything, a device included, is at the name.
HANDLE create_new_at(const std::wstring& w, DWORD extra_access, bool* exists_out) {
    HANDLE h = ::CreateFileW(w.c_str(), FILE_APPEND_DATA | SYNCHRONIZE | extra_access, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, CREATE_NEW,
                             FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        const DWORD e = ::GetLastError();
        if (exists_out != nullptr) *exists_out = e == ERROR_FILE_EXISTS || e == ERROR_ALREADY_EXISTS;
        return INVALID_HANDLE_VALUE;
    }
    if (::GetFileType(h) != FILE_TYPE_DISK) {
        ::CloseHandle(h);
        if (exists_out != nullptr) *exists_out = true;
        return INVALID_HANDLE_VALUE;
    }
    return h;
}

// A regular file on disk, a symbolic link or junction refused; `reparse`: another reparse point.
bool regular_unlinked(HANDLE h, bool& reparse) {
    FILE_ATTRIBUTE_TAG_INFO tag{};
    if (::GetFileType(h) != FILE_TYPE_DISK || ::GetFileInformationByHandleEx(h, FileAttributeTagInfo, &tag, sizeof tag) == 0) return false;
    if ((tag.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) return false;
    reparse = (tag.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
    return !reparse || (tag.ReparseTag != IO_REPARSE_TAG_SYMLINK && tag.ReparseTag != IO_REPARSE_TAG_MOUNT_POINT);
}

bool same_file(HANDLE a, HANDLE b) {
    BY_HANDLE_FILE_INFORMATION x{}, y{};
    return ::GetFileInformationByHandle(a, &x) != 0 && ::GetFileInformationByHandle(b, &y) != 0 && x.dwVolumeSerialNumber == y.dwVolumeSerialNumber &&
           x.nFileIndexHigh == y.nFileIndexHigh && x.nFileIndexLow == y.nFileIndexLow;
}

// The existing regular file at `w`, a link at the name refused, its first `head_bytes` bytes in `head`; INVALID_HANDLE_VALUE otherwise.
HANDLE open_existing_at(const std::wstring& w, std::string& head, std::size_t head_bytes) {
    const DWORD access = FILE_READ_DATA | FILE_APPEND_DATA | SYNCHRONIZE, share = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
    HandleCloser first{::CreateFileW(w.c_str(), access, share, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr)};
    if (first.h == INVALID_HANDLE_VALUE) return INVALID_HANDLE_VALUE;
    bool reparse = false;
    if (!regular_unlinked(first.h, reparse)) return INVALID_HANDLE_VALUE;
    HandleCloser use;
    if (reparse) {
        // another reparse point (a cloud file) is opened as the file, which must be the one the first handle holds
        use.h = ::CreateFileW(w.c_str(), access, share, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        bool again = false;
        if (use.h == INVALID_HANDLE_VALUE || !regular_unlinked(use.h, again) || !same_file(first.h, use.h)) return INVALID_HANDLE_VALUE;
    } else {
        use.h = first.release();
    }
    head.resize(head_bytes);
    std::size_t done = 0;
    while (done < head_bytes) {
        OVERLAPPED at{};
        at.Offset = static_cast<DWORD>(done & 0xffffffffu);
        at.OffsetHigh = static_cast<DWORD>(static_cast<std::uint64_t>(done) >> 32);
        DWORD n = 0;
        const DWORD want = static_cast<DWORD>(std::min<std::size_t>(head_bytes - done, 1u << 20));
        if (::ReadFile(use.h, head.data() + done, want, &n, &at) == 0) { if (::GetLastError() == ERROR_HANDLE_EOF) break; head.clear(); return INVALID_HANDLE_VALUE; }
        if (n == 0) break;
        done += n;
    }
    head.resize(done);
    return use.release();
}

// `h` names a file in the folder `now`, the held parent's system name: no ancestor was swapped between the folder's open and the file's.
bool in_folder(HANDLE h, std::string_view now) { return parent_path(final_path_of(h)) == now; }
}  // namespace

bool AppendFile::create_new(std::string_view path, bool* exists_out) {
    if (detail::refused_path(path, detail::FileUse::Write)) return false;
    close();
    if (exists_out != nullptr) *exists_out = false;
    if (const detail::MountHit m = detail::mounted(path)) return detail::refuse_write(m, path, "create");
    if (names_a_stream(path)) return false;
    const HANDLE h = create_new_at(wide_path(path), 0, exists_out);
    if (h == INVALID_HANDLE_VALUE) return false;
    handle_ = reinterpret_cast<std::intptr_t>(h);
    path_ = std::string(path);
    return true;
}

bool AppendFile::open_existing(std::string_view path, std::string& head, std::size_t head_bytes) {
    if (detail::refused_path(path, detail::FileUse::Write)) return false;
    close();
    head.clear();
    if (const detail::MountHit m = detail::mounted(path)) return detail::refuse_write(m, path, "append to");
    if (names_a_stream(path)) return false;
    const HANDLE h = open_existing_at(wide_path(path), head, head_bytes);
    if (h == INVALID_HANDLE_VALUE) return false;
    handle_ = reinterpret_cast<std::intptr_t>(h);
    path_ = std::string(path);
    return true;
}

bool AppendFile::create_new_below(std::string_view root, std::string_view relative, std::string& error, bool* exists_out) {
    if (detail::refused_path(join(root, relative), detail::FileUse::Write)) { error = detail::outside_text(join(root, relative)); return false; }
    close();
    error.clear();
    if (exists_out != nullptr) *exists_out = false;
    detail::write_below_pause();
    const std::string full = join(root, relative);
    if (detail::refused_path(full, detail::FileUse::Write)) { error = detail::outside_text(full); return false; }
    if (const detail::MountHit m = detail::mounted(full)) return detail::refuse_write(m, full, "create");
    if (names_a_stream(file_name(full))) { error = "path " + detail::quoted(relative) + " names a stream of a file"; return false; }
    std::string now;
    HandleCloser dir{open_parent_below(std::string(root), relative, full, false, now, error)};
    if (dir.h == INVALID_HANDLE_VALUE) return false;
    HandleCloser h{create_new_at(wide_path(join(now, file_name(full))), DELETE, exists_out)};
    if (h.h == INVALID_HANDLE_VALUE) return false;
    if (!in_folder(h.h, now)) {
        // made elsewhere through a swapped ancestor: deleted again
        FILE_DISPOSITION_INFO gone{TRUE};
        (void)::SetFileInformationByHandle(h.h, FileDispositionInfo, &gone, sizeof gone);
        error = "path " + detail::quoted(relative) + ": the folder " + detail::quoted(now) + " moved while the file was made";
        return false;
    }
    handle_ = reinterpret_cast<std::intptr_t>(h.release());
    path_ = full;
    return true;
}

bool AppendFile::open_existing_below(std::string_view root, std::string_view relative, std::string& head, std::size_t head_bytes, std::string& error) {
    if (detail::refused_path(join(root, relative), detail::FileUse::Write)) { error = detail::outside_text(join(root, relative)); return false; }
    close();
    error.clear();
    head.clear();
    detail::write_below_pause();
    const std::string full = join(root, relative);
    if (detail::refused_path(full, detail::FileUse::Write)) { error = detail::outside_text(full); return false; }
    if (const detail::MountHit m = detail::mounted(full)) return detail::refuse_write(m, full, "append to");
    if (names_a_stream(file_name(full))) { error = "path " + detail::quoted(relative) + " names a stream of a file"; return false; }
    std::string now;
    HandleCloser dir{open_parent_below(std::string(root), relative, full, false, now, error)};
    if (dir.h == INVALID_HANDLE_VALUE) return false;
    HandleCloser h{open_existing_at(wide_path(join(now, file_name(full))), head, head_bytes)};
    if (h.h == INVALID_HANDLE_VALUE) return false;
    if (!in_folder(h.h, now)) { head.clear(); error = "path " + detail::quoted(relative) + ": the folder " + detail::quoted(now) + " moved while the file was opened"; return false; }
    handle_ = reinterpret_cast<std::intptr_t>(h.release());
    path_ = full;
    return true;
}

bool AppendFile::last_byte(char& out) {
    if (handle_ == -1) return false;
    HANDLE h = reinterpret_cast<HANDLE>(handle_);
    LARGE_INTEGER size{};
    if (::GetFileSizeEx(h, &size) == 0 || size.QuadPart <= 0) return false;
    const std::uint64_t at = static_cast<std::uint64_t>(size.QuadPart) - 1;
    OVERLAPPED o{};
    o.Offset = static_cast<DWORD>(at & 0xffffffffu);
    o.OffsetHigh = static_cast<DWORD>(at >> 32);
    DWORD n = 0;
    return ::ReadFile(h, &out, 1, &n, &o) != 0 && n == 1;
}

bool AppendFile::write(std::string_view bytes) {
    JAGE_PROFILE_ZONE("file.append", "platform");
    if (handle_ == -1) return false;
    return write_all(reinterpret_cast<HANDLE>(handle_), reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size());
}

// FlushFileBuffers needs GENERIC_WRITE, which an append-only handle lacks.
bool AppendFile::sync() {
    JAGE_PROFILE_ZONE("file.sync", "platform");
    if (handle_ == -1) return false;
    HANDLE h = ::CreateFileW(wide_path(path_).c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    const bool ok = ::FlushFileBuffers(h) != 0;
    ::CloseHandle(h);
    return ok;
}

void AppendFile::close() noexcept {
    if (handle_ != -1) ::CloseHandle(reinterpret_cast<HANDLE>(handle_));
    handle_ = -1;
}

OutputFile::~OutputFile() { close(); }

bool OutputFile::open(std::string_view path) {
    if (detail::refused_path(path, detail::FileUse::Write)) return false;
    close();
    if (const detail::MountHit m = detail::mounted(path)) return detail::refuse_write(m, path, "write");
    if (detail::newer_engine_wrote(path)) return false;
    // shared as the C runtime's fopen shares: no rename or delete while it is open
    HANDLE h = ::CreateFileW(wide_path(path).c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    handle_ = reinterpret_cast<std::intptr_t>(h);
    offset_ = 0;
    return true;
}

bool OutputFile::write(std::string_view bytes) {
    if (!write_at(offset_, bytes)) return false;
    offset_ += bytes.size();
    return true;
}

bool OutputFile::write_at(std::uint64_t offset, std::string_view bytes) {
    JAGE_PROFILE_ZONE("file.write", "platform");
    if (handle_ == -1) return false;
    std::size_t done = 0;
    while (done < bytes.size()) {
        const std::uint64_t at = offset + done;
        OVERLAPPED o{};
        o.Offset = static_cast<DWORD>(at & 0xffffffffu);
        o.OffsetHigh = static_cast<DWORD>(at >> 32);
        const DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(bytes.size() - done, 1u << 30));
        DWORD n = 0;
        if (!::WriteFile(reinterpret_cast<HANDLE>(handle_), bytes.data() + done, chunk, &n, &o) || n == 0) return false;
        done += n;
    }
    return true;
}

void OutputFile::close() noexcept {
    if (handle_ != -1) ::CloseHandle(reinterpret_cast<HANDLE>(handle_));
    handle_ = -1;
}

bool ProtocolOutput::take() {
    const int out = ::_fileno(stdout), log = ::_fileno(stderr);
    if (kept_ != -1 || out < 0) return false;
    std::fflush(stdout);
    const int kept = ::_dup(out);
    if (kept < 0) return false;
    (void)::SetHandleInformation(reinterpret_cast<HANDLE>(::_get_osfhandle(kept)), HANDLE_FLAG_INHERIT, 0);
    int nowhere = -1;
    if (log < 0) {  // started without a standard error
        const HANDLE nul = ::CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (nul != INVALID_HANDLE_VALUE && (nowhere = ::_open_osfhandle(reinterpret_cast<std::intptr_t>(nul), _O_WRONLY | _O_BINARY)) < 0) ::CloseHandle(nul);
    }
    const int to = log < 0 ? nowhere : log;
    const bool redirected = to >= 0 && ::_dup2(to, out) == 0;
    if (nowhere >= 0) ::_close(nowhere);
    if (!redirected) { ::_close(kept); return false; }
    // code that asks the system for its standard output, C# among it, gets the same one
    (void)::SetStdHandle(STD_OUTPUT_HANDLE, reinterpret_cast<HANDLE>(::_get_osfhandle(out)));
    kept_ = kept;
    return true;
}

ProtocolOutput::~ProtocolOutput() {
    if (kept_ == -1) return;
    std::fflush(stdout);
    const int out = ::_fileno(stdout);
    if (::_dup2(kept_, out) == 0) (void)::SetStdHandle(STD_OUTPUT_HANDLE, reinterpret_cast<HANDLE>(::_get_osfhandle(out)));
    ::_close(kept_);
}

bool ProtocolOutput::write(std::string_view bytes) {
    if (kept_ == -1) return std::fwrite(bytes.data(), 1, bytes.size(), stdout) == bytes.size() && std::fflush(stdout) == 0;
    const HANDLE to = reinterpret_cast<HANDLE>(::_get_osfhandle(kept_));
    while (!bytes.empty()) {
        DWORD n = 0;
        if (!::WriteFile(to, bytes.data(), static_cast<DWORD>(std::min<std::size_t>(bytes.size(), 1u << 20)), &n, nullptr) || n == 0) return false;
        bytes.remove_prefix(n);
    }
    return true;
}

StdoutCapture::~StdoutCapture() {
    std::string ignored;
    if (file_ != -1) (void)end(ignored);
}

bool StdoutCapture::begin(std::string_view file) {
    if (detail::refused_path(file, detail::FileUse::Write)) return false;
    if (file_ != -1) return false;
    if (detail::mounted(file)) return false;
    HANDLE h = ::CreateFileW(wide_path(file).c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    const int fd = ::_open_osfhandle(reinterpret_cast<std::intptr_t>(h), _O_RDWR | _O_BINARY);
    if (fd < 0) { ::CloseHandle(h); (void)remove_file(file); return false; }
    std::fflush(stdout);
    const int saved = ::_dup(::_fileno(stdout));
    if (saved < 0 || ::_dup2(fd, ::_fileno(stdout)) < 0) {
        if (saved >= 0) ::_close(saved);
        ::_close(fd);
        (void)remove_file(file);
        return false;
    }
    file_ = fd;
    saved_ = saved;
    path_ = std::string(file);
    return true;
}

bool StdoutCapture::end(std::string& out) {
    if (file_ == -1) return false;
    std::fflush(stdout);
    (void)::_dup2(saved_, ::_fileno(stdout));
    ::_close(saved_);
    ::_close(file_);
    file_ = -1;
    saved_ = -1;
    std::vector<std::uint8_t> bytes;
    const bool ok = read_disk_file(path_, bytes);
    out.assign(bytes.begin(), bytes.end());
    (void)remove_file(path_);
    path_.clear();
    return ok;
}

MappedFile::~MappedFile() { close(); }
MappedFile::MappedFile(MappedFile&& o) noexcept : data_(o.data_), size_(o.size_), handle_(o.handle_), keep_(std::move(o.keep_)), tree_(std::move(o.tree_)) { o.data_ = nullptr; o.size_ = 0; o.handle_ = nullptr; }
MappedFile& MappedFile::operator=(MappedFile&& o) noexcept {
    if (this != &o) { close(); data_ = o.data_; size_ = o.size_; handle_ = o.handle_; keep_ = std::move(o.keep_); tree_ = std::move(o.tree_); o.data_ = nullptr; o.size_ = 0; o.handle_ = nullptr; }
    return *this;
}

bool MappedFile::open(std::string_view path) {
    if (detail::refused_path(path, detail::FileUse::Read)) return false;
    close();
    if (const detail::MountHit m = detail::mounted(path)) return detail::mount_map(m, data_, size_, keep_, tree_);
    return open_file(path);
}

bool MappedFile::open_beneath(std::string_view path, std::string_view root) {
    if (detail::refused_path(path, detail::FileUse::Read)) return false;
    close();
    if (const detail::MountHit m = detail::mounted_beneath(path, root)) return detail::mount_map(m, data_, size_, keep_, tree_);
    return open_file(path);
}

bool MappedFile::open_file(std::string_view path) {
    JAGE_PROFILE_ZONE("file.map", "platform");
    HANDLE f = ::CreateFileW(wide_path(path).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size{};
    if (!::GetFileSizeEx(f, &size)) { ::CloseHandle(f); return false; }
    size_ = static_cast<std::size_t>(size.QuadPart);
    if (size_ == 0) { ::CloseHandle(f); data_ = reinterpret_cast<const std::uint8_t*>(""); return true; }
    HANDLE m = ::CreateFileMappingW(f, nullptr, PAGE_READONLY, 0, 0, nullptr);
    ::CloseHandle(f);
    if (m == nullptr) { size_ = 0; return false; }
    void* p = ::MapViewOfFile(m, FILE_MAP_READ, 0, 0, 0);
    if (p == nullptr) { ::CloseHandle(m); size_ = 0; return false; }
    data_ = static_cast<const std::uint8_t*>(p);
    handle_ = m;
    return true;
}

void MappedFile::unload(std::size_t offset, std::size_t size) const noexcept {
    if (data_ == nullptr || offset >= size_ || tree_ == nullptr) return;
    tree_->unload(std::span<const std::uint8_t>(data_ + offset, std::min(size, size_ - offset)));
}

void MappedFile::read_ahead(std::size_t offset, std::size_t size) const noexcept {
    if (data_ == nullptr || offset >= size_) return;
    const std::span<const std::uint8_t> part(data_ + offset, std::min(size, size_ - offset));
    if (tree_ != nullptr) tree_->read_ahead(part);
    else if (keep_ == nullptr) detail::read_ahead_pages(part);
}

namespace detail {
bool read_head(std::string_view path, std::size_t bytes, std::string& out) {
    out.clear();
    if (mounted(path)) return false;
    HANDLE h = ::CreateFileW(wide_path(path).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    out.resize(bytes);
    DWORD n = 0;
    const bool ok = ::ReadFile(h, out.data(), static_cast<DWORD>(bytes), &n, nullptr) != 0;
    ::CloseHandle(h);
    out.resize(ok ? n : 0);
    return ok;
}
void unload_pages(std::span<const std::uint8_t> bytes) noexcept { (void)bytes; }
void read_ahead_pages(std::span<const std::uint8_t> bytes) noexcept {
    if (bytes.empty()) return;
    WIN32_MEMORY_RANGE_ENTRY range{const_cast<std::uint8_t*>(bytes.data()), bytes.size()};
    (void)::PrefetchVirtualMemory(::GetCurrentProcess(), 1, &range, 0);
}
}  // namespace detail

void MappedFile::close() noexcept {
    tree_.reset();
    if (keep_ != nullptr) keep_.reset();
    else if (data_ != nullptr && size_ != 0) ::UnmapViewOfFile(data_);
    if (handle_ != nullptr) ::CloseHandle(static_cast<HANDLE>(handle_));
    data_ = nullptr;
    size_ = 0;
    handle_ = nullptr;
}

namespace {
// the module's final path: a junction on the way (an engine started through current) resolved to the folder it named at start
std::string final_executable_path() {
    wchar_t buf[32768];
    const DWORD n = ::GetModuleFileNameW(nullptr, buf, static_cast<DWORD>(std::size(buf)));
    if (n == 0) return {};
    const std::string module = narrow(buf);
    std::string resolved = resolved_path(module);
    return resolved.empty() ? module : resolved;
}
std::string& held_executable_path() {
    static std::string held = final_executable_path();
    return held;
}
// taken before main, so pointing a junction on the way elsewhere changes nothing for this process
[[maybe_unused]] const bool kExecutablePathHeld = !held_executable_path().empty();
}  // namespace

std::string executable_path() { return held_executable_path(); }

std::string executable_directory() { return std::string(parent_path(executable_path())); }

void set_executable_path(std::string_view path) { held_executable_path() = std::string(path); }

std::string current_directory() {
    wchar_t buf[32768];
    const DWORD n = ::GetCurrentDirectoryW(static_cast<DWORD>(std::size(buf)), buf);
    return n == 0 ? std::string() : narrow(buf);
}

bool set_current_directory(std::string_view path) {
    if (detail::refused_path(path, detail::FileUse::Look)) return false;
    return ::SetCurrentDirectoryW(wide(path).c_str()) != 0;
}

std::string temp_directory() {
    wchar_t buf[MAX_PATH + 1];
    const DWORD n = ::GetTempPathW(static_cast<DWORD>(std::size(buf)), buf);
    // the variable may hold a short name such as RUNNER~1, which no other answer of the system repeats
    std::vector<wchar_t> full(32768);
    const DWORD length = n == 0 ? 0 : ::GetLongPathNameW(buf, full.data(), static_cast<DWORD>(full.size()));
    std::string p = n == 0 ? std::string() : narrow(length != 0 && length < full.size() ? full.data() : buf);
    while (p.size() > 1 && p.back() == '/') p.pop_back();
    return p;
}

namespace {
std::string known_folder(REFKNOWNFOLDERID id) {
    PWSTR w = nullptr;
    std::string r;
    if (SUCCEEDED(::SHGetKnownFolderPath(id, KF_FLAG_CREATE, nullptr, &w))) r = narrow(w);
    if (w != nullptr) ::CoTaskMemFree(w);
    return r;
}
// The variable's folder in forward-slash form when absolute and non-device, else empty.
std::string absolute_env_folder(const char* variable) {
    std::string value;
    if (get_env(variable, value) && !value.empty()) {
        std::string_view v = value;
        if (v.starts_with("\\\\?\\UNC\\")) value = "\\\\" + std::string(v.substr(8));  // the long-path prefix: the path layer adds its own
        else if (v.starts_with("\\\\?\\")) value = std::string(v.substr(4));
        else if (v.starts_with("\\\\.\\")) return {};
        const std::string p = normalize(value);
        if ((p.size() >= 3 && p[1] == ':' && p[2] == '/') || p.starts_with("//")) return p;
    }
    return {};
}
// The variable's folder in forward-slash form when it is absolute, else the known folder: a relative, empty or device value moves nothing.
std::string folder_from(const char* variable, REFKNOWNFOLDERID fallback) {
    const std::string p = absolute_env_folder(variable);
    return !p.empty() ? p : known_folder(fallback);
}
}  // namespace

std::string user_pictures_directory() { return known_folder(FOLDERID_Pictures); }
std::string user_home_directory() { return folder_from("USERPROFILE", FOLDERID_Profile); }

std::string user_data_root_override() {
    std::string root = absolute_env_folder("JAGE_USER_DATA_DIR"), value;
    if (root.empty() && get_env("JAGE_USER_DATA_DIR", value) && !value.empty()) warn_relative_user_data_root(value);
    return root;
}

std::string user_data_directory(std::string_view app) {
    const std::string root = user_data_root_override();
    return join(!root.empty() ? root : folder_from("APPDATA", FOLDERID_RoamingAppData), app);
}

std::string user_local_data_directory(std::string_view app) {
    const std::string root = user_data_root_override();
    return join(!root.empty() ? root : folder_from("LOCALAPPDATA", FOLDERID_LocalAppData), app);
}

std::string user_cache_directory(std::string_view app) {
    const std::string ov = absolute_env_folder("JAGE_USER_CACHE_DIR");
    const std::string p = !ov.empty() ? join(ov, app) : join(join(folder_from("LOCALAPPDATA", FOLDERID_LocalAppData), app), "cache");
    make_user_folder(p, app);
    return p;
}

}  // namespace jage::platform
