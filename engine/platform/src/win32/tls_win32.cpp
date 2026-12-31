// TLS on Windows through SChannel, the records over a TcpStream.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define WIN32_LEAN_AND_MEAN
#define SECURITY_WIN32
#define SCHANNEL_USE_BLACKLISTS  // SCH_CREDENTIALS and TLS_PARAMETERS
#include <winsock2.h>  // shutdown of a pending handshake's socket; before windows.h
#include <windows.h>
#include <subauth.h>
#include <sspi.h>
#include <schannel.h>
#include <wincrypt.h>
#include <dpapi.h>
#include <ncrypt.h>
#include <sddl.h>
#include <aclapi.h>
#include <shlobj.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/core/sha256.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/net.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/secret.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"
#include "jage/platform/tls.hpp"
#include "tls_bundle_win32.hpp"

namespace jage::platform {
namespace {

std::wstring to_wide(std::string_view s) {
    std::wstring w;
    if (s.empty()) return w;
    const int n = ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    w.resize(static_cast<std::size_t>(n));
    ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

// SCH_CREDENTIALS with TLS 1.2 and 1.3 where the host has it, else the legacy struct with TLS 1.2; SEC_E_OK or the first refusal.
SECURITY_STATUS acquire_credentials(bool server, DWORD flags, PCCERT_CONTEXT* certificate, CredHandle& out) {
    const ULONG use = server ? SECPKG_CRED_INBOUND : SECPKG_CRED_OUTBOUND;
    SECURITY_STATUS first = SEC_E_OK;
#if defined(SCH_CREDENTIALS_VERSION) && defined(SP_PROT_TLS1_3)
    TLS_PARAMETERS tls = {};
    tls.grbitDisabledProtocols = static_cast<DWORD>(~(SP_PROT_TLS1_2 | SP_PROT_TLS1_3));
    SCH_CREDENTIALS modern = {};
    modern.dwVersion = SCH_CREDENTIALS_VERSION;
    modern.dwFlags = flags;
    if (certificate != nullptr) { modern.cCreds = 1; modern.paCred = certificate; }
    modern.cTlsParameters = 1;
    modern.pTlsParameters = &tls;
    first = ::AcquireCredentialsHandleW(nullptr, const_cast<wchar_t*>(UNISP_NAME_W), use, nullptr, &modern, nullptr, nullptr, &out, nullptr);
    if (first == SEC_E_OK) return SEC_E_OK;
#endif
    SCHANNEL_CRED legacy = {};
    legacy.dwVersion = SCHANNEL_CRED_VERSION;
    legacy.dwFlags = flags | SCH_USE_STRONG_CRYPTO;
    if (certificate != nullptr) { legacy.cCreds = 1; legacy.paCred = certificate; }
    legacy.grbitEnabledProtocols = server ? SP_PROT_TLS1_2_SERVER : SP_PROT_TLS1_2_CLIENT;
    const SECURITY_STATUS second = ::AcquireCredentialsHandleW(nullptr, const_cast<wchar_t*>(UNISP_NAME_W), use, nullptr, &legacy, nullptr, nullptr, &out, nullptr);
    return (second == SEC_E_OK || first == SEC_E_OK) ? second : first;
}

std::string status_text(long status) {
    char text[16];
    std::snprintf(text, sizeof text, "0x%08lX", static_cast<unsigned long>(status));
    return text;
}

std::string to_utf8(std::wstring_view w) {
    std::string s;
    if (w.empty()) return s;
    const int n = ::WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return s;
    s.resize(static_cast<std::size_t>(n));
    ::WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

// A delete that left no key behind: done now, or the key was not there.
bool no_key_left(SECURITY_STATUS status) { return status == ERROR_SUCCESS || status == NTE_BAD_KEYSET || status == NTE_NOT_FOUND; }

// The listener's key records: one file <pid>-<16 hex digits> per running listener, holding the name the bundle's import gave its key.
std::string key_record_directory() { return join(engine_data_directory(), "tls-keys"); }

// The pid a record's file name starts with, 0 when the name is not a record's.
std::uint32_t record_owner(std::string_view name) {
    std::uint64_t pid = 0;
    std::size_t i = 0;
    for (; i < name.size() && name[i] >= '0' && name[i] <= '9' && pid <= 0xffffffffu; ++i) pid = pid * 10 + static_cast<std::uint64_t>(name[i] - '0');
    return (i > 0 && i < name.size() && name[i] == '-' && pid != 0 && pid <= 0xffffffffu) ? static_cast<std::uint32_t>(pid) : 0;
}

// A record's key name: one line of printable characters, at most 255; empty for anything else.
std::string record_key_name(const std::string& path) {
    std::string name;
    if (!read_text(path, name) || name.empty() || name.size() > 255) return {};
    for (const char c : name) if (static_cast<unsigned char>(c) < 0x20) return {};
    return name;
}

// Deletes the keys whose record names a process that has ended, and those records; a key that a live record names too stays.
void delete_keys_of_ended_processes() {
    const std::string folder = key_record_directory();
    std::vector<FileInfo> entries;
    if (!list_directory(folder, entries)) return;
    std::vector<std::string> live, stale_paths, stale_names;
    for (const FileInfo& e : entries) {
        const std::uint32_t owner = (e.directory || e.link) ? 0 : record_owner(e.name);
        if (owner == 0) continue;
        const std::string path = join(folder, e.name);
        const std::string name = record_key_name(path);
        if (owner == current_process_id() || process_alive(owner)) {
            if (!name.empty()) live.push_back(name);
            continue;
        }
        stale_paths.push_back(path);
        stale_names.push_back(name);
    }
    for (std::size_t i = 0; i < stale_paths.size(); ++i) {
        const std::string& name = stale_names[i];
        if (!name.empty() && std::find(live.begin(), live.end(), name) == live.end()) {
            if (!no_key_left(detail::delete_user_key(to_wide(name)))) continue;  // the record stays for a later start
        }
        (void)remove_file(stale_paths[i]);
    }
}

// The key names of the records of this and other live processes, except the record `own`; false when the records cannot be listed.
bool live_record_keys(const std::string& own, std::vector<std::string>& names) {
    names.clear();
    const std::string folder = key_record_directory();
    std::vector<FileInfo> entries;
    if (!list_directory(folder, entries)) return false;
    for (const FileInfo& e : entries) {
        const std::uint32_t owner = (e.directory || e.link) ? 0 : record_owner(e.name);
        if (owner == 0) continue;
        const std::string path = join(folder, e.name);
        if (path == own || (owner != current_process_id() && !process_alive(owner))) continue;
        std::string name = record_key_name(path);
        if (!name.empty()) names.push_back(std::move(name));
    }
    return true;
}

// Whether a record other than `own`, of this or another live process, names the key `name`; Unknown when the records cannot be listed.
enum class Shared { No, Yes, Unknown };
Shared another_live_record_names(const std::string& own, const std::string& name) {
    std::vector<std::string> names;
    if (!live_record_keys(own, names)) return Shared::Unknown;
    return std::find(names.begin(), names.end(), name) != names.end() ? Shared::Yes : Shared::No;
}

// The per-user lock of the key folder's label, the key records and the keys they name, across processes; held until destroyed.
class KeyStoreLock {
public:
    KeyStoreLock() {
        const std::wstring name = L"jage-tls-key-folder-" + to_wide(process_user_sid());
        handle_ = ::CreateMutexW(nullptr, FALSE, (L"Global\\" + name).c_str());
        if (handle_ == nullptr) handle_ = ::CreateMutexW(nullptr, FALSE, (L"Local\\" + name).c_str());
        if (handle_ == nullptr) return;
        const DWORD waited = ::WaitForSingleObject(handle_, 30000);
        held_ = waited == WAIT_OBJECT_0 || waited == WAIT_ABANDONED;
    }
    ~KeyStoreLock() {
        if (held_) (void)::ReleaseMutex(handle_);
        if (handle_ != nullptr) ::CloseHandle(handle_);
    }
    KeyStoreLock(const KeyStoreLock&) = delete;
    KeyStoreLock& operator=(const KeyStoreLock&) = delete;
    [[nodiscard]] bool held() const noexcept { return held_; }

private:
    HANDLE handle_ = nullptr;
    bool held_ = false;
};

// Whether this process's token is elevated and whether its Administrators group is enabled (not deny-only); "unknown" where it cannot tell.
std::string token_facts() {
    std::string elevated = "unknown";
    HANDLE token = nullptr;
    if (::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &token)) {
        TOKEN_ELEVATION elevation{};
        DWORD size = 0;
        if (::GetTokenInformation(token, TokenElevation, &elevation, sizeof elevation, &size) != 0) elevated = elevation.TokenIsElevated != 0 ? "yes" : "no";
        ::CloseHandle(token);
    }
    std::string administrators = "unknown";
    BYTE sid[SECURITY_MAX_SID_SIZE];
    DWORD sid_size = sizeof sid;
    BOOL member = FALSE;
    if (::CreateWellKnownSid(WinBuiltinAdministratorsSid, nullptr, sid, &sid_size) != 0 && ::CheckTokenMembership(nullptr, sid, &member) != 0) administrators = member != FALSE ? "yes" : "no";
    return "token elevated " + elevated + ", administrators enabled " + administrators;
}

// The account's Intermediate Certification Authorities store, the machine's for LocalSystem, and the records of what listeners put there.
struct ListenerChain {
    detail::ChainRecords records;
    ListenerChain() {
        const bool local_system = process_user_sid() == "S-1-5-18";
        records.folder = join(key_record_directory(), "ca");
        records.label = local_system ? "LocalMachine\\CA" : "CurrentUser\\CA";
        const DWORD location = local_system ? static_cast<DWORD>(CERT_SYSTEM_STORE_LOCAL_MACHINE) : static_cast<DWORD>(CERT_SYSTEM_STORE_CURRENT_USER);
        records.store = ::CertOpenStore(CERT_STORE_PROV_SYSTEM_W, 0, 0, location, L"CA");
    }
    ~ListenerChain() {
        if (records.store != nullptr) ::CertCloseStore(records.store, 0);
    }
    ListenerChain(const ListenerChain&) = delete;
    ListenerChain& operator=(const ListenerChain&) = delete;
};

// The listener's certificate with the bundle's chain, the key the import persisted and the record that names it; release deletes both,
// and the intermediates this listener added to the account's store unless another live record names them.
struct ListenerKey {
    detail::TlsBundle bundle;
    std::string record;
    std::string record_name;  // the record's file name, which its intermediate record shares
    bool chained = false;     // an intermediate record was written
    ListenerKey() = default;
    ListenerKey(const ListenerKey&) = delete;
    ListenerKey& operator=(const ListenerKey&) = delete;
    ~ListenerKey() { release(); }
    void release() {
        if (bundle.key.empty() && record.empty() && !chained) { bundle.close(); return; }
        const KeyStoreLock lock;
        const EngineRootAccess records(EngineRoot::Platform, key_record_directory());
        if (chained) {
            chained = false;
            const ListenerChain chain;
            const DWORD removed = detail::release_chain(chain.records, record_name);
            if (removed != ERROR_SUCCESS && removed != ERROR_INVALID_DATA)
                core::emit(core::Severity::Warning, "platform", "TLS listener: an intermediate certificate this listener added could not be removed (" + status_text(static_cast<long>(removed)) + "): its record stays for the next start");
        }
        // another listener on the same bundle uses the same key: it stays, and with an unknown answer this record stays for a later sweep
        const Shared shared = (bundle.key.empty() || record.empty()) ? Shared::No : another_live_record_names(record, to_utf8(bundle.key));
        if (shared != Shared::No) {
            bundle.key.clear();
            bundle.close();
            if (shared == Shared::Yes) (void)remove_file(record);
            record.clear();
            return;
        }
        const SECURITY_STATUS deleted = bundle.key.empty() ? static_cast<SECURITY_STATUS>(NTE_BAD_KEYSET) : detail::delete_user_key(bundle.key);
        bundle.key.clear();
        bundle.close();
        if (!record.empty() && no_key_left(deleted)) (void)remove_file(record);
        record.clear();
    }
    // A live listener's key that is this certificate's key serves this listener too; the copy this import made is deleted.
    void share_live_key() {
        std::vector<std::string> names;
        if (!live_record_keys({}, names)) return;
        for (const std::string& live : names) {
            const std::wstring name = to_wide(live);
            if (name == bundle.key || !detail::key_matches_certificate(name, bundle.leaf)) continue;
            const std::wstring own = bundle.key;
            if (!detail::name_key_on_certificate(bundle.leaf, name)) return;
            if (!no_key_left(detail::delete_user_key(own))) { (void)detail::name_key_on_certificate(bundle.leaf, own); return; }
            bundle.key = name;
            return;
        }
    }
    // Under the per-user lock: takes a live listener's copy of the key, records the key's name for this process, then protects the key
    // and reads it back; any refusal deletes the key unless another live record names it.
    bool keep(std::string& error) {
        share_live_key();
        std::uint8_t random[8];
        if (!secure_random(random)) { error = "no random bytes for the key's record"; release(); return false; }
        static constexpr char digits[] = "0123456789abcdef";
        std::string suffix;
        for (const std::uint8_t b : random) { suffix += digits[b >> 4]; suffix += digits[b & 15]; }
        const std::string folder = key_record_directory();
        record_name = std::to_string(current_process_id()) + "-" + suffix;
        const std::string path = join(folder, record_name);
        const std::string name = to_utf8(bundle.key);
        if (!create_directories(folder) || !create_exclusive(path, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(name.data()), name.size()))) {
            error = "the key's record could not be written";
            release();
            return false;
        }
        record = path;
        std::string failure;
        if (!detail::protect_user_key(bundle.key, process_user_sid(), failure)) {
            error = "the key could not be protected (" + failure + ")";
            release();
            return false;
        }
        return true;
    }
};

}  // namespace

namespace detail {

namespace {

// Deletes a key the import put anywhere but the user's software key store.
void delete_other_key(const CRYPT_KEY_PROV_INFO& info) {
    if (info.pwszContainerName == nullptr) return;
    if (info.dwProvType == 0) {
        NCRYPT_PROV_HANDLE provider = 0;
        if (::NCryptOpenStorageProvider(&provider, info.pwszProvName, 0) != ERROR_SUCCESS) return;
        NCRYPT_KEY_HANDLE key = 0;
        const DWORD scope = (info.dwFlags & CRYPT_MACHINE_KEYSET) != 0 ? DWORD{NCRYPT_MACHINE_KEY_FLAG} : DWORD{0};
        if (::NCryptOpenKey(provider, &key, info.pwszContainerName, 0, scope | NCRYPT_SILENT_FLAG) == ERROR_SUCCESS && ::NCryptDeleteKey(key, NCRYPT_SILENT_FLAG) != ERROR_SUCCESS) ::NCryptFreeObject(key);
        ::NCryptFreeObject(provider);
        return;
    }
    HCRYPTPROV legacy = 0;
    (void)::CryptAcquireContextW(&legacy, info.pwszContainerName, info.pwszProvName, info.dwProvType, CRYPT_DELETEKEYSET | CRYPT_SILENT | (info.dwFlags & CRYPT_MACHINE_KEYSET));
}

// A folder label left by a start that ended between begin and end: exactly the inherit-only medium label.
bool is_inherited_label(PACL sacl) {
    void* ace = nullptr;
    if (sacl == nullptr || sacl->AceCount != 1 || ::GetAce(sacl, 0, &ace) == 0) return false;
    const auto* header = static_cast<const ACE_HEADER*>(ace);
    if (header->AceType != SYSTEM_MANDATORY_LABEL_ACE_TYPE || header->AceFlags != (OBJECT_INHERIT_ACE | INHERIT_ONLY_ACE)) return false;
    auto* label = static_cast<SYSTEM_MANDATORY_LABEL_ACE*>(ace);
    BYTE medium[SECURITY_MAX_SID_SIZE];
    DWORD medium_size = sizeof medium;
    return label->Mask == static_cast<DWORD>(SYSTEM_MANDATORY_LABEL_NO_WRITE_UP | SYSTEM_MANDATORY_LABEL_NO_READ_UP | SYSTEM_MANDATORY_LABEL_NO_EXECUTE_UP) &&
           ::CreateWellKnownSid(WinMediumLabelSid, nullptr, medium, &medium_size) != 0 && ::EqualSid(&label->SidStart, medium) != 0;
}

}  // namespace

void TlsBundle::close() noexcept {
    if (!key.empty()) (void)delete_user_key(key);
    key.clear();
    if (leaf != nullptr) { ::CertFreeCertificateContext(leaf); leaf = nullptr; }
    if (store != nullptr) { ::CertCloseStore(store, 0); store = nullptr; }
}

namespace {

// A folder's label as SDDL, "none" when it has none; empty with `status` set when it cannot be read.
std::wstring folder_label_sddl(const std::wstring& folder, bool& inherited, DWORD& status) {
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    PACL sacl = nullptr;
    inherited = false;
    status = ::GetNamedSecurityInfoW(folder.c_str(), SE_FILE_OBJECT, static_cast<DWORD>(LABEL_SECURITY_INFORMATION), nullptr, nullptr, nullptr, &sacl, &descriptor);
    if (status != ERROR_SUCCESS) return {};
    std::wstring out = L"none";
    if (sacl != nullptr && sacl->AceCount > 0) {
        inherited = is_inherited_label(sacl);
        LPWSTR text = nullptr;
        if (::ConvertSecurityDescriptorToStringSecurityDescriptorW(descriptor, SDDL_REVISION_1, static_cast<DWORD>(LABEL_SECURITY_INFORMATION), &text, nullptr) == 0) status = ::GetLastError();
        else out = text;
        if (text != nullptr) ::LocalFree(text);
    }
    ::LocalFree(descriptor);
    return status == ERROR_SUCCESS ? out : std::wstring();
}

// Sets a folder's label from SDDL, or removes it for "none", without touching a file in it; ERROR_SUCCESS or the refusal.
DWORD set_folder_label(const std::wstring& folder, const std::wstring& sddl) {
    if (sddl == L"none") {
        ACL empty{};
        SECURITY_DESCRIPTOR descriptor{};
        if (::InitializeAcl(&empty, static_cast<DWORD>(sizeof empty), ACL_REVISION) == 0 || ::InitializeSecurityDescriptor(&descriptor, SECURITY_DESCRIPTOR_REVISION) == 0 ||
            ::SetSecurityDescriptorSacl(&descriptor, TRUE, &empty, FALSE) == 0 || ::SetFileSecurityW(folder.c_str(), static_cast<DWORD>(LABEL_SECURITY_INFORMATION), &descriptor) == 0)
            return ::GetLastError();
        return ERROR_SUCCESS;
    }
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    if (::ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &descriptor, nullptr) == 0) return ::GetLastError();
    const DWORD status = ::SetFileSecurityW(folder.c_str(), static_cast<DWORD>(LABEL_SECURITY_INFORMATION), descriptor) != 0 ? DWORD{ERROR_SUCCESS} : ::GetLastError();
    ::LocalFree(descriptor);
    return status;
}

}  // namespace

bool KeyFolderLabel::begin(const std::wstring& folder_path, const std::string& record_path, const std::wstring& lock_name, std::string& error) {
    folder = folder_path;
    record = record_path;
    original.clear();
    if (folder.empty()) { error = "no user key folder"; return false; }
    const EngineRootAccess keys(EngineRoot::System, to_utf8(folder));
    if (::GetFileAttributesW(folder.c_str()) == INVALID_FILE_ATTRIBUTES && !create_directories(to_utf8(folder))) { error = "the user key folder could not be created"; return false; }
    lock = ::CreateMutexW(nullptr, FALSE, (L"Global\\" + lock_name).c_str());
    if (lock == nullptr) lock = ::CreateMutexW(nullptr, FALSE, (L"Local\\" + lock_name).c_str());
    if (lock == nullptr) { error = "the key folder's lock " + status_text(static_cast<long>(::GetLastError())); return false; }
    const DWORD waited = ::WaitForSingleObject(lock, 30000);
    if (waited != WAIT_OBJECT_0 && waited != WAIT_ABANDONED) {
        ::CloseHandle(lock);
        lock = nullptr;
        error = "the key folder's lock is held by another start";
        return false;
    }
    std::string recorded;
    if (exists(record)) {
        // a start that ended between setting the label and putting it back left the folder's earlier state here
        if (read_text(record, recorded) && (recorded == "none" || recorded.rfind("S:", 0) == 0)) {
            original = to_wide(recorded);
            core::emit(core::Severity::Info, "platform", "TLS listener: the user key folder's label is put back from the record of a start that ended before it could (" + recorded + ")");
        } else {
            (void)remove_file(record);
        }
    }
    if (original.empty()) {
        bool inherited = false;
        DWORD status = ERROR_SUCCESS;
        original = folder_label_sddl(folder, inherited, status);
        if (original.empty()) { error = "the key folder's label read " + status_text(static_cast<long>(status)); return false; }
        if (inherited)
            core::emit(core::Severity::Warning, "platform", "TLS listener: the user key folder carries the inherit-only medium label of a start that ended before putting it back, and no record of its earlier state: the label stays");
        const std::string text = to_utf8(original);
        if (!create_exclusive(record, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(text.data()), text.size()))) {
            error = "the key folder's label could not be recorded";
            return false;
        }
    }
    const DWORD set = set_folder_label(folder, L"S:(ML;OIIO;NRNWNX;;;ME)");
    if (set != ERROR_SUCCESS) {
        (void)remove_file(record);
        error = "the key folder's label " + status_text(static_cast<long>(set));
        return false;
    }
    labelled = true;
    return true;
}

DWORD KeyFolderLabel::end() {
    DWORD status = ERROR_SUCCESS;
    if (labelled) {
        labelled = false;
        status = set_folder_label(folder, original);
        if (status == ERROR_SUCCESS) (void)remove_file(record);
    }
    if (lock != nullptr) {
        (void)::ReleaseMutex(lock);
        ::CloseHandle(lock);
        lock = nullptr;
    }
    return status;
}

void KeyFolderLabel::abandon() {
    labelled = false;
    if (lock != nullptr) {
        (void)::ReleaseMutex(lock);
        ::CloseHandle(lock);
        lock = nullptr;
    }
}

SECURITY_STATUS delete_user_key(const std::wstring& name) {
    NCRYPT_PROV_HANDLE provider = 0;
    SECURITY_STATUS status = ::NCryptOpenStorageProvider(&provider, MS_KEY_STORAGE_PROVIDER, 0);
    if (status != ERROR_SUCCESS) return status;
    NCRYPT_KEY_HANDLE key = 0;
    status = ::NCryptOpenKey(provider, &key, name.c_str(), 0, NCRYPT_SILENT_FLAG);
    if (status == ERROR_SUCCESS) {
        status = ::NCryptDeleteKey(key, NCRYPT_SILENT_FLAG);
        if (status != ERROR_SUCCESS) ::NCryptFreeObject(key);
    }
    ::NCryptFreeObject(provider);
    return status;
}

bool import_tls_bundle(std::span<const std::uint8_t> pkcs12, std::string_view password, TlsBundle& out, std::string& error) {
    out.close();
    CRYPT_DATA_BLOB blob = {static_cast<DWORD>(pkcs12.size()), const_cast<BYTE*>(pkcs12.data())};
    KeyFolderLabel folder;
    std::string folder_error;
    const std::string user = process_user_sid();
    const bool prepared = create_directories(key_record_directory()) &&
                          folder.begin(user_key_folder(user), join(key_record_directory(), "folder-label"), L"jage-tls-key-folder-" + to_wide(user), folder_error);
    if (!prepared) { error = "the user key folder could not be prepared (" + (folder_error.empty() ? std::string("no record folder") : folder_error) + ")"; return false; }
    std::wstring wpassword = to_wide(password);
    // no CRYPT_EXPORTABLE: the key is stored with export policy 0
    out.store = ::PFXImportCertStore(&blob, wpassword.c_str(), PKCS12_ALWAYS_CNG_KSP | CRYPT_USER_KEYSET);
    const long import_status = out.store == nullptr ? static_cast<long>(::GetLastError()) : 0;
    secure_zero(wpassword.data(), wpassword.size() * sizeof(wchar_t));
    const DWORD restored = folder.end();
    if (restored != ERROR_SUCCESS)
        core::emit(core::Severity::Warning, "platform", "TLS listener: the user key folder keeps the inherit-only medium label until the next start puts back its recorded label (" + status_text(static_cast<long>(restored)) + ")");
    if (out.store == nullptr) { error = "cannot import the PKCS#12 TLS bundle into the user's key store (" + status_text(import_status) + ": a wrong password, a damaged file or a refused key store)"; return false; }
    bool elsewhere = false;
    long info_status = 0;
    for (PCCERT_CONTEXT c = ::CertEnumCertificatesInStore(out.store, nullptr); c != nullptr; c = ::CertEnumCertificatesInStore(out.store, c)) {
        DWORD size = 0;
        if (::CertGetCertificateContextProperty(c, CERT_KEY_PROV_INFO_PROP_ID, nullptr, &size) == FALSE || size < sizeof(CRYPT_KEY_PROV_INFO)) continue;
        std::vector<std::uint8_t> buffer(size);
        if (::CertGetCertificateContextProperty(c, CERT_KEY_PROV_INFO_PROP_ID, buffer.data(), &size) == FALSE) { info_status = static_cast<long>(::GetLastError()); continue; }
        const auto* info = static_cast<const CRYPT_KEY_PROV_INFO*>(static_cast<const void*>(buffer.data()));
        if (info->pwszContainerName == nullptr || info->pwszContainerName[0] == 0) continue;
        const bool user_store = info->dwProvType == 0 && info->pwszProvName != nullptr && ::CompareStringOrdinal(info->pwszProvName, -1, MS_KEY_STORAGE_PROVIDER, -1, TRUE) == CSTR_EQUAL && (info->dwFlags & CRYPT_MACHINE_KEYSET) == 0;
        if (!user_store) { delete_other_key(*info); elsewhere = true; continue; }
        if (out.leaf == nullptr) { out.leaf = ::CertDuplicateCertificateContext(c); out.key = info->pwszContainerName; }
        else if (out.key != info->pwszContainerName) (void)delete_user_key(info->pwszContainerName);
    }
    if (elsewhere || out.leaf == nullptr) {
        error = elsewhere ? "the import put a key outside the user's software key store" : "the PKCS#12 bundle holds no certificate with a key in the user's key store (key info " + status_text(info_status) + ")";
        out.close();
        return false;
    }
    return true;
}

bool key_matches_certificate(const std::wstring& name, PCCERT_CONTEXT certificate) {
    if (certificate == nullptr || certificate->pCertInfo == nullptr) return false;
    NCRYPT_PROV_HANDLE provider = 0;
    if (::NCryptOpenStorageProvider(&provider, MS_KEY_STORAGE_PROVIDER, 0) != ERROR_SUCCESS) return false;
    NCRYPT_KEY_HANDLE key = 0;
    bool same = false;
    if (::NCryptOpenKey(provider, &key, name.c_str(), 0, NCRYPT_SILENT_FLAG) == ERROR_SUCCESS) {
        DWORD size = 0;
        if (::CryptExportPublicKeyInfo(key, AT_KEYEXCHANGE, X509_ASN_ENCODING, nullptr, &size) != FALSE && size >= sizeof(CERT_PUBLIC_KEY_INFO)) {
            std::vector<std::uint8_t> buffer(size);
            auto* info = static_cast<CERT_PUBLIC_KEY_INFO*>(static_cast<void*>(buffer.data()));
            same = ::CryptExportPublicKeyInfo(key, AT_KEYEXCHANGE, X509_ASN_ENCODING, info, &size) != FALSE &&
                   ::CertComparePublicKeyInfo(X509_ASN_ENCODING, info, &certificate->pCertInfo->SubjectPublicKeyInfo) != FALSE;
        }
        ::NCryptFreeObject(key);
    }
    ::NCryptFreeObject(provider);
    return same;
}

bool name_key_on_certificate(PCCERT_CONTEXT certificate, const std::wstring& name) {
    DWORD size = 0;
    if (certificate == nullptr || name.empty() || ::CertGetCertificateContextProperty(certificate, CERT_KEY_PROV_INFO_PROP_ID, nullptr, &size) == FALSE || size < sizeof(CRYPT_KEY_PROV_INFO))
        return false;
    std::vector<std::uint8_t> buffer(size);
    if (::CertGetCertificateContextProperty(certificate, CERT_KEY_PROV_INFO_PROP_ID, buffer.data(), &size) == FALSE) return false;
    CRYPT_KEY_PROV_INFO info = *static_cast<const CRYPT_KEY_PROV_INFO*>(static_cast<const void*>(buffer.data()));
    std::wstring container = name;
    info.pwszContainerName = container.data();
    // a key handle cached on the certificate would still be the import's own copy
    (void)::CertSetCertificateContextProperty(certificate, CERT_KEY_CONTEXT_PROP_ID, 0, nullptr);
    return ::CertSetCertificateContextProperty(certificate, CERT_KEY_PROV_INFO_PROP_ID, 0, &info) != FALSE;
}

std::string certificate_thumbprint(PCCERT_CONTEXT certificate) {
    BYTE hash[20];
    DWORD size = sizeof hash;
    if (certificate == nullptr || ::CertGetCertificateContextProperty(certificate, CERT_SHA1_HASH_PROP_ID, hash, &size) == FALSE || size != sizeof hash) return {};
    static constexpr char digits[] = "0123456789abcdef";
    std::string out;
    for (const BYTE b : hash) { out += digits[b >> 4]; out += digits[b & 15]; }
    return out;
}

namespace {

struct ChainEntry {
    std::string thumbprint;
    bool added = false;
};

bool is_thumbprint(std::string_view text) {
    if (text.size() != 40) return false;
    for (const char c : text) if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    return true;
}

// A record's entries; false when it is missing, names another store or holds a line of any other form.
bool read_chain_record(const std::string& path, const std::string& label, std::vector<ChainEntry>& out) {
    out.clear();
    std::string text;
    if (!read_text(path, text)) return false;
    std::size_t at = 0;
    bool first = true;
    while (at < text.size()) {
        std::size_t end = text.find('\n', at);
        if (end == std::string::npos) end = text.size();
        const std::string line = text.substr(at, end - at);
        at = end + 1;
        if (first) {
            if (line != "store " + label) return false;
            first = false;
            continue;
        }
        const std::size_t space = line.find(' ');
        const std::string mark = space == std::string::npos ? std::string() : line.substr(space + 1);
        if (space == std::string::npos || !is_thumbprint(std::string_view(line).substr(0, space)) || (mark != "added" && mark != "present")) return false;
        out.push_back({line.substr(0, space), mark == "added"});
    }
    return !first;
}

bool record_process_alive(std::uint32_t owner) { return owner == current_process_id() || process_alive(owner); }

// The entries of every readable record of a live process in the folder but the record `own`; false when the records cannot be listed.
bool live_chain_entries(const ChainRecords& records, const std::string& own, std::vector<ChainEntry>& all) {
    std::vector<FileInfo> files;
    all.clear();
    if (!list_if_there(records.folder, files)) return false;
    for (const FileInfo& f : files) {
        const std::uint32_t owner = (f.directory || f.link) ? 0 : record_owner(f.name);
        const std::string path = join(records.folder, f.name);
        if (owner == 0 || path == own || !record_process_alive(owner)) continue;
        std::vector<ChainEntry> entries;
        if (read_chain_record(path, records.label, entries)) all.insert(all.end(), entries.begin(), entries.end());
    }
    return true;
}

bool has_thumbprint(const std::vector<ChainEntry>& entries, const std::string& thumbprint) {
    return std::any_of(entries.begin(), entries.end(), [&](const ChainEntry& e) { return e.thumbprint == thumbprint; });
}

PCCERT_CONTEXT find_by_thumbprint(HCERTSTORE store, const std::string& thumbprint) {
    BYTE hash[20];
    for (std::size_t i = 0; i < sizeof hash; ++i) {
        const auto nibble = [](char c) { return static_cast<BYTE>(c <= '9' ? c - '0' : c - 'a' + 10); };
        hash[i] = static_cast<BYTE>((nibble(thumbprint[2 * i]) << 4) | nibble(thumbprint[2 * i + 1]));
    }
    CRYPT_HASH_BLOB blob = {static_cast<DWORD>(sizeof hash), hash};
    return ::CertFindCertificateInStore(store, X509_ASN_ENCODING, 0, CERT_FIND_SHA1_HASH, &blob, nullptr);
}

// Removes from the store each certificate the record has as added that no live record but `own` names; ERROR_SUCCESS or the first refusal.
DWORD remove_unshared(const ChainRecords& records, const std::string& own, const std::vector<ChainEntry>& entries) {
    std::vector<ChainEntry> live;
    if (!live_chain_entries(records, own, live)) return ERROR_READ_FAULT;
    DWORD status = ERROR_SUCCESS;
    for (const ChainEntry& e : entries) {
        if (!e.added || has_thumbprint(live, e.thumbprint)) continue;
        PCCERT_CONTEXT found = find_by_thumbprint(records.store, e.thumbprint);
        if (found != nullptr && ::CertDeleteCertificateFromStore(found) == FALSE && status == ERROR_SUCCESS) status = ::GetLastError();
    }
    return status;
}

void warn_unreadable(const std::string& name) {
    core::emit(core::Severity::Warning, "platform", "TLS listener: the intermediate certificate record " + name + " cannot be read: the Intermediate Certification Authorities store is left as it is and the record stays");
}

}  // namespace

DWORD add_chain(const ChainRecords& records, const std::string& name, HCERTSTORE bundle, PCCERT_CONTEXT leaf, int& added, int& present) {
    added = 0;
    present = 0;
    if (bundle == nullptr || records.store == nullptr) return records.store == nullptr ? DWORD{ERROR_NOT_FOUND} : DWORD{ERROR_SUCCESS};
    struct Pick {
        PCCERT_CONTEXT certificate;
        std::string thumbprint;
        bool there;
    };
    std::vector<Pick> picks;
    for (PCCERT_CONTEXT c = ::CertEnumCertificatesInStore(bundle, nullptr); c != nullptr; c = ::CertEnumCertificatesInStore(bundle, c)) {
        if (leaf != nullptr && ::CertCompareCertificate(X509_ASN_ENCODING, c->pCertInfo, leaf->pCertInfo) != FALSE) continue;
        if (::CertCompareCertificateName(X509_ASN_ENCODING, &c->pCertInfo->Subject, &c->pCertInfo->Issuer) != FALSE) continue;  // a root
        std::string thumbprint = certificate_thumbprint(c);
        if (thumbprint.empty()) continue;
        PCCERT_CONTEXT found = find_by_thumbprint(records.store, thumbprint);
        if (found != nullptr) ::CertFreeCertificateContext(found);
        picks.push_back({::CertDuplicateCertificateContext(c), std::move(thumbprint), found != nullptr});
    }
    if (picks.empty()) return ERROR_SUCCESS;
    std::vector<ChainEntry> live;
    if (!live_chain_entries(records, {}, live)) {
        for (const Pick& p : picks) ::CertFreeCertificateContext(p.certificate);
        return ERROR_READ_FAULT;
    }
    std::string text = "store " + records.label;
    for (const Pick& p : picks) {
        // one that another live listener added is this listener's to share, not the store's own
        const bool mine = !p.there || std::any_of(live.begin(), live.end(), [&](const ChainEntry& e) { return e.added && e.thumbprint == p.thumbprint; });
        text += "\n" + p.thumbprint + (mine ? " added" : " present");
        ++(mine ? added : present);
    }
    DWORD status = ERROR_SUCCESS;
    if (!create_directories(records.folder) || !create_exclusive(join(records.folder, name), std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(text.data()), text.size()))) {
        status = ERROR_WRITE_FAULT;
        added = 0;
        present = 0;
    }
    for (const Pick& p : picks) {
        if (status == ERROR_SUCCESS && !p.there &&
            ::CertAddEncodedCertificateToStore(records.store, X509_ASN_ENCODING, p.certificate->pbCertEncoded, p.certificate->cbCertEncoded, CERT_STORE_ADD_USE_EXISTING, nullptr) == FALSE)
            status = ::GetLastError();
        ::CertFreeCertificateContext(p.certificate);
    }
    return status;
}

DWORD release_chain(const ChainRecords& records, const std::string& name) {
    const std::string path = join(records.folder, name);
    if (!exists(path)) return ERROR_SUCCESS;
    if (records.store == nullptr) return ERROR_NOT_FOUND;
    std::vector<ChainEntry> entries;
    if (!read_chain_record(path, records.label, entries)) {
        warn_unreadable(name);
        return ERROR_INVALID_DATA;
    }
    const DWORD status = remove_unshared(records, path, entries);
    if (status == ERROR_SUCCESS) (void)remove_file(path);
    return status;
}

void sweep_chains(const ChainRecords& records) {
    std::vector<FileInfo> files;
    if (!list_directory(records.folder, files)) return;
    for (const FileInfo& f : files) {
        const std::uint32_t owner = (f.directory || f.link) ? 0 : record_owner(f.name);
        if (owner == 0 || record_process_alive(owner)) continue;
        const DWORD status = release_chain(records, f.name);
        if (status != ERROR_SUCCESS && status != ERROR_INVALID_DATA)
            core::emit(core::Severity::Warning, "platform", "TLS listener: an intermediate certificate of the ended start " + f.name + " could not be removed (" + status_text(static_cast<long>(status)) + "): its record stays for the next start");
    }
}

SECURITY_STATUS set_key_security(NCRYPT_KEY_HANDLE key, const std::wstring& sddl, DWORD part) {
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    ULONG size = 0;
    if (::ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &descriptor, &size) == 0) return static_cast<SECURITY_STATUS>(::GetLastError());
    const SECURITY_STATUS status = ::NCryptSetProperty(key, NCRYPT_SECURITY_DESCR_PROPERTY, static_cast<PBYTE>(descriptor), size, part | NCRYPT_SILENT_FLAG);
    ::LocalFree(descriptor);
    return status;
}

namespace {

std::string sid_string(PSID sid) {
    LPWSTR text = nullptr;
    if (sid == nullptr || ::ConvertSidToStringSidW(sid, &text) == 0) return "?";
    std::string narrow;
    for (const wchar_t* c = text; *c != 0; ++c) narrow += static_cast<char>(*c);
    ::LocalFree(text);
    return narrow;
}

// One part of a key's security descriptor, self-relative; ERROR_SUCCESS or the refusal.
SECURITY_STATUS read_descriptor(NCRYPT_KEY_HANDLE key, DWORD part, std::vector<std::uint8_t>& out) {
    DWORD size = 0;
    SECURITY_STATUS status = ::NCryptGetProperty(key, NCRYPT_SECURITY_DESCR_PROPERTY, nullptr, 0, &size, part | NCRYPT_SILENT_FLAG);
    if (status != ERROR_SUCCESS) return status;
    if (size == 0) return static_cast<SECURITY_STATUS>(ERROR_INVALID_SECURITY_DESCR);
    out.assign(size, 0);
    status = ::NCryptGetProperty(key, NCRYPT_SECURITY_DESCR_PROPERTY, out.data(), size, &size, part | NCRYPT_SILENT_FLAG);
    return status;
}

}  // namespace

TlsKeyProtection read_key_protection(NCRYPT_KEY_HANDLE key) {
    TlsKeyProtection p;
    DWORD size = 0;
    p.export_status = ::NCryptGetProperty(key, NCRYPT_EXPORT_POLICY_PROPERTY, reinterpret_cast<PBYTE>(&p.export_policy), sizeof p.export_policy, &size, NCRYPT_SILENT_FLAG);
    std::vector<std::uint8_t> descriptor;
    p.dacl_status = read_descriptor(key, static_cast<DWORD>(DACL_SECURITY_INFORMATION), descriptor);
    if (p.dacl_status == ERROR_SUCCESS) {
        BOOL present = FALSE, defaulted = FALSE;
        PACL dacl = nullptr;
        SECURITY_DESCRIPTOR_CONTROL control = 0;
        DWORD revision = 0;
        if (::GetSecurityDescriptorControl(descriptor.data(), &control, &revision) == 0 || ::GetSecurityDescriptorDacl(descriptor.data(), &present, &dacl, &defaulted) == 0) p.dacl_status = static_cast<long>(::GetLastError());
        else if (present == FALSE || dacl == nullptr) p.dacl_status = static_cast<long>(ERROR_INVALID_ACL);
        else {
            p.dacl_protected = (control & SE_DACL_PROTECTED) != 0;
            for (DWORD i = 0; i < dacl->AceCount; ++i) {
                void* ace = nullptr;
                if (::GetAce(dacl, i, &ace) == 0 || static_cast<ACE_HEADER*>(ace)->AceType != ACCESS_ALLOWED_ACE_TYPE) { p.allowed.emplace_back("?"); continue; }
                p.allowed.push_back(sid_string(&static_cast<ACCESS_ALLOWED_ACE*>(ace)->SidStart));
            }
        }
    }
    p.owner_status = read_descriptor(key, static_cast<DWORD>(OWNER_SECURITY_INFORMATION), descriptor);
    if (p.owner_status == ERROR_SUCCESS) {
        PSID owner = nullptr;
        BOOL defaulted = FALSE;
        if (::GetSecurityDescriptorOwner(descriptor.data(), &owner, &defaulted) == 0) p.owner_status = static_cast<long>(::GetLastError());
        else p.owner = owner != nullptr ? sid_string(owner) : "none";
    }
    p.label_status = read_descriptor(key, static_cast<DWORD>(LABEL_SECURITY_INFORMATION), descriptor);
    if (p.label_status == ERROR_SUCCESS) {
        BOOL present = FALSE, defaulted = FALSE;
        PACL sacl = nullptr;
        if (::GetSecurityDescriptorSacl(descriptor.data(), &present, &sacl, &defaulted) == 0) p.label_status = static_cast<long>(::GetLastError());
        for (DWORD i = 0; p.label_status == ERROR_SUCCESS && present != FALSE && sacl != nullptr && i < sacl->AceCount; ++i) {
            void* ace = nullptr;
            if (::GetAce(sacl, i, &ace) == 0 || static_cast<ACE_HEADER*>(ace)->AceType != SYSTEM_MANDATORY_LABEL_ACE_TYPE) continue;
            auto* label = static_cast<SYSTEM_MANDATORY_LABEL_ACE*>(ace);
            p.labels.push_back(sid_string(&label->SidStart) + " " + std::to_string(label->Mask));
        }
    }
    return p;
}

std::string medium_label() { return "S-1-16-8192 " + std::to_string(SYSTEM_MANDATORY_LABEL_NO_WRITE_UP | SYSTEM_MANDATORY_LABEL_NO_READ_UP | SYSTEM_MANDATORY_LABEL_NO_EXECUTE_UP); }

std::string key_protection_differs(const TlsKeyProtection& p, const std::string& user_sid) {
    if (p.export_status != ERROR_SUCCESS || p.export_policy != 0) return "export policy";
    std::vector<std::string> allowed = p.allowed, expected{user_sid};
    if (user_sid != "S-1-5-18") expected.emplace_back("S-1-5-18");
    std::sort(allowed.begin(), allowed.end());
    std::sort(expected.begin(), expected.end());
    if (p.dacl_status != ERROR_SUCCESS || !p.dacl_protected || allowed != expected) return "access list";
    if (p.owner_status != ERROR_SUCCESS || p.owner != user_sid) return "owner";
    if (p.label_status != ERROR_SUCCESS || p.labels != std::vector<std::string>{medium_label()}) return "integrity label";
    return {};
}

std::wstring user_key_folder(const std::string& user_sid) {
    const bool local_system = user_sid == "S-1-5-18";
    PWSTR root = nullptr;
    const HRESULT found = ::SHGetKnownFolderPath(local_system ? FOLDERID_ProgramData : FOLDERID_RoamingAppData, KF_FLAG_DEFAULT, nullptr, &root);
    std::wstring folder = SUCCEEDED(found) && root != nullptr ? std::wstring(root) + (local_system ? L"\\Microsoft\\Crypto\\SystemKeys" : L"\\Microsoft\\Crypto\\Keys") : std::wstring();
    if (root != nullptr) ::CoTaskMemFree(root);
    return folder;
}

std::wstring user_key_file(NCRYPT_KEY_HANDLE key, const std::string& user_sid, SECURITY_STATUS& status) {
    wchar_t unique[MAX_PATH + 1] = {};
    DWORD size = 0;
    status = ::NCryptGetProperty(key, NCRYPT_UNIQUE_NAME_PROPERTY, reinterpret_cast<PBYTE>(unique), static_cast<DWORD>(sizeof unique - sizeof(wchar_t)), &size, NCRYPT_SILENT_FLAG);
    if (status != ERROR_SUCCESS) return {};
    const std::wstring name = unique;
    if (name.empty() || name.find_first_of(L"\\/:") != std::wstring::npos) { status = static_cast<SECURITY_STATUS>(ERROR_BAD_PATHNAME); return {}; }
    const std::wstring folder = user_key_folder(user_sid);
    if (folder.empty()) { status = static_cast<SECURITY_STATUS>(ERROR_PATH_NOT_FOUND); return {}; }
    const std::wstring path = folder + L"\\" + name;
    if (::GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) { status = static_cast<SECURITY_STATUS>(::GetLastError()); return {}; }
    return path;
}

DWORD protect_key_file(const std::wstring& path, const std::string& user_sid) {
    const std::wstring sid = to_wide(user_sid);
    const std::wstring sddl = L"O:" + sid + L"D:P(A;;FA;;;" + sid + L")" + (user_sid == "S-1-5-18" ? L"" : L"(A;;FA;;;SY)") + L"S:(ML;;NRNWNX;;;ME)";
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    if (::ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &descriptor, nullptr) == 0) return ::GetLastError();
    PSID owner = nullptr;
    PACL dacl = nullptr, sacl = nullptr;
    BOOL owner_defaulted = FALSE, dacl_present = FALSE, dacl_defaulted = FALSE, sacl_present = FALSE, sacl_defaulted = FALSE;
    DWORD status = (::GetSecurityDescriptorOwner(descriptor, &owner, &owner_defaulted) != 0 && ::GetSecurityDescriptorDacl(descriptor, &dacl_present, &dacl, &dacl_defaulted) != 0 &&
                    ::GetSecurityDescriptorSacl(descriptor, &sacl_present, &sacl, &sacl_defaulted) != 0)
                       ? DWORD{ERROR_SUCCESS}
                       : ::GetLastError();
    std::wstring name = path;
    const DWORD parts = static_cast<DWORD>(OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION | LABEL_SECURITY_INFORMATION);
    if (status == ERROR_SUCCESS) status = ::SetNamedSecurityInfoW(name.data(), SE_FILE_OBJECT, parts, owner, nullptr, dacl, sacl);
    ::LocalFree(descriptor);
    return status;
}

DWORD key_file_labels(const std::wstring& path, std::vector<std::string>& labels) {
    labels.clear();
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    PACL sacl = nullptr;
    const DWORD status = ::GetNamedSecurityInfoW(path.c_str(), SE_FILE_OBJECT, static_cast<DWORD>(LABEL_SECURITY_INFORMATION), nullptr, nullptr, nullptr, &sacl, &descriptor);
    for (DWORD i = 0; status == ERROR_SUCCESS && sacl != nullptr && i < sacl->AceCount; ++i) {
        void* ace = nullptr;
        if (::GetAce(sacl, i, &ace) == 0 || static_cast<ACE_HEADER*>(ace)->AceType != SYSTEM_MANDATORY_LABEL_ACE_TYPE) continue;
        auto* label = static_cast<SYSTEM_MANDATORY_LABEL_ACE*>(ace);
        labels.push_back(sid_string(&label->SidStart) + " " + std::to_string(label->Mask));
    }
    if (descriptor != nullptr) ::LocalFree(descriptor);
    return status;
}

LowIntegrityUse low_integrity_use(const std::wstring& name, const std::wstring& path) {
    LowIntegrityUse use;
    HANDLE previous = nullptr;
    if (::OpenThreadToken(::GetCurrentThread(), TOKEN_IMPERSONATE, TRUE, &previous) == 0) previous = nullptr;
    HANDLE process = nullptr, low = nullptr;
    if (::OpenProcessToken(::GetCurrentProcess(), TOKEN_DUPLICATE | TOKEN_QUERY, &process) == 0) use.token = static_cast<long>(::GetLastError());
    if (use.token == 0 && ::DuplicateTokenEx(process, TOKEN_IMPERSONATE | TOKEN_QUERY | TOKEN_ADJUST_DEFAULT, nullptr, SecurityImpersonation, TokenImpersonation, &low) == 0) use.token = static_cast<long>(::GetLastError());
    if (process != nullptr) ::CloseHandle(process);
    BYTE sid[SECURITY_MAX_SID_SIZE];
    DWORD sid_size = sizeof sid;
    if (use.token == 0 && ::CreateWellKnownSid(WinLowLabelSid, nullptr, sid, &sid_size) == 0) use.token = static_cast<long>(::GetLastError());
    TOKEN_MANDATORY_LABEL level{};
    level.Label.Sid = sid;
    level.Label.Attributes = SE_GROUP_INTEGRITY;
    if (use.token == 0 && ::SetTokenInformation(low, TokenIntegrityLevel, &level, static_cast<DWORD>(sizeof level) + ::GetLengthSid(sid)) == 0) use.token = static_cast<long>(::GetLastError());
    if (use.token == 0 && ::SetThreadToken(nullptr, low) == 0) use.token = static_cast<long>(::GetLastError());
    if (use.token == 0) {
        NCRYPT_PROV_HANDLE provider = 0;
        use.open = ::NCryptOpenStorageProvider(&provider, MS_KEY_STORAGE_PROVIDER, 0);
        if (use.open == ERROR_SUCCESS) {
            NCRYPT_KEY_HANDLE key = 0;
            use.open = ::NCryptOpenKey(provider, &key, name.c_str(), 0, NCRYPT_SILENT_FLAG);
            if (use.open == ERROR_SUCCESS) ::NCryptFreeObject(key);
            ::NCryptFreeObject(provider);
        }
        const HANDLE file = ::CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
        use.read = file == INVALID_HANDLE_VALUE ? static_cast<long>(::GetLastError()) : 0;
        if (file != INVALID_HANDLE_VALUE) ::CloseHandle(file);
        // back to the thread's own token, or to the one it impersonated before
        if (::SetThreadToken(nullptr, previous) == 0) (void)::RevertToSelf();
    }
    if (low != nullptr) ::CloseHandle(low);
    if (previous != nullptr) ::CloseHandle(previous);
    return use;
}

std::string verify_user_key(const std::wstring& name, const std::string& user_sid) {
    NCRYPT_PROV_HANDLE provider = 0;
    SECURITY_STATUS status = ::NCryptOpenStorageProvider(&provider, MS_KEY_STORAGE_PROVIDER, 0);
    if (status != ERROR_SUCCESS) return "key store " + status_text(status);
    NCRYPT_KEY_HANDLE key = 0;
    status = ::NCryptOpenKey(provider, &key, name.c_str(), 0, NCRYPT_SILENT_FLAG);
    if (status != ERROR_SUCCESS) { ::NCryptFreeObject(provider); return "read back open " + status_text(status); }
    const std::wstring path = user_key_file(key, user_sid, status);
    const TlsKeyProtection stored = read_key_protection(key);
    ::NCryptFreeObject(key);
    ::NCryptFreeObject(provider);
    if (path.empty()) return "key file " + status_text(status);
    const LowIntegrityUse low = low_integrity_use(name, path);
    if (low.token != 0) return "low integrity token " + status_text(low.token);
    if (low.open == ERROR_SUCCESS) return "a low integrity process of this user opens the key";
    if (low.read != static_cast<long>(ERROR_ACCESS_DENIED)) return "a low integrity read of the key file was not denied (" + status_text(low.read) + ")";
    std::vector<std::string> labels;
    const DWORD label_read = key_file_labels(path, labels);
    if (label_read != ERROR_SUCCESS) return "key file label read " + status_text(static_cast<long>(label_read));
    if (labels != std::vector<std::string>{medium_label()}) return "key file label " + (labels.empty() ? std::string("none") : labels.front());
    const std::string differs = key_protection_differs(stored, user_sid);
    return differs.empty() ? std::string() : "read back " + differs;
}

bool protect_user_key(const std::wstring& name, const std::string& user_sid, std::string& failure) {
    failure.clear();
    if (user_sid.empty()) { failure = "access list: no user SID"; return false; }
    NCRYPT_PROV_HANDLE provider = 0;
    SECURITY_STATUS status = ::NCryptOpenStorageProvider(&provider, MS_KEY_STORAGE_PROVIDER, 0);
    if (status != ERROR_SUCCESS) { failure = "key store " + status_text(status); return false; }
    NCRYPT_KEY_HANDLE key = 0;
    status = ::NCryptOpenKey(provider, &key, name.c_str(), 0, NCRYPT_SILENT_FLAG);
    std::wstring path;
    if (status != ERROR_SUCCESS) failure = "open " + status_text(status);
    else {
        path = user_key_file(key, user_sid, status);
        if (path.empty()) failure = "key file " + status_text(status);
        ::NCryptFreeObject(key);
    }
    ::NCryptFreeObject(provider);
    if (!failure.empty()) return false;
    // owner, protected access list and label in one call on the file; an NCrypt change of the key's security would drop the label
    const DWORD protected_status = protect_key_file(path, user_sid);
    if (protected_status != ERROR_SUCCESS) { failure = "key file security " + status_text(static_cast<long>(protected_status)); return false; }
    failure = verify_user_key(name, user_sid);
    return failure.empty();
}

}  // namespace detail

struct TlsStream::Impl {
    TcpStream tcp;
    CredHandle credentials{};
    CtxtHandle context{};
    bool have_credentials = false, have_context = false, server = false, handshake_pending = false;
    std::wstring target;  // client side: host name, pin and verification, kept for later handshake messages
    std::string pin;
    bool verify = true;
    SecPkgContext_StreamSizes sizes{};
    std::vector<std::uint8_t> cipher;  // received, not yet decrypted
    std::vector<std::uint8_t> plain;   // decrypted, not yet delivered
    std::size_t plain_pos = 0;
    bool eof = false;
    int timeout_ms = 10000;                // the stream's receive timeout, 0: none; a listener's handshake waits for its deadline instead
    int handshake_timeout_ms = 0;          // server side: the whole handshake may take this long; 0: no bound
    std::int64_t handshake_deadline_ns = 0;  // set when the handshake starts, 0 outside it
    std::mutex crypto;  // one reader and one writer thread: EncryptMessage, DecryptMessage and a post-handshake exchange never overlap
    std::atomic<bool> cancelled{false};  // set by the listener that drops a pending handshake; a wait ends within 100 ms
    ~Impl() {
        if (have_context) ::DeleteSecurityContext(&context);
        if (have_credentials) ::FreeCredentialsHandle(&credentials);
    }

    // Sends the token SChannel produced, if any.
    bool flush(SecBuffer& out) {
        bool ok = true;
        if (out.cbBuffer > 0 && out.pvBuffer != nullptr) ok = tcp.send_all(std::span<const std::uint8_t>(static_cast<const std::uint8_t*>(out.pvBuffer), out.cbBuffer));
        if (out.pvBuffer != nullptr) ::FreeContextBuffer(out.pvBuffer);
        out.pvBuffer = nullptr;
        out.cbBuffer = 0;
        return ok;
    }

    // Reads more ciphertext from the socket.
    bool read_more() {
        int wait_ms = timeout_ms;
        if (handshake_deadline_ns != 0) {
            const std::int64_t left_ms = (handshake_deadline_ns - monotonic_ns()) / 1000000;
            if (left_ms <= 0) return false;
            // a listener's handshake waits for its deadline alone, so the handshake timeout is what drops a silent peer
            wait_ms = static_cast<int>(std::min<std::int64_t>(left_ms, 0x7fffffff));
        }
        // waits of at most 100 ms, so a dropped handshake ends whether or not the shutdown of its socket wakes the wait
        if (wait_ms > 0) {
            const std::int64_t end_ns = monotonic_ns() + static_cast<std::int64_t>(wait_ms) * 1000000;
            for (;;) {
                if (cancelled.load(std::memory_order_acquire)) return false;
                const std::int64_t left_ms = (end_ns - monotonic_ns()) / 1000000;
                if (left_ms <= 0) return false;
                if (tcp.wait_readable(static_cast<int>(std::min<std::int64_t>(left_ms, 100)))) break;
            }
        }
        if (cancelled.load(std::memory_order_acquire)) return false;
        std::uint8_t chunk[16384];
        const std::ptrdiff_t n = tcp.recv_some(chunk);
        if (n <= 0) return false;
        cipher.insert(cipher.end(), chunk, chunk + n);
        return true;
    }

    // Finishes a pending server handshake: the listener's handshake thread calls it before the stream is handed over.
    bool ready() {
        if (!handshake_pending) return have_context;
        handshake_pending = false;
        if (handshake_timeout_ms > 0) handshake_deadline_ns = monotonic_ns() + static_cast<std::int64_t>(handshake_timeout_ms) * 1000000;
        const bool done = handshake();
        handshake_deadline_ns = 0;
        return done;
    }

    bool handshake() {
        const ULONG client_flags = ISC_REQ_ALLOCATE_MEMORY | ISC_REQ_STREAM | ISC_REQ_CONFIDENTIALITY | ISC_REQ_SEQUENCE_DETECT | ISC_REQ_REPLAY_DETECT | ((verify && pin.empty()) ? 0 : ISC_REQ_MANUAL_CRED_VALIDATION);
        const ULONG server_flags = ASC_REQ_ALLOCATE_MEMORY | ASC_REQ_STREAM | ASC_REQ_CONFIDENTIALITY | ASC_REQ_SEQUENCE_DETECT | ASC_REQ_REPLAY_DETECT;
        for (;;) {
            // the server waits for the ClientHello, the client for the reply after its first message
            if (cipher.empty() && (server || have_context) && !read_more()) return false;
            SecBuffer in_buffers[2] = {{static_cast<ULONG>(cipher.size()), SECBUFFER_TOKEN, cipher.data()}, {0, SECBUFFER_EMPTY, nullptr}};
            SecBufferDesc in_desc = {SECBUFFER_VERSION, 2, in_buffers};
            SecBuffer out_buffer = {0, SECBUFFER_TOKEN, nullptr};
            SecBufferDesc out_desc = {SECBUFFER_VERSION, 1, &out_buffer};
            ULONG attributes = 0;
            SECURITY_STATUS status;
            if (server) status = ::AcceptSecurityContext(&credentials, have_context ? &context : nullptr, &in_desc, server_flags, 0, &context, &out_desc, &attributes, nullptr);
            else if (!have_context) status = ::InitializeSecurityContextW(&credentials, nullptr, const_cast<wchar_t*>(target.c_str()), client_flags, 0, 0, nullptr, 0, &context, &out_desc, &attributes, nullptr);
            else status = ::InitializeSecurityContextW(&credentials, &context, const_cast<wchar_t*>(target.c_str()), client_flags, 0, 0, &in_desc, 0, &context, &out_desc, &attributes, nullptr);
            if (status == SEC_E_INCOMPLETE_MESSAGE) {
                if (!read_more()) return false;
                continue;
            }
            if (status != SEC_E_OK && status != SEC_I_CONTINUE_NEEDED) { (void)flush(out_buffer); return false; }
            have_context = true;
            if (!flush(out_buffer)) return false;
            // bytes after the handshake message belong to the next record
            if (in_buffers[1].BufferType == SECBUFFER_EXTRA && in_buffers[1].cbBuffer > 0) cipher.erase(cipher.begin(), cipher.end() - static_cast<std::ptrdiff_t>(in_buffers[1].cbBuffer));
            else cipher.clear();
            if (status == SEC_E_OK) break;
        }
        if (::QueryContextAttributesW(&context, SECPKG_ATTR_STREAM_SIZES, &sizes) != SEC_E_OK) return false;
        if (!server && !pin.empty()) {
            PCCERT_CONTEXT leaf = nullptr;
            if (::QueryContextAttributesW(&context, SECPKG_ATTR_REMOTE_CERT_CONTEXT, &leaf) != SEC_E_OK || leaf == nullptr) return false;
            const bool match = core::sha256(std::span<const std::uint8_t>(leaf->pbCertEncoded, leaf->cbCertEncoded)).hex() == pin;
            ::CertFreeCertificateContext(leaf);
            return match;
        }
        return true;
    }
};

bool tls_available() noexcept { return true; }
bool tls_listener_available() noexcept { return true; }
TlsMissing tls_missing() { return {}; }
std::string tls_library() { return {}; }

// The software key store encrypts every persisted user key with DPAPI, which a network logon without credentials cannot use.
bool tls_session_stores_user_keys() noexcept {
    BYTE plain[8] = {0x6a, 0x61, 0x67, 0x65, 0x2d, 0x6b, 0x65, 0x79};
    DATA_BLOB in = {static_cast<DWORD>(sizeof plain), plain}, sealed = {0, nullptr}, opened = {0, nullptr};
    bool round_trip = false;
    if (::CryptProtectData(&in, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &sealed) != FALSE) {
        if (::CryptUnprotectData(&sealed, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &opened) != FALSE)
            round_trip = opened.cbData == sizeof plain && opened.pbData != nullptr && std::memcmp(opened.pbData, plain, sizeof plain) == 0;
    }
    if (opened.pbData != nullptr) { secure_zero(opened.pbData, opened.cbData); ::LocalFree(opened.pbData); }
    if (sealed.pbData != nullptr) { secure_zero(sealed.pbData, sealed.cbData); ::LocalFree(sealed.pbData); }
    secure_zero(plain, sizeof plain);
    return round_trip;
}

TlsStream::TlsStream() noexcept = default;
TlsStream::~TlsStream() { close(); }
TlsStream::TlsStream(TlsStream&& other) noexcept : impl_(std::move(other.impl_)) {}
TlsStream& TlsStream::operator=(TlsStream&& other) noexcept {
    if (this != &other) { close(); impl_ = std::move(other.impl_); }
    return *this;
}

bool TlsStream::open() const noexcept { return impl_ != nullptr && impl_->tcp.open() && !impl_->eof; }
void TlsStream::set_timeout(int ms) {
    if (!impl_) return;
    impl_->timeout_ms = ms;
    impl_->tcp.set_timeout(ms);
}
void TlsStream::close() noexcept {
    if (!impl_) return;
    impl_->tcp.close();
    impl_.reset();
}

bool TlsStream::connect(std::string_view host, std::uint16_t port, const TlsClientOptions& options, int timeout_ms) {
    close();
    auto impl = std::make_unique<Impl>();
    if (!impl->tcp.connect(host, port, timeout_ms)) return false;
    impl->timeout_ms = timeout_ms;
    impl->tcp.set_timeout(timeout_ms);
    const DWORD flags = SCH_CRED_NO_DEFAULT_CREDS | ((options.verify && options.pinned_sha256.empty()) ? SCH_CRED_AUTO_CRED_VALIDATION : SCH_CRED_MANUAL_CRED_VALIDATION);
    if (acquire_credentials(false, flags, nullptr, impl->credentials) != SEC_E_OK) return false;
    impl->have_credentials = true;
    impl->target = to_wide(host);
    impl->pin = options.pinned_sha256;
    impl->verify = options.verify;
    if (!impl->handshake()) return false;
    impl_ = std::move(impl);
    return true;
}

bool TlsStream::send_all(std::span<const std::uint8_t> data) {
    if (!impl_ || !impl_->ready()) return false;
    Impl& s = *impl_;
    const std::lock_guard lock(s.crypto);
    std::vector<std::uint8_t> record(s.sizes.cbHeader + s.sizes.cbMaximumMessage + s.sizes.cbTrailer);
    std::size_t sent = 0;
    while (sent < data.size()) {
        const std::size_t n = std::min<std::size_t>(data.size() - sent, s.sizes.cbMaximumMessage);
        std::memcpy(record.data() + s.sizes.cbHeader, data.data() + sent, n);
        SecBuffer buffers[4] = {{s.sizes.cbHeader, SECBUFFER_STREAM_HEADER, record.data()}, {static_cast<ULONG>(n), SECBUFFER_DATA, record.data() + s.sizes.cbHeader}, {s.sizes.cbTrailer, SECBUFFER_STREAM_TRAILER, record.data() + s.sizes.cbHeader + n}, {0, SECBUFFER_EMPTY, nullptr}};
        SecBufferDesc desc = {SECBUFFER_VERSION, 4, buffers};
        if (::EncryptMessage(&s.context, 0, &desc, 0) != SEC_E_OK) return false;
        const std::size_t total = static_cast<std::size_t>(buffers[0].cbBuffer) + buffers[1].cbBuffer + buffers[2].cbBuffer;
        if (!s.tcp.send_all(std::span<const std::uint8_t>(record.data(), total))) return false;
        sent += n;
    }
    return true;
}

std::ptrdiff_t TlsStream::recv_some(std::span<std::uint8_t> out) {
    if (!impl_ || out.empty() || !impl_->ready()) return -1;
    Impl& s = *impl_;
    for (;;) {
        if (s.plain_pos < s.plain.size()) {
            const std::size_t n = std::min<std::size_t>(out.size(), s.plain.size() - s.plain_pos);
            std::memcpy(out.data(), s.plain.data() + s.plain_pos, n);
            s.plain_pos += n;
            if (s.plain_pos == s.plain.size()) { s.plain.clear(); s.plain_pos = 0; }
            return static_cast<std::ptrdiff_t>(n);
        }
        if (s.eof) return 0;
        if (!s.cipher.empty()) {
            std::unique_lock lock(s.crypto);
            SecBuffer buffers[4] = {{static_cast<ULONG>(s.cipher.size()), SECBUFFER_DATA, s.cipher.data()}, {0, SECBUFFER_EMPTY, nullptr}, {0, SECBUFFER_EMPTY, nullptr}, {0, SECBUFFER_EMPTY, nullptr}};
            SecBufferDesc desc = {SECBUFFER_VERSION, 4, buffers};
            const SECURITY_STATUS status = ::DecryptMessage(&s.context, &desc, 0, nullptr);
            if (status == SEC_E_OK) {
                std::size_t extra = 0;
                for (const SecBuffer& b : buffers) {
                    if (b.BufferType == SECBUFFER_DATA) s.plain.assign(static_cast<const std::uint8_t*>(b.pvBuffer), static_cast<const std::uint8_t*>(b.pvBuffer) + b.cbBuffer);
                    else if (b.BufferType == SECBUFFER_EXTRA) extra = b.cbBuffer;
                }
                if (extra > 0) s.cipher.erase(s.cipher.begin(), s.cipher.end() - static_cast<std::ptrdiff_t>(extra));
                else s.cipher.clear();
                s.plain_pos = 0;
                continue;
            }
            if (status == SEC_I_RENEGOTIATE) {  // a TLS 1.3 session ticket or a renegotiation: the extra bytes are handshake input
                std::size_t extra = 0;
                for (const SecBuffer& b : buffers) if (b.BufferType == SECBUFFER_EXTRA) extra = b.cbBuffer;
                s.cipher.erase(s.cipher.begin(), s.cipher.end() - static_cast<std::ptrdiff_t>(extra));
                if (!s.handshake()) return -1;
                continue;
            }
            if (status == SEC_I_CONTEXT_EXPIRED) { s.eof = true; s.cipher.clear(); return 0; }
            if (status != SEC_E_INCOMPLETE_MESSAGE) return -1;
        }
        std::uint8_t chunk[16384];
        const std::ptrdiff_t n = s.tcp.recv_some(chunk);
        if (n == 0) { s.eof = true; return 0; }
        if (n < 0) return -1;
        s.cipher.insert(s.cipher.end(), chunk, chunk + n);
    }
}

struct TlsListener::Impl {
    // A connection whose handshake runs on a thread of its own; the listener hands it over only when it finished.
    struct Pending {
        std::unique_ptr<TlsStream::Impl> stream;
        ThreadHandle thread{};
        bool dropped = false;  // taken out of pending: its result is thrown away
        bool ended = false;    // its thread returned and may be joined
    };
    struct Start { Impl* listener; std::shared_ptr<Pending> pending; };
    TcpListener tcp;
    ListenerKey key;  // the certificate, its chain and its key container, deleted when the listener ends
    std::atomic<int> handshake_timeout_ms{10000};
    std::mutex m;
    std::condition_variable cv;
    std::deque<std::shared_ptr<Pending>> pending;          // handshakes running, the oldest first
    std::deque<std::unique_ptr<TlsStream::Impl>> ready;    // handshakes finished, not yet accepted
    std::vector<std::shared_ptr<Pending>> live;            // every started handshake thread not yet joined
    std::atomic<bool> stopping{false};
    ThreadHandle acceptor{};
    std::uint64_t dropped_since_note = 0;  // connections dropped or refused since the last warning, under m
    std::int64_t last_note_ns = 0;
    ~Impl() { stop(); key.release(); }
    // The handshake thread sees the flag within 100 ms; the shutdown of its socket may end the wait sooner. The stream stays its thread's.
    static void interrupt(Pending& p) noexcept {
        if (!p.stream) return;
        p.stream->cancelled.store(true, std::memory_order_release);
        if (p.stream->tcp.open()) (void)::shutdown(static_cast<SOCKET>(p.stream->tcp.native()), SD_BOTH);
    }
    // One warning per 10 s at most, with the count since the last one, so a flood shows without flooding the log; called under m.
    void note_dropped(const char* why) {
        ++dropped_since_note;
        const std::int64_t now = monotonic_ns();
        if (last_note_ns != 0 && now - last_note_ns < 10'000'000'000) return;
        last_note_ns = now;
        core::emit(core::Severity::Warning, "platform", std::string("TLS listener: ") + std::to_string(dropped_since_note) + " connection(s) dropped or refused (" + why + ")");
        dropped_since_note = 0;
    }
    // handshake threads that were dropped and have not ended yet; the running pending ones are the entries of pending
    [[nodiscard]] int dropped_running() const {
        int n = 0;
        for (const auto& p : live) n += (p->dropped && !p->ended) ? 1 : 0;
        return n;
    }
    static void handshake_main(void* arg) noexcept {
        std::unique_ptr<Start> start(static_cast<Start*>(arg));
        Impl& l = *start->listener;
        Pending& p = *start->pending;
        const bool ok = p.stream->ready();
        std::lock_guard<std::mutex> lock(l.m);
        const auto it = std::find(l.pending.begin(), l.pending.end(), start->pending);
        if (it != l.pending.end()) l.pending.erase(it);
        if (ok && !p.dropped && !l.stopping.load()) {
            // finished streams wait for accept up to the same cap; the oldest goes first
            if (static_cast<int>(l.ready.size()) >= kTlsMaxPendingHandshakes) {
                l.ready.pop_front();
                l.note_dropped("too many finished handshakes not yet accepted");
            }
            l.ready.push_back(std::move(p.stream));
        }
        p.ended = true;
        l.cv.notify_all();
    }
    void join_finished() {
        std::vector<std::shared_ptr<Pending>> ended;
        {
            std::lock_guard<std::mutex> lock(m);
            for (auto it = live.begin(); it != live.end();) {
                if ((*it)->ended) { ended.push_back(*it); it = live.erase(it); } else ++it;
            }
        }
        for (auto& p : ended) join_thread(p->thread);
    }
    // Takes TCP connections and starts their handshakes: at most kTlsMaxPendingHandshakes pending handshakes, a new one drops the oldest,
    // and at most as many dropped threads not yet ended, so never more than twice the cap of handshake threads at once.
    static void acceptor_main(void* arg) noexcept {
        Impl& l = *static_cast<Impl*>(arg);
        set_current_thread_name("jage.tls.accept");
        while (!l.stopping.load()) {
            l.join_finished();
            TcpStream taken;
            if (!l.tcp.accept(taken, 100)) continue;
            taken.set_timeout(10000);
            auto s = std::make_unique<TlsStream::Impl>();
            s->tcp = std::move(taken);
            s->server = true;
            s->handshake_timeout_ms = l.handshake_timeout_ms.load();
            if (acquire_credentials(true, SCH_CRED_NO_SYSTEM_MAPPER, &l.key.bundle.leaf, s->credentials) != SEC_E_OK) {
                std::lock_guard<std::mutex> lock(l.m);
                l.note_dropped("SChannel credentials could not be acquired");
                continue;
            }
            s->have_credentials = true;
            s->handshake_pending = true;
            auto entry = std::make_shared<Pending>();
            entry->stream = std::move(s);
            std::unique_lock<std::mutex> lock(l.m);
            if (static_cast<int>(l.pending.size()) >= kTlsMaxPendingHandshakes) {
                l.pending.front()->dropped = true;
                interrupt(*l.pending.front());
                l.pending.pop_front();
                l.note_dropped("too many handshakes at once, the oldest dropped");
            }
            // dropped threads end within 100 ms of their flag; only when as many of them still run as handshakes may, the accept
            // thread waits for one (two seconds at most, a loaded host) or refuses: never more than twice the cap of threads at once
            if (l.dropped_running() >= kTlsMaxPendingHandshakes) {
                (void)l.cv.wait_for(lock, std::chrono::seconds(2), [&] { return l.stopping.load() || l.dropped_running() < kTlsMaxPendingHandshakes; });
                if (l.stopping.load() || l.dropped_running() >= kTlsMaxPendingHandshakes) {
                    l.note_dropped("no dropped handshake thread ended in time");
                    continue;
                }
            }
            auto* start = new Start{&l, entry};
            if (!start_thread_with_stack(ThreadKind::Service, std::size_t{1} << 20, &Impl::handshake_main, start, entry->thread)) {
                delete start;
                l.note_dropped("a handshake thread did not start");
                continue;
            }
            l.pending.push_back(entry);
            l.live.push_back(entry);
        }
    }
    void stop() {
        if (stopping.exchange(true)) return;
        {
            std::lock_guard<std::mutex> lock(m);
            cv.notify_all();  // an accept thread waiting for a dropped thread wakes at once
        }
        if (acceptor.joinable) join_thread(acceptor);
        std::vector<std::shared_ptr<Pending>> threads;
        {
            std::lock_guard<std::mutex> lock(m);
            for (auto& p : live) {
                p->dropped = true;
                if (!p->ended) interrupt(*p);
            }
            threads.swap(live);
            pending.clear();
            ready.clear();
            if (dropped_since_note > 0) {
                core::emit(core::Severity::Warning, "platform", std::string("TLS listener: ") + std::to_string(dropped_since_note) + " connection(s) dropped or refused since the last warning");
                dropped_since_note = 0;
            }
            cv.notify_all();
        }
        for (auto& p : threads) join_thread(p->thread);
        tcp.close();
    }
};

TlsListener::TlsListener() noexcept = default;
TlsListener::~TlsListener() { close(); }
std::uint16_t TlsListener::port() const noexcept { return impl_ ? impl_->tcp.port() : 0; }
void TlsListener::close() noexcept {
    if (!impl_) return;
    impl_->stop();
    impl_.reset();
}

bool TlsListener::listen(std::string_view bind_address, std::uint16_t port, std::span<const std::uint8_t> pkcs12, std::string_view password, std::string& error) {
    close();
    // the key store is not touched in a session that cannot store a user key, and the machine's never is
    if (!tls_session_stores_user_keys()) { error = std::string(kTlsNoUserKeysRefusal); return false; }
    auto impl = std::make_unique<Impl>();
    core::emit(core::Severity::Info, "platform", "TLS listener: key store user (Microsoft Software Key Storage Provider), " + token_facts() + ", key named by the import, recorded for pid " + std::to_string(current_process_id()));
    std::string why;
    bool ready = false;
    {
        const KeyStoreLock lock;
        if (!lock.held()) { error = "the user key store's lock is held by another start"; return false; }
        const EngineRootAccess records(EngineRoot::Platform, key_record_directory());
        delete_keys_of_ended_processes();
        {
            const ListenerChain chain;
            detail::sweep_chains(chain.records);
        }
        if (!detail::import_tls_bundle(pkcs12, password, impl->key.bundle, error)) return false;
        ready = impl->key.keep(why);
        if (ready) {
            const ListenerChain chain;
            int added = 0, present = 0;
            const DWORD status = detail::add_chain(chain.records, impl->key.record_name, impl->key.bundle.store, impl->key.bundle.leaf, added, present);
            impl->key.chained = exists(join(chain.records.folder, impl->key.record_name));
            if (status != ERROR_SUCCESS)
                core::emit(core::Severity::Warning, "platform", "TLS listener: the bundle's intermediate certificates are not in the Intermediate Certification Authorities store (" + status_text(static_cast<long>(status)) + "), so SChannel sends the leaf alone");
            else if (added + present > 0)
                core::emit(core::Severity::Info, "platform", "TLS listener: " + std::to_string(added + present) + " intermediate certificate(s) of the bundle in the account's Intermediate Certification Authorities store, from where SChannel sends them with the leaf: " +
                                                                 std::to_string(added) + " put there until the last listener using them closes, " + std::to_string(present) + " there before");
        }
    }
    if (ready) {
        CredHandle probe = {};
        const SECURITY_STATUS status = acquire_credentials(true, SCH_CRED_NO_SYSTEM_MAPPER, &impl->key.bundle.leaf, probe);
        if (status == SEC_E_OK) ::FreeCredentialsHandle(&probe);
        else {
            why = "SChannel refused the key (" + status_text(status) + ")";
            impl->key.release();
            ready = false;
        }
        const std::string after = ready ? detail::verify_user_key(impl->key.bundle.key, process_user_sid()) : std::string();
        if (!after.empty()) {
            why = "the key could not be protected after SChannel took it (" + after + ")";
            impl->key.release();
            ready = false;
        }
    }
    if (!ready) {
        error = "SChannel cannot use the bundle's key from the user's key store: " + why;
        return false;
    }
    core::emit(core::Severity::Info, "platform", std::string("TLS listener: ") + std::string(detail::kTlsKeyProtection));
    if (!impl->tcp.listen(bind_address, port)) { error = "cannot listen on " + std::string(bind_address) + ":" + std::to_string(port); return false; }
    impl->handshake_timeout_ms = handshake_timeout_ms_;
    if (!start_thread_with_stack(ThreadKind::Service, std::size_t{1} << 20, &Impl::acceptor_main, impl.get(), impl->acceptor)) { error = "the TLS listener's accept thread did not start"; return false; }
    impl_ = std::move(impl);
    return true;
}

void TlsListener::set_handshake_timeout(int ms) noexcept {
    if (ms < 1) return;
    handshake_timeout_ms_ = ms;
    if (impl_) impl_->handshake_timeout_ms.store(ms);
}

bool TlsListener::accept(TlsStream& out, int timeout_ms) {
    if (!impl_) return false;
    std::unique_ptr<TlsStream::Impl> stream;
    {
        std::unique_lock<std::mutex> lock(impl_->m);
        if (!impl_->cv.wait_for(lock, std::chrono::milliseconds(timeout_ms), [&] { return !impl_->ready.empty() || impl_->stopping.load(); }) || impl_->ready.empty()) return false;
        stream = std::move(impl_->ready.front());
        impl_->ready.pop_front();
    }
    out.close();
    out.impl_ = std::move(stream);
    return true;
}

}  // namespace jage::platform
