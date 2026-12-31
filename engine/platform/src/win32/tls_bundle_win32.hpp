#pragma once
// The TLS listener's PKCS#12 bundle imported into the user's key store and its key protected (manual 28, "TLS key on Windows").

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <wincrypt.h>
#include <ncrypt.h>

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace jage::platform::detail {

// The bundle's certificates in a memory store, the certificate whose key the import persisted and that key's container name in the
// user's Microsoft Software Key Storage Provider; close deletes the key.
struct TlsBundle {
    HCERTSTORE store = nullptr;
    PCCERT_CONTEXT leaf = nullptr;
    std::wstring key;
    TlsBundle() = default;
    TlsBundle(const TlsBundle&) = delete;
    TlsBundle& operator=(const TlsBundle&) = delete;
    ~TlsBundle() { close(); }
    void close() noexcept;
};

// PFXImportCertStore with PKCS12_ALWAYS_CNG_KSP | CRYPT_USER_KEYSET while the user key folder hands new files the medium label, so the key
// file is never readable at Low integrity; keeps the first certificate with a key of the user's software key store, deletes every other key.
bool import_tls_bundle(std::span<const std::uint8_t> pkcs12, std::string_view password, TlsBundle& out, std::string& error);

// While one import runs, the key folder hands new files the inherit-only medium label S:(ML;OIIO;NRNWNX;;;ME). The folder's own label (its
// SDDL, or "none") goes to a record first; end(), or the next begin() after a crash, puts back exactly that and deletes the record.
struct KeyFolderLabel {
    HANDLE lock = nullptr;
    std::wstring folder;
    std::string record;
    std::wstring original;
    bool labelled = false;
    KeyFolderLabel() = default;
    KeyFolderLabel(const KeyFolderLabel&) = delete;
    KeyFolderLabel& operator=(const KeyFolderLabel&) = delete;
    ~KeyFolderLabel() { (void)end(); }
    bool begin(const std::wstring& folder_path, const std::string& record_path, const std::wstring& lock_name, std::string& error);
    DWORD end();  // ERROR_SUCCESS, or the refusal, and then the record stays for the next begin()
    void abandon();  // stops as a crash would: the label and the record stay, the lock is released
};

// Deletes the key `name` of the user's software key store; ERROR_SUCCESS, NTE_BAD_KEYSET when there is none, or the refusal.
SECURITY_STATUS delete_user_key(const std::wstring& name);

// Whether the user key `name` of the software key store holds the private key of `certificate`'s public key.
bool key_matches_certificate(const std::wstring& name, PCCERT_CONTEXT certificate);

// Names the user key `name` in `certificate`'s key provider info and drops a key handle cached on it; false on a refusal.
bool name_key_on_certificate(PCCERT_CONTEXT certificate, const std::wstring& name);

// The records of the intermediates listeners put into an Intermediate Certification Authorities store: one file per listener in `folder`,
// named as its key record, "store <label>" and then "<SHA-1 hex> added" or "<SHA-1 hex> present" per certificate.
struct ChainRecords {
    std::string folder;
    HCERTSTORE store = nullptr;
    std::string label;
};

// A certificate's SHA-1 thumbprint as 40 lower-case hex digits; empty when it cannot be read.
std::string certificate_thumbprint(PCCERT_CONTEXT certificate);

// Writes the record `name` first, then adds each certificate of `bundle` but `leaf` and self-signed ones that is not in the store. One that
// is there is "present", unless a live record has it as "added": then this record shares it. ERROR_SUCCESS or the first refusal.
DWORD add_chain(const ChainRecords& records, const std::string& name, HCERTSTORE bundle, PCCERT_CONTEXT leaf, int& added, int& present);

// The last close of the record `name`: removes each certificate it has as "added" that no other live record names, then the record. An
// unreadable record leaves the store as it is, stays, and gives a Warning. ERROR_SUCCESS or the first refusal, and then the record stays.
DWORD release_chain(const ChainRecords& records, const std::string& name);

// Releases, as at their last close, the records whose process has ended; an unreadable one stays with a Warning and the store is untouched.
void sweep_chains(const ChainRecords& records);

// Sets the part `part` of a key's security descriptor from SDDL through NCrypt; the software KSP drops a label set this way.
SECURITY_STATUS set_key_security(NCRYPT_KEY_HANDLE key, const std::wstring& sddl, DWORD part);

// A key's stored export policy, access list, owner and mandatory labels; each status is 0 when its part was read.
struct TlsKeyProtection {
    long export_status = 0, dacl_status = 0, owner_status = 0, label_status = 0;
    DWORD export_policy = 0xffffffffu;
    bool dacl_protected = false;
    std::vector<std::string> allowed;  // the SID of each access-allowed entry, "?" for any other kind
    std::string owner;
    std::vector<std::string> labels;  // "<level SID> <policy mask>" per mandatory label entry
};
TlsKeyProtection read_key_protection(NCRYPT_KEY_HANDLE key);

// "S-1-16-8192 7": medium integrity with no read, write or execute up, as a mandatory label entry reads.
std::string medium_label();

// Empty when `p` is the listener's protection for the user `user_sid`, else the part that differs.
std::string key_protection_differs(const TlsKeyProtection& p, const std::string& user_sid);

// The folder where the Microsoft Software KSP keeps the keys of the account `user_sid`: ProgramData's Microsoft\Crypto\SystemKeys for
// LocalSystem, else the account's roaming Microsoft\Crypto\Keys ("Key Storage and Retrieval"); empty when unknown.
std::wstring user_key_folder(const std::string& user_sid);

// The file of a key of `user_sid` in user_key_folder, from NCRYPT_UNIQUE_NAME_PROPERTY; empty with `status` set when there is none.
std::wstring user_key_file(NCRYPT_KEY_HANDLE key, const std::string& user_sid, SECURITY_STATUS& status);

// Gives a key file, in one SetNamedSecurityInfoW call, `user_sid` as owner, the protected access list of that user and LocalSystem alone
// and the label S:(ML;;NRNWNX;;;ME); ERROR_SUCCESS or the refusal.
DWORD protect_key_file(const std::wstring& path, const std::string& user_sid);

// The mandatory label entries of a key file through GetNamedSecurityInfoW; ERROR_SUCCESS or the refusal.
DWORD key_file_labels(const std::wstring& path, std::vector<std::string>& labels);

// What a Low integrity token of this user gets: the token's status (0 when made), NCryptOpenKey of the key and a read of its file.
struct LowIntegrityUse {
    long token = 0, open = -1, read = -1;
};
LowIntegrityUse low_integrity_use(const std::wstring& name, const std::wstring& path);

// Empty when the user key `name` is protected by its effect and its read-back: a Low integrity open refused, a Low integrity read of its
// file denied, the file's one label medium, and export policy, access list, owner and label as NCrypt reads them; else what failed.
std::string verify_user_key(const std::wstring& name, const std::string& user_sid);

// Gives the user key `name`'s file the owner, access list and label of protect_key_file, then verify_user_key; false with `failure` naming
// the step, its status or what the check found. Nothing may change the key's security through NCrypt afterwards: that drops the label.
bool protect_user_key(const std::wstring& name, const std::string& user_sid, std::string& failure);

// The protection a started listener's key has, for its Info line.
inline constexpr std::string_view kTlsKeyProtection =
    "key protected: access list the user and LocalSystem, owner the user, export policy 0, medium integrity label on the key file, a low integrity open refused";

}  // namespace jage::platform::detail
