// platform.net on Windows: the TLS listener's bundle import into the user's key store, and a probe of the ways a key gets there (manual 28, "TLS key on Windows").
#define SECURITY_WIN32
#include "tls_bundle_win32.hpp"

#include <sspi.h>
#include <schannel.h>
#include <sddl.h>
#include <dpapi.h>
#include <ntsecapi.h>
#include <aclapi.h>

#include <cstdint>
#include <cstdio>
#include <iterator>
#include <span>
#include <string>
#include <vector>

#include "jage/core/sha256.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/secret.hpp"
#include "jage/platform/tls.hpp"
#include "jage/test/network.hpp"
#include "jage/test/test.hpp"

namespace p = jage::platform;

namespace {

std::string hex(long status) {
    char text[16];
    std::snprintf(text, sizeof text, "0x%08lX", static_cast<unsigned long>(status));
    return text;
}

std::string sid_text(PSID sid) {
    LPSTR text = nullptr;
    if (sid == nullptr || ::ConvertSidToStringSidA(sid, &text) == 0) return "?";
    std::string out = text;
    ::LocalFree(text);
    return out;
}

std::string narrow(const std::wstring& ascii) {
    std::string out;
    for (const wchar_t c : ascii) out += static_cast<char>(c);
    return out;
}

template <class T>
const T* view_as(const std::vector<std::uint8_t>& bytes) {
    return static_cast<const T*>(static_cast<const void*>(bytes.data()));
}

std::vector<std::uint8_t> token_info(HANDLE token, TOKEN_INFORMATION_CLASS kind) {
    DWORD size = 0;
    (void)::GetTokenInformation(token, kind, nullptr, 0, &size);
    std::vector<std::uint8_t> out(size);
    if (size == 0 || ::GetTokenInformation(token, kind, out.data(), size, &size) == 0) out.clear();
    return out;
}

// The logon session's type and authentication package: a key-based ssh logon has no password from which DPAPI opens the user's master key.
std::string logon_facts(HANDLE token) {
    const std::vector<std::uint8_t> statistics = token_info(token, TokenStatistics);
    if (statistics.empty()) return "logon type ?";
    LUID session = view_as<TOKEN_STATISTICS>(statistics)->AuthenticationId;
    PSECURITY_LOGON_SESSION_DATA data = nullptr;
    const NTSTATUS status = ::LsaGetLogonSessionData(&session, &data);
    if (status != 0 || data == nullptr) return "logon type ? (" + hex(status) + ")";
    static constexpr const char* kinds[] = {"?", "?", "interactive", "network", "batch", "service", "?", "unlock", "network cleartext", "new credentials", "remote interactive", "cached interactive"};
    const ULONG type = data->LogonType;
    std::string package;
    for (std::size_t i = 0; data->AuthenticationPackage.Buffer != nullptr && i < data->AuthenticationPackage.Length / sizeof(wchar_t); ++i) package += static_cast<char>(data->AuthenticationPackage.Buffer[i]);
    ::LsaFreeReturnBuffer(data);
    return "logon type " + std::to_string(type) + " (" + (type < std::size(kinds) ? kinds[type] : "?") + "), package " + package;
}

// Whether DPAPI protects and unprotects for this user: the software key store encrypts every persisted user key with it.
std::string dpapi_facts() {
    BYTE plain[4] = {1, 2, 3, 4};
    DATA_BLOB in = {sizeof plain, plain}, sealed = {0, nullptr}, opened = {0, nullptr};
    const long sealed_status = ::CryptProtectData(&in, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &sealed) != FALSE ? 0 : static_cast<long>(::GetLastError());
    long opened_status = -1;
    if (sealed_status == 0) {
        opened_status = ::CryptUnprotectData(&sealed, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &opened) != FALSE ? 0 : static_cast<long>(::GetLastError());
        ::LocalFree(sealed.pbData);
        if (opened.pbData != nullptr) ::LocalFree(opened.pbData);
    }
    return "DPAPI user protect " + hex(sealed_status) + ", unprotect " + hex(opened_status);
}

// Whether the roaming profile holds the user key folder and the DPAPI master key folder of `user`; no path is printed.
std::string profile_facts(const std::string& user) {
    std::string appdata;
    if (!p::get_env("APPDATA", appdata) || appdata.empty()) return "APPDATA unset";
    const bool keys = p::is_directory(p::join(appdata, "Microsoft/Crypto/Keys"));
    const bool master = p::is_directory(p::join(p::join(appdata, "Microsoft/Protect"), user));
    return std::string("APPDATA set, user key folder ") + (keys ? "exists" : "missing") + ", DPAPI master key folder " + (master ? "exists" : "missing");
}

// Prints what decides whether a user key can be stored and opened: elevation, integrity level, user, default owner, the Administrators group,
// the default access list, the logon session, DPAPI and the profile's folders.
void print_token_facts() {
    HANDLE token = nullptr;
    if (!::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &token)) { std::printf("    token: not readable\n"); return; }
    TOKEN_ELEVATION elevation{};
    DWORD size = 0;
    const bool elevated = ::GetTokenInformation(token, TokenElevation, &elevation, sizeof elevation, &size) != 0 && elevation.TokenIsElevated != 0;
    const std::vector<std::uint8_t> level = token_info(token, TokenIntegrityLevel), user = token_info(token, TokenUser), owner = token_info(token, TokenOwner);
    const std::vector<std::uint8_t> groups = token_info(token, TokenGroups), dacl = token_info(token, TokenDefaultDacl);
    const std::string user_sid = user.empty() ? "?" : sid_text(view_as<TOKEN_USER>(user)->User.Sid);
    std::string administrators = "absent";
    BYTE admins[SECURITY_MAX_SID_SIZE];
    DWORD admins_size = sizeof admins;
    if (!groups.empty() && ::CreateWellKnownSid(WinBuiltinAdministratorsSid, nullptr, admins, &admins_size) != 0) {
        const auto* g = view_as<TOKEN_GROUPS>(groups);
        for (DWORD i = 0; i < g->GroupCount; ++i) {
            if (::EqualSid(g->Groups[i].Sid, admins) == 0) continue;
            const DWORD a = g->Groups[i].Attributes;
            administrators = (a & SE_GROUP_USE_FOR_DENY_ONLY) != 0 ? "deny-only" : (a & SE_GROUP_ENABLED) != 0 ? "enabled" : "present, not enabled";
        }
    }
    std::string default_dacl = "none";
    if (!dacl.empty() && view_as<TOKEN_DEFAULT_DACL>(dacl)->DefaultDacl != nullptr) {
        PACL list = view_as<TOKEN_DEFAULT_DACL>(dacl)->DefaultDacl;
        default_dacl.clear();
        for (DWORD i = 0; i < list->AceCount; ++i) {
            void* ace = nullptr;
            if (::GetAce(list, i, &ace) == 0) continue;
            const auto* allowed = static_cast<const ACCESS_ALLOWED_ACE*>(ace);
            default_dacl += std::string(default_dacl.empty() ? "" : ", ") + "type " + std::to_string(allowed->Header.AceType) + " " +
                            sid_text(const_cast<DWORD*>(&allowed->SidStart)) + " " + hex(static_cast<long>(allowed->Mask));
        }
    }
    std::printf("    token: elevated %s, integrity %s, user %s, default owner %s, administrators %s, default access list [%s]\n", elevated ? "yes" : "no",
                level.empty() ? "?" : sid_text(view_as<TOKEN_MANDATORY_LABEL>(level)->Label.Sid).c_str(), user_sid.c_str(),
                owner.empty() ? "?" : sid_text(view_as<TOKEN_OWNER>(owner)->Owner).c_str(), administrators.c_str(), default_dacl.c_str());
    std::printf("    session: %s, %s, %s\n", logon_facts(token).c_str(), dpapi_facts().c_str(), profile_facts(user_sid).c_str());
    std::printf("    user keys: %s (tls_session_stores_user_keys)\n", p::tls_session_stores_user_keys() ? "this session stores them" : "this session cannot store them");
    ::CloseHandle(token);
}

// A TLS 1.2 handshake between an SChannel client and the server credentials `server`, in memory; SEC_E_OK or the first refusal.
SECURITY_STATUS handshake_in_memory(CredHandle& server) {
    SCHANNEL_CRED cred{};
    cred.dwVersion = SCHANNEL_CRED_VERSION;
    cred.dwFlags = SCH_CRED_NO_DEFAULT_CREDS | SCH_CRED_MANUAL_CRED_VALIDATION;
    cred.grbitEnabledProtocols = SP_PROT_TLS1_2_CLIENT;
    CredHandle client{};
    SECURITY_STATUS status = ::AcquireCredentialsHandleW(nullptr, const_cast<wchar_t*>(UNISP_NAME_W), SECPKG_CRED_OUTBOUND, nullptr, &cred, nullptr, nullptr, &client, nullptr);
    if (status != SEC_E_OK) return status;
    CtxtHandle client_context{}, server_context{};
    bool have_client = false, have_server = false;
    std::vector<std::uint8_t> to_server, to_client;
    wchar_t target[] = L"localhost";
    const ULONG client_flags = ISC_REQ_ALLOCATE_MEMORY | ISC_REQ_STREAM | ISC_REQ_CONFIDENTIALITY | ISC_REQ_SEQUENCE_DETECT | ISC_REQ_REPLAY_DETECT | ISC_REQ_MANUAL_CRED_VALIDATION;
    const ULONG server_flags = ASC_REQ_ALLOCATE_MEMORY | ASC_REQ_STREAM | ASC_REQ_CONFIDENTIALITY | ASC_REQ_SEQUENCE_DETECT | ASC_REQ_REPLAY_DETECT;
    SECURITY_STATUS client_status = SEC_I_CONTINUE_NEEDED, server_status = SEC_I_CONTINUE_NEEDED;
    // one side's call: its input, its output appended to the other side's queue, the input's unread bytes kept
    auto call = [](bool is_client, CredHandle& c, CtxtHandle& ctx, bool& have, std::vector<std::uint8_t>& in, std::vector<std::uint8_t>& out, wchar_t* name, ULONG flags) {
        SecBuffer in_buffers[2] = {{static_cast<ULONG>(in.size()), SECBUFFER_TOKEN, in.data()}, {0, SECBUFFER_EMPTY, nullptr}};
        SecBufferDesc in_desc = {SECBUFFER_VERSION, 2, in_buffers};
        SecBuffer out_buffer = {0, SECBUFFER_TOKEN, nullptr};
        SecBufferDesc out_desc = {SECBUFFER_VERSION, 1, &out_buffer};
        ULONG attributes = 0;
        const SECURITY_STATUS s = is_client ? ::InitializeSecurityContextW(&c, have ? &ctx : nullptr, name, flags, 0, 0, have ? &in_desc : nullptr, 0, &ctx, &out_desc, &attributes, nullptr)
                                            : ::AcceptSecurityContext(&c, have ? &ctx : nullptr, &in_desc, flags, 0, &ctx, &out_desc, &attributes, nullptr);
        if (s == SEC_E_OK || s == SEC_I_CONTINUE_NEEDED) have = true;
        if (out_buffer.pvBuffer != nullptr) {
            const auto* bytes = static_cast<const std::uint8_t*>(out_buffer.pvBuffer);
            out.insert(out.end(), bytes, bytes + out_buffer.cbBuffer);
            ::FreeContextBuffer(out_buffer.pvBuffer);
        }
        if (in_buffers[1].BufferType == SECBUFFER_EXTRA && in_buffers[1].cbBuffer > 0) in.erase(in.begin(), in.end() - static_cast<std::ptrdiff_t>(in_buffers[1].cbBuffer));
        else in.clear();
        return s;
    };
    client_status = call(true, client, client_context, have_client, to_client, to_server, target, client_flags);
    for (int round = 0; round < 16; ++round) {
        const bool server_turn = server_status == SEC_I_CONTINUE_NEEDED && !to_server.empty();
        if (server_turn) server_status = call(false, server, server_context, have_server, to_server, to_client, nullptr, server_flags);
        if (server_status != SEC_E_OK && server_status != SEC_I_CONTINUE_NEEDED) break;
        const bool client_turn = client_status == SEC_I_CONTINUE_NEEDED && !to_client.empty();
        if (client_turn) client_status = call(true, client, client_context, have_client, to_client, to_server, target, client_flags);
        if (client_status != SEC_E_OK && client_status != SEC_I_CONTINUE_NEEDED) break;
        if (!server_turn && !client_turn) break;
    }
    if (have_client) ::DeleteSecurityContext(&client_context);
    if (have_server) ::DeleteSecurityContext(&server_context);
    ::FreeCredentialsHandle(&client);
    if (server_status != SEC_E_OK && server_status != SEC_I_CONTINUE_NEEDED) return server_status;
    if (client_status != SEC_E_OK && client_status != SEC_I_CONTINUE_NEEDED) return client_status;
    return (server_status == SEC_E_OK && client_status == SEC_E_OK) ? SEC_E_OK : SEC_E_INCOMPLETE_MESSAGE;
}

// SChannel's whole path for a key named on a copy of `leaf`: server credentials, then a handshake that signs with the key.
void schannel_uses(PCCERT_CONTEXT leaf, const std::wstring& key_name, long& credentials, long& handshake) {
    credentials = handshake = -1;
    HCERTSTORE store = ::CertOpenStore(CERT_STORE_PROV_MEMORY, 0, 0, CERT_STORE_CREATE_NEW_FLAG, nullptr);
    PCCERT_CONTEXT copy = nullptr;
    if (store == nullptr || ::CertAddEncodedCertificateToStore(store, leaf->dwCertEncodingType, leaf->pbCertEncoded, leaf->cbCertEncoded, CERT_STORE_ADD_ALWAYS, &copy) == FALSE) {
        credentials = static_cast<long>(::GetLastError());
        if (store != nullptr) ::CertCloseStore(store, 0);
        return;
    }
    std::wstring name = key_name, provider = MS_KEY_STORAGE_PROVIDER;
    CRYPT_KEY_PROV_INFO info = {name.data(), provider.data(), 0, 0, 0, nullptr, 0};
    if (::CertSetCertificateContextProperty(copy, CERT_KEY_PROV_INFO_PROP_ID, 0, &info) == FALSE) credentials = static_cast<long>(::GetLastError());
    else {
        SCHANNEL_CRED cred{};
        cred.dwVersion = SCHANNEL_CRED_VERSION;
        cred.dwFlags = SCH_CRED_NO_SYSTEM_MAPPER | SCH_USE_STRONG_CRYPTO;
        cred.cCreds = 1;
        cred.paCred = &copy;
        cred.grbitEnabledProtocols = SP_PROT_TLS1_2_SERVER;
        CredHandle server{};
        credentials = ::AcquireCredentialsHandleW(nullptr, const_cast<wchar_t*>(UNISP_NAME_W), SECPKG_CRED_INBOUND, nullptr, &cred, nullptr, nullptr, &server, nullptr);
        if (credentials == SEC_E_OK) {
            handshake = handshake_in_memory(server);
            ::FreeCredentialsHandle(&server);
        }
    }
    ::CertFreeCertificateContext(copy);
    ::CertCloseStore(store, 0);
}

// The bundle read without persisting its key: the certificate with a CNG key and that key's handle, owned by the certificate unless free_key.
struct MemoryBundle {
    HCERTSTORE store = nullptr;
    PCCERT_CONTEXT leaf = nullptr;
    NCRYPT_KEY_HANDLE key = 0;
    bool free_key = false;
    MemoryBundle() = default;
    MemoryBundle(const MemoryBundle&) = delete;
    MemoryBundle& operator=(const MemoryBundle&) = delete;
    ~MemoryBundle() {
        if (free_key && key != 0) ::NCryptFreeObject(key);
        if (leaf != nullptr) ::CertFreeCertificateContext(leaf);
        if (store != nullptr) ::CertCloseStore(store, 0);
    }
};

bool read_in_memory(std::span<const std::uint8_t> pkcs12, MemoryBundle& out, std::string& error) {
    CRYPT_DATA_BLOB blob = {static_cast<DWORD>(pkcs12.size()), const_cast<BYTE*>(pkcs12.data())};
    out.store = ::PFXImportCertStore(&blob, L"jage-test", PKCS12_ALWAYS_CNG_KSP | PKCS12_NO_PERSIST_KEY | CRYPT_EXPORTABLE | CRYPT_USER_KEYSET);
    if (out.store == nullptr) { error = "import " + hex(static_cast<long>(::GetLastError())); return false; }
    for (PCCERT_CONTEXT c = ::CertEnumCertificatesInStore(out.store, nullptr); c != nullptr; c = ::CertEnumCertificatesInStore(out.store, c)) {
        NCRYPT_KEY_HANDLE key = 0;
        bool free_key = false;
        DWORD size = sizeof key;
        if (::CertGetCertificateContextProperty(c, CERT_NCRYPT_KEY_HANDLE_PROP_ID, &key, &size) == FALSE) {
            key = 0;
            CERT_KEY_CONTEXT context{};
            size = sizeof context;
            if (::CertGetCertificateContextProperty(c, CERT_KEY_CONTEXT_PROP_ID, &context, &size) != FALSE && context.hCryptProv != 0 &&
                ::NCryptIsKeyHandle(static_cast<NCRYPT_KEY_HANDLE>(context.hCryptProv)) != FALSE)
                key = static_cast<NCRYPT_KEY_HANDLE>(context.hCryptProv);
        }
        if (key == 0) {
            HCRYPTPROV_OR_NCRYPT_KEY_HANDLE acquired = 0;
            DWORD spec = 0;
            BOOL caller_frees = FALSE;
            if (::CryptAcquireCertificatePrivateKey(c, CRYPT_ACQUIRE_ONLY_NCRYPT_KEY_FLAG | CRYPT_ACQUIRE_SILENT_FLAG, nullptr, &acquired, &spec, &caller_frees) != FALSE) {
                if (spec == CERT_NCRYPT_KEY_SPEC) { key = static_cast<NCRYPT_KEY_HANDLE>(acquired); free_key = caller_frees != FALSE; }
                else if (caller_frees != FALSE) ::CryptReleaseContext(static_cast<HCRYPTPROV>(acquired), 0);
            }
        }
        if (key == 0) continue;
        out.leaf = ::CertDuplicateCertificateContext(c);
        ::CertFreeCertificateContext(c);
        out.key = key;
        out.free_key = free_key;
        return true;
    }
    error = "no certificate with a CNG key handle";
    return false;
}

// The key as PKCS#8 encrypted under `secret` with pbeWithSHA1And3-KeyTripleDES-CBC; ERROR_SUCCESS or the refusal.
SECURITY_STATUS export_encrypted(NCRYPT_KEY_HANDLE key, wchar_t (&secret)[33], std::vector<std::uint8_t>& out) {
    struct { int iterations; ULONG salt_size; std::uint8_t salt[8]; } pbe = {2048, 8, {1, 2, 3, 4, 5, 6, 7, 8}};
    char oid[] = "1.2.840.113549.1.12.1.3";
    NCryptBuffer params[3] = {{static_cast<ULONG>(sizeof secret), NCRYPTBUFFER_PKCS_SECRET, secret},
                              {static_cast<ULONG>(sizeof oid), NCRYPTBUFFER_PKCS_ALG_OID, oid},
                              {static_cast<ULONG>(sizeof pbe), NCRYPTBUFFER_PKCS_ALG_PARAM, &pbe}};
    NCryptBufferDesc desc = {NCRYPTBUFFER_VERSION, 3, params};
    DWORD size = 0;
    SECURITY_STATUS status = ::NCryptExportKey(key, 0, NCRYPT_PKCS8_PRIVATE_KEY_BLOB, &desc, nullptr, 0, &size, NCRYPT_SILENT_FLAG);
    if (status != ERROR_SUCCESS) return status;
    out.assign(size, 0);
    status = ::NCryptExportKey(key, 0, NCRYPT_PKCS8_PRIVATE_KEY_BLOB, &desc, out.data(), size, &size, NCRYPT_SILENT_FLAG);
    if (status == ERROR_SUCCESS) out.resize(size);
    return status;
}

// A key blob of `type` without parameters; ERROR_SUCCESS or the refusal.
SECURITY_STATUS export_plain(NCRYPT_KEY_HANDLE key, LPCWSTR type, std::vector<std::uint8_t>& out) {
    DWORD size = 0;
    SECURITY_STATUS status = ::NCryptExportKey(key, 0, type, nullptr, nullptr, 0, &size, NCRYPT_SILENT_FLAG);
    if (status != ERROR_SUCCESS) return status;
    out.assign(size, 0);
    status = ::NCryptExportKey(key, 0, type, nullptr, out.data(), size, &size, NCRYPT_SILENT_FLAG);
    if (status == ERROR_SUCCESS) out.resize(size);
    return status;
}

// The fixture key in every form a variant imports, each with the status that made it.
struct KeyForms {
    wchar_t secret[33] = L"0123456789abcdef0123456789abcdef";
    std::vector<std::uint8_t> encrypted, plain, rsa_full;
    std::string made;
    ~KeyForms() {
        p::wipe(encrypted);
        p::wipe(plain);
        p::wipe(rsa_full);
    }
};

// Encrypted PKCS#8 from the in-memory key; plaintext PKCS#8 and the RSA full private blob from a key of this process alone, imported from it
// with an export policy that allows plaintext export.
void make_forms(NCRYPT_KEY_HANDLE source, KeyForms& forms) {
    SECURITY_STATUS status = export_encrypted(source, forms.secret, forms.encrypted);
    forms.made = "encrypted export " + hex(status);
    NCRYPT_PROV_HANDLE provider = 0;
    if (status != ERROR_SUCCESS || ::NCryptOpenStorageProvider(&provider, MS_KEY_STORAGE_PROVIDER, 0) != ERROR_SUCCESS) return;
    NCryptBuffer params[1] = {{static_cast<ULONG>(sizeof forms.secret), NCRYPTBUFFER_PKCS_SECRET, forms.secret}};
    NCryptBufferDesc desc = {NCRYPTBUFFER_VERSION, 1, params};
    NCRYPT_KEY_HANDLE ephemeral = 0;
    status = ::NCryptImportKey(provider, 0, NCRYPT_PKCS8_PRIVATE_KEY_BLOB, &desc, &ephemeral, forms.encrypted.data(), static_cast<DWORD>(forms.encrypted.size()), NCRYPT_DO_NOT_FINALIZE_FLAG | NCRYPT_SILENT_FLAG);
    forms.made += ", ephemeral import " + hex(status);
    if (status == ERROR_SUCCESS) {
        DWORD policy = NCRYPT_ALLOW_EXPORT_FLAG | NCRYPT_ALLOW_PLAINTEXT_EXPORT_FLAG;
        status = ::NCryptSetProperty(ephemeral, NCRYPT_EXPORT_POLICY_PROPERTY, reinterpret_cast<PBYTE>(&policy), sizeof policy, NCRYPT_SILENT_FLAG);
        forms.made += ", ephemeral export policy " + hex(status);
    }
    if (status == ERROR_SUCCESS) {
        status = ::NCryptFinalizeKey(ephemeral, NCRYPT_SILENT_FLAG);
        forms.made += ", ephemeral finalize " + hex(status);
    }
    if (status == ERROR_SUCCESS) forms.made += ", plaintext export " + hex(export_plain(ephemeral, NCRYPT_PKCS8_PRIVATE_KEY_BLOB, forms.plain));
    if (status == ERROR_SUCCESS) forms.made += ", RSA full private export " + hex(export_plain(ephemeral, BCRYPT_RSAFULLPRIVATE_BLOB, forms.rsa_full));
    if (ephemeral != 0) ::NCryptFreeObject(ephemeral);
    ::NCryptFreeObject(provider);
}

// One variant: stores the key under `name` and says how in `calls`; true when a persisted, finalized key should be there.
using StoreKey = bool (*)(NCRYPT_PROV_HANDLE provider, const std::wstring& name, KeyForms& forms, std::string& calls);

// Frees a variant's handle: a key that never finalized is deleted through it, so nothing of it stays.
void drop(NCRYPT_KEY_HANDLE key, bool finalized) {
    if (key == 0) return;
    if (!finalized && ::NCryptDeleteKey(key, NCRYPT_SILENT_FLAG) == ERROR_SUCCESS) return;
    ::NCryptFreeObject(key);
}

// NCryptImportKey of `blob` as `type` with the name in NCRYPTBUFFER_PKCS_KEY_NAME and the secret when given, then NCryptFinalizeKey unless the import finalizes.
bool import_named(NCRYPT_PROV_HANDLE provider, const std::wstring& name, LPCWSTR type, std::vector<std::uint8_t>& blob, wchar_t* secret, ULONG secret_size, bool finalize_apart, std::string& calls) {
    if (blob.empty()) { calls = "no blob of this form"; return false; }
    NCryptBuffer params[2] = {{static_cast<ULONG>((name.size() + 1) * sizeof(wchar_t)), NCRYPTBUFFER_PKCS_KEY_NAME, const_cast<wchar_t*>(name.c_str())},
                              {secret_size, NCRYPTBUFFER_PKCS_SECRET, secret}};
    NCryptBufferDesc desc = {NCRYPTBUFFER_VERSION, secret != nullptr ? 2UL : 1UL, params};
    NCRYPT_KEY_HANDLE key = 0;
    SECURITY_STATUS status = ::NCryptImportKey(provider, 0, type, &desc, &key, blob.data(), static_cast<DWORD>(blob.size()), static_cast<DWORD>((finalize_apart ? NCRYPT_DO_NOT_FINALIZE_FLAG : 0) | NCRYPT_SILENT_FLAG));
    calls = "import " + hex(status);
    if (status == ERROR_SUCCESS && finalize_apart) {
        status = ::NCryptFinalizeKey(key, NCRYPT_SILENT_FLAG);
        calls += ", finalize " + hex(status);
    }
    drop(key, status == ERROR_SUCCESS);
    return status == ERROR_SUCCESS;
}

bool encrypted_then_finalize(NCRYPT_PROV_HANDLE provider, const std::wstring& name, KeyForms& forms, std::string& calls) {
    return import_named(provider, name, NCRYPT_PKCS8_PRIVATE_KEY_BLOB, forms.encrypted, forms.secret, static_cast<ULONG>(sizeof forms.secret), true, calls);
}
bool encrypted_finalized_by_import(NCRYPT_PROV_HANDLE provider, const std::wstring& name, KeyForms& forms, std::string& calls) {
    return import_named(provider, name, NCRYPT_PKCS8_PRIVATE_KEY_BLOB, forms.encrypted, forms.secret, static_cast<ULONG>(sizeof forms.secret), false, calls);
}
bool plain_then_finalize(NCRYPT_PROV_HANDLE provider, const std::wstring& name, KeyForms& forms, std::string& calls) {
    return import_named(provider, name, NCRYPT_PKCS8_PRIVATE_KEY_BLOB, forms.plain, nullptr, 0, true, calls);
}
bool plain_finalized_by_import(NCRYPT_PROV_HANDLE provider, const std::wstring& name, KeyForms& forms, std::string& calls) {
    return import_named(provider, name, NCRYPT_PKCS8_PRIVATE_KEY_BLOB, forms.plain, nullptr, 0, false, calls);
}
bool rsa_blob_finalized_by_import(NCRYPT_PROV_HANDLE provider, const std::wstring& name, KeyForms& forms, std::string& calls) {
    return import_named(provider, name, BCRYPT_RSAFULLPRIVATE_BLOB, forms.rsa_full, nullptr, 0, false, calls);
}

// NCryptCreatePersistedKey, the RSA full private blob set as the property of its name, then NCryptFinalizeKey (NCryptImportKey remarks).
bool rsa_blob_on_created_key(NCRYPT_PROV_HANDLE provider, const std::wstring& name, KeyForms& forms, std::string& calls) {
    if (forms.rsa_full.empty()) { calls = "no blob of this form"; return false; }
    NCRYPT_KEY_HANDLE key = 0;
    SECURITY_STATUS status = ::NCryptCreatePersistedKey(provider, &key, BCRYPT_RSA_ALGORITHM, name.c_str(), 0, 0);
    calls = "create " + hex(status);
    if (status == ERROR_SUCCESS) {
        status = ::NCryptSetProperty(key, BCRYPT_RSAFULLPRIVATE_BLOB, forms.rsa_full.data(), static_cast<DWORD>(forms.rsa_full.size()), NCRYPT_SILENT_FLAG);
        calls += ", key blob " + hex(status);
    }
    if (status == ERROR_SUCCESS) {
        status = ::NCryptFinalizeKey(key, NCRYPT_SILENT_FLAG);
        calls += ", finalize " + hex(status);
    }
    drop(key, status == ERROR_SUCCESS);
    return status == ERROR_SUCCESS;
}

// A new RSA 2048 key, nothing imported: whether this session can persist any user key at all.
bool new_key(NCRYPT_PROV_HANDLE provider, const std::wstring& name, KeyForms&, std::string& calls) {
    NCRYPT_KEY_HANDLE key = 0;
    SECURITY_STATUS status = ::NCryptCreatePersistedKey(provider, &key, BCRYPT_RSA_ALGORITHM, name.c_str(), 0, 0);
    calls = "create " + hex(status);
    if (status == ERROR_SUCCESS) {
        status = ::NCryptFinalizeKey(key, NCRYPT_SILENT_FLAG);
        calls += ", finalize " + hex(status);
    }
    drop(key, status == ERROR_SUCCESS);
    return status == ERROR_SUCCESS;
}

void print_protection(const char* when, const p::detail::TlsKeyProtection& facts) {
    std::string allowed;
    for (const std::string& sid : facts.allowed) allowed += (allowed.empty() ? "" : " ") + sid;
    std::string labels;
    for (const std::string& label : facts.labels) labels += (labels.empty() ? "" : ", ") + label;
    std::printf("      %s: export policy %s %lu, access list %s %s [%s], owner %s %s\n", when, hex(facts.export_status).c_str(), static_cast<unsigned long>(facts.export_policy),
                hex(facts.dacl_status).c_str(), facts.dacl_protected ? "protected" : "not protected", allowed.c_str(), hex(facts.owner_status).c_str(), facts.owner.c_str());
    std::printf("      key label: %s (read %s)\n", labels.empty() ? "none" : labels.c_str(), hex(facts.label_status).c_str());
}

// A stored key's protection as found, the listener's protection given to it and read back, SChannel's use of it with `leaf` (none: not
// tried), then its delete; returns whether it ended protected and used by SChannel.
bool judge_key(const std::wstring& name, PCCERT_CONTEXT leaf, const std::string& user) {
    NCRYPT_PROV_HANDLE provider = 0;
    if (::NCryptOpenStorageProvider(&provider, MS_KEY_STORAGE_PROVIDER, 0) != ERROR_SUCCESS) { std::printf("      the software key store did not open\n"); return false; }
    NCRYPT_KEY_HANDLE key = 0;
    const SECURITY_STATUS opened = ::NCryptOpenKey(provider, &key, name.c_str(), 0, NCRYPT_SILENT_FLAG);
    std::printf("      open by name: %s\n", hex(opened).c_str());
    bool good = false;
    if (opened == ERROR_SUCCESS) {
        print_protection("as stored", p::detail::read_key_protection(key));
        ::NCryptFreeObject(key);
        std::string failure;
        const bool protect = p::detail::protect_user_key(name, user, failure);
        std::printf("      protect as the listener does: %s\n", protect ? "protected" : failure.c_str());
        if (::NCryptOpenKey(provider, &key, name.c_str(), 0, NCRYPT_SILENT_FLAG) == ERROR_SUCCESS) {
            print_protection("after", p::detail::read_key_protection(key));
            ::NCryptFreeObject(key);
        }
        long credentials = -1, handshake = -1;
        if (leaf != nullptr) schannel_uses(leaf, name, credentials, handshake);
        if (leaf != nullptr) std::printf("      SChannel: credentials %s, handshake %s\n", hex(credentials).c_str(), hex(handshake).c_str());
        good = leaf != nullptr && protect && credentials == SEC_E_OK && handshake == SEC_E_OK;
        std::printf("      result: %s\n", good ? "protected and used by SChannel" : leaf == nullptr ? (protect ? "stored and protected" : "stored, not protected") : "no");
    }
    ::NCryptFreeObject(provider);
    return good;
}

// Deletes the user key `name` and says whether it is gone.
bool delete_and_check(const std::wstring& name) {
    const SECURITY_STATUS deleted = p::detail::delete_user_key(name);
    const SECURITY_STATUS again = p::detail::delete_user_key(name);
    const bool gone = again == NTE_BAD_KEYSET || again == NTE_NOT_FOUND;
    if (!gone) std::printf("      the key was still there after its delete (delete %s, then %s)\n", hex(deleted).c_str(), hex(again).c_str());
    return gone;
}

// The bundle imported with PKCS12_NO_PERSIST_KEY | PKCS12_ALWAYS_CNG_KSP and its certificate context given to SChannel as it is: a fact
// of the probe, never the listener's path.
void ephemeral_to_schannel(std::span<const std::uint8_t> pkcs12) {
    CRYPT_DATA_BLOB blob = {static_cast<DWORD>(pkcs12.size()), const_cast<BYTE*>(pkcs12.data())};
    HCERTSTORE store = ::PFXImportCertStore(&blob, L"jage-test", PKCS12_NO_PERSIST_KEY | PKCS12_ALWAYS_CNG_KSP);
    const long imported = store == nullptr ? static_cast<long>(::GetLastError()) : 0;
    PCCERT_CONTEXT leaf = nullptr;
    const char* key = "none";
    static constexpr struct { DWORD id; const char* name; } kKeyProperties[] = {
        {CERT_NCRYPT_KEY_HANDLE_PROP_ID, "key handle"}, {CERT_KEY_CONTEXT_PROP_ID, "key context"}, {CERT_KEY_PROV_INFO_PROP_ID, "key provider info"}};
    PCCERT_CONTEXT c = nullptr;
    while (store != nullptr && leaf == nullptr && (c = ::CertEnumCertificatesInStore(store, c)) != nullptr) {
        for (const auto& property : kKeyProperties) {
            DWORD size = 0;
            if (::CertGetCertificateContextProperty(c, property.id, nullptr, &size) == FALSE) continue;
            leaf = ::CertDuplicateCertificateContext(c);
            key = property.name;
            break;
        }
    }
    if (c != nullptr) ::CertFreeCertificateContext(c);
    long credentials = -1, handshake = -1;
    if (leaf != nullptr) {
        SCHANNEL_CRED cred{};
        cred.dwVersion = SCHANNEL_CRED_VERSION;
        cred.dwFlags = SCH_CRED_NO_SYSTEM_MAPPER | SCH_USE_STRONG_CRYPTO;
        cred.cCreds = 1;
        cred.paCred = &leaf;
        cred.grbitEnabledProtocols = SP_PROT_TLS1_2_SERVER;
        CredHandle server{};
        credentials = ::AcquireCredentialsHandleW(nullptr, const_cast<wchar_t*>(UNISP_NAME_W), SECPKG_CRED_INBOUND, nullptr, &cred, nullptr, nullptr, &server, nullptr);
        if (credentials == SEC_E_OK) {
            handshake = handshake_in_memory(server);
            ::FreeCredentialsHandle(&server);
        }
        ::CertFreeCertificateContext(leaf);
    }
    if (store != nullptr) ::CertCloseStore(store, 0);
    std::printf("      calls: import %s, certificate with %s, AcquireCredentialsHandle %s, handshake %s\n", hex(imported).c_str(), key, hex(credentials).c_str(), hex(handshake).c_str());
}

struct Variant {
    const char* what;
    StoreKey store;
    bool same_key;  // the fixture's key, so SChannel can use it with the fixture's certificate
};

constexpr Variant kVariants[] = {
    {"a new RSA 2048 key created and finalized, nothing imported", &new_key, false},
    {"encrypted PKCS#8, name in NCRYPTBUFFER_PKCS_KEY_NAME, not finalized, then NCryptFinalizeKey (r5)", &encrypted_then_finalize, true},
    {"encrypted PKCS#8, name in NCRYPTBUFFER_PKCS_KEY_NAME, finalized by the import", &encrypted_finalized_by_import, true},
    {"plaintext PKCS#8, name in NCRYPTBUFFER_PKCS_KEY_NAME, not finalized, then NCryptFinalizeKey", &plain_then_finalize, true},
    {"plaintext PKCS#8, name in NCRYPTBUFFER_PKCS_KEY_NAME, finalized by the import", &plain_finalized_by_import, true},
    {"NCryptCreatePersistedKey, the RSA full private blob as its property, then NCryptFinalizeKey", &rsa_blob_on_created_key, true},
    {"RSA full private blob, name in NCRYPTBUFFER_PKCS_KEY_NAME, finalized by the import", &rsa_blob_finalized_by_import, true},
};

}  // namespace

// The listener's import on both fixture bundles: the pinned leaf with one key of the user's software key store, found by its name, gone after close.
JAGE_TEST(net, a_windows_tls_bundle_import_keeps_the_pinned_leaf_and_one_user_key_that_close_deletes) {
    std::vector<std::uint8_t> fixture;
    JAGE_CHECK(p::read_file(p::join(JAGE_TLS_FIXTURES, "localhost.p12"), fixture));
    if (!jage::test::tls_keys_storable(fixture)) return;
    static constexpr const char* kBundles[][2] = {{"localhost.p12", "localhost.sha256"}, {"chain.p12", "chain-leaf.sha256"}};
    for (const auto& files : kBundles) {
        std::printf("    %s\n", files[0]);
        std::vector<std::uint8_t> bundle;
        std::string pin;
        const bool loaded = p::read_file(p::join(JAGE_TLS_FIXTURES, files[0]), bundle) && p::read_text(p::join(JAGE_TLS_FIXTURES, files[1]), pin) && pin.size() >= 64;
        JAGE_CHECK(loaded);
        if (!loaded) continue;
        p::detail::TlsBundle imported;
        std::string error;
        const bool ok = p::detail::import_tls_bundle(bundle, "jage-test", imported, error);
        if (!ok) std::printf("    not imported: %s\n", error.c_str());
        JAGE_CHECK(ok);
        if (!ok) continue;
        JAGE_CHECK(imported.leaf != nullptr && !imported.key.empty());
        JAGE_CHECK(jage::core::sha256(std::span<const std::uint8_t>(imported.leaf->pbCertEncoded, imported.leaf->cbCertEncoded)).hex() == pin.substr(0, 64));
        const std::wstring name = imported.key;
        NCRYPT_PROV_HANDLE provider = 0;
        NCRYPT_KEY_HANDLE key = 0;
        const bool found = ::NCryptOpenStorageProvider(&provider, MS_KEY_STORAGE_PROVIDER, 0) == ERROR_SUCCESS && ::NCryptOpenKey(provider, &key, name.c_str(), 0, NCRYPT_SILENT_FLAG) == ERROR_SUCCESS;
        JAGE_CHECK(found);
        if (key != 0) ::NCryptFreeObject(key);
        if (provider != 0) ::NCryptFreeObject(provider);
        imported.close();
        const SECURITY_STATUS after = p::detail::delete_user_key(name);
        JAGE_CHECK(after == NTE_BAD_KEYSET || after == NTE_NOT_FOUND);
    }
}

// Prints the session's facts and, per way of storing the fixture key in the user's store, each call, the key by name, its protection and
// SChannel's use of it, deleting each key; passes when one way gives a protected key SChannel uses (manual 28, "TLS key on Windows").
JAGE_TEST(net, a_windows_software_ksp_stores_the_bundle_key_in_these_ways) {
    print_token_facts();
    const std::string user = p::process_user_sid();
    std::printf("    user SID %s\n", user.c_str());
    std::vector<std::uint8_t> bundle;
    JAGE_CHECK(!user.empty() && p::read_file(p::join(JAGE_TLS_FIXTURES, "localhost.p12"), bundle));
    if (user.empty() || bundle.empty()) return;
    int good = 0;
    std::string which;
    const std::wstring prefix = L"jage-tls-" + std::to_wstring(p::current_process_id()) + L"-probe";
    // the listener's own path: the import persists and finalizes the key under a name of its choosing
    {
        std::printf("    variant 1: PFXImportCertStore with PKCS12_ALWAYS_CNG_KSP | CRYPT_USER_KEYSET, persisted by the import (the listener's path)\n");
        p::detail::TlsBundle imported;
        std::string error;
        const bool ok = p::detail::import_tls_bundle(bundle, "jage-test", imported, error);
        std::printf("      calls: import %s\n", ok ? "0x00000000" : error.c_str());
        if (ok) {
            const std::wstring name = imported.key;
            std::printf("      key name: %s\n", narrow(name).c_str());
            if (judge_key(name, imported.leaf, user)) { ++good; which = "1"; }
            imported.close();
            JAGE_CHECK(delete_and_check(name));
        }
    }
    MemoryBundle memory;
    std::string error;
    const bool found = read_in_memory(bundle, memory, error);
    if (!found) std::printf("    the bundle did not read in memory: %s\n", error.c_str());
    JAGE_CHECK(found);
    KeyForms forms;
    if (found) make_forms(memory.key, forms);
    std::printf("    key forms: %s\n", forms.made.c_str());
    NCRYPT_PROV_HANDLE provider = 0;
    const bool opened = found && ::NCryptOpenStorageProvider(&provider, MS_KEY_STORAGE_PROVIDER, 0) == ERROR_SUCCESS;
    for (int i = 0; opened && i < static_cast<int>(std::size(kVariants)); ++i) {
        const Variant& v = kVariants[static_cast<std::size_t>(i)];
        const int number = i + 2;
        std::printf("    variant %d: %s\n", number, v.what);
        const std::wstring name = prefix + std::to_wstring(number);
        (void)p::detail::delete_user_key(name);
        std::string calls;
        const bool stored = v.store(provider, name, forms, calls);
        std::printf("      calls: %s\n", calls.c_str());
        if (stored && judge_key(name, v.same_key ? memory.leaf : nullptr, user)) {
            ++good;
            which += (which.empty() ? "" : ", ") + std::to_string(number);
        }
        JAGE_CHECK(delete_and_check(name));
    }
    if (provider != 0) ::NCryptFreeObject(provider);
    std::printf("    variant %d: PFXImportCertStore with PKCS12_NO_PERSIST_KEY | PKCS12_ALWAYS_CNG_KSP, its certificate context straight to SChannel (ephemeral, a probe fact only)\n",
                static_cast<int>(std::size(kVariants)) + 2);
    ephemeral_to_schannel(bundle);
    std::printf("    variants that give a protected key SChannel uses: %s\n", which.empty() ? "none" : which.c_str());
    if (!p::tls_session_stores_user_keys()) {
        std::printf("    no store possible in this session\n");
        return;
    }
    JAGE_CHECK(good > 0);
}

namespace {

// The listener's import of the fixture bundle into `out`, its key's file in `path`; false, printing why, when either is missing.
bool import_fixture(p::detail::TlsBundle& out, std::wstring& path) {
    std::vector<std::uint8_t> bundle;
    std::string error;
    if (!p::read_file(p::join(JAGE_TLS_FIXTURES, "localhost.p12"), bundle) || !p::detail::import_tls_bundle(bundle, "jage-test", out, error)) {
        std::printf("    not imported: %s\n", error.c_str());
        return false;
    }
    NCRYPT_PROV_HANDLE provider = 0;
    NCRYPT_KEY_HANDLE key = 0;
    SECURITY_STATUS status = ::NCryptOpenStorageProvider(&provider, MS_KEY_STORAGE_PROVIDER, 0);
    if (status == ERROR_SUCCESS) status = ::NCryptOpenKey(provider, &key, out.key.c_str(), 0, NCRYPT_SILENT_FLAG);
    if (status == ERROR_SUCCESS) path = p::detail::user_key_file(key, p::process_user_sid(), status);
    if (key != 0) ::NCryptFreeObject(key);
    if (provider != 0) ::NCryptFreeObject(provider);
    if (path.empty()) std::printf("    no key file: %s\n", hex(status).c_str());
    return !path.empty();
}

// The key's access list, the listener's with `extra` entries, and owner set through NCrypt, and nothing else.
bool set_access_list_and_owner(const std::wstring& name, const std::string& user, const std::wstring& extra = {}) {
    std::wstring sid;
    for (const char c : user) sid += static_cast<wchar_t>(c);
    NCRYPT_PROV_HANDLE provider = 0;
    NCRYPT_KEY_HANDLE key = 0;
    SECURITY_STATUS status = ::NCryptOpenStorageProvider(&provider, MS_KEY_STORAGE_PROVIDER, 0);
    if (status == ERROR_SUCCESS) status = ::NCryptOpenKey(provider, &key, name.c_str(), 0, NCRYPT_SILENT_FLAG);
    if (status == ERROR_SUCCESS) status = p::detail::set_key_security(key, L"D:P(A;;GA;;;" + sid + L")(A;;GA;;;SY)" + extra, static_cast<DWORD>(DACL_SECURITY_INFORMATION));
    if (status == ERROR_SUCCESS) status = p::detail::set_key_security(key, L"O:" + sid, static_cast<DWORD>(OWNER_SECURITY_INFORMATION));
    if (key != 0) ::NCryptFreeObject(key);
    if (provider != 0) ::NCryptFreeObject(provider);
    if (status != ERROR_SUCCESS) std::printf("    access list and owner: %s\n", hex(status).c_str());
    return status == ERROR_SUCCESS;
}

std::string sddl_text(PSECURITY_DESCRIPTOR descriptor, DWORD parts) {
    LPSTR text = nullptr;
    if (descriptor == nullptr || ::ConvertSecurityDescriptorToStringSecurityDescriptorA(descriptor, SDDL_REVISION_1, parts, &text, nullptr) == 0) return "?";
    std::string out = text;
    ::LocalFree(text);
    return out;
}

// A file's or folder's owner, access list and label as SDDL.
std::string file_sddl(const std::wstring& path) {
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    const DWORD parts = static_cast<DWORD>(OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION | LABEL_SECURITY_INFORMATION);
    const DWORD status = ::GetNamedSecurityInfoW(path.c_str(), SE_FILE_OBJECT, parts, nullptr, nullptr, nullptr, nullptr, &descriptor);
    std::string out = status == ERROR_SUCCESS ? sddl_text(descriptor, parts) : "read " + hex(static_cast<long>(status));
    if (descriptor != nullptr) ::LocalFree(descriptor);
    return out;
}

// Removes every label of a file, the inherited one too, as an empty label part set without inheritance.
bool remove_file_label(const std::wstring& path) {
    ACL empty{};
    SECURITY_DESCRIPTOR descriptor{};
    const bool removed = ::InitializeAcl(&empty, static_cast<DWORD>(sizeof empty), ACL_REVISION) != 0 && ::InitializeSecurityDescriptor(&descriptor, SECURITY_DESCRIPTOR_REVISION) != 0 &&
                         ::SetSecurityDescriptorSacl(&descriptor, TRUE, &empty, FALSE) != 0 && ::SetFileSecurityW(path.c_str(), static_cast<DWORD>(LABEL_SECURITY_INFORMATION), &descriptor) != 0;
    if (!removed) std::printf("    file label removal: %s\n", hex(static_cast<long>(::GetLastError())).c_str());
    return removed;
}

void print_low(const char* when, const p::detail::LowIntegrityUse& low) {
    std::printf("    low integrity %s: token %s, open %s, key file read %s\n", when, hex(low.token).c_str(), hex(low.open).c_str(), hex(low.read).c_str());
}

}  // namespace

// The listener's protection on the imported key: the medium label on the key file, which NCrypt then reads too, SChannel serving with it,
// and after that use a Low integrity token of the user still refused the key and its file.
JAGE_TEST(net, a_windows_tls_key_protection_labels_the_key_file_and_a_low_integrity_open_is_refused) {
    std::vector<std::uint8_t> fixture;
    JAGE_CHECK(p::read_file(p::join(JAGE_TLS_FIXTURES, "localhost.p12"), fixture));
    if (!jage::test::tls_keys_storable(fixture)) return;
    const std::string user = p::process_user_sid();
    p::detail::TlsBundle imported;
    std::wstring path;
    const bool ready = !user.empty() && import_fixture(imported, path);
    JAGE_CHECK(ready);
    if (!ready) return;
    std::string failure;
    const bool protect = p::detail::protect_user_key(imported.key, user, failure);
    if (!protect) std::printf("    not protected: %s\n", failure.c_str());
    JAGE_CHECK(protect);
    std::vector<std::string> labels;
    JAGE_CHECK(p::detail::key_file_labels(path, labels) == ERROR_SUCCESS);
    JAGE_CHECK(labels == std::vector<std::string>{p::detail::medium_label()});
    NCRYPT_PROV_HANDLE provider = 0;
    NCRYPT_KEY_HANDLE key = 0;
    const bool opened = ::NCryptOpenStorageProvider(&provider, MS_KEY_STORAGE_PROVIDER, 0) == ERROR_SUCCESS && ::NCryptOpenKey(provider, &key, imported.key.c_str(), 0, NCRYPT_SILENT_FLAG) == ERROR_SUCCESS;
    JAGE_CHECK(opened);
    if (opened) {
        const p::detail::TlsKeyProtection stored = p::detail::read_key_protection(key);
        print_protection("protected", stored);
        JAGE_CHECK(p::detail::key_protection_differs(stored, user).empty());
    }
    if (key != 0) ::NCryptFreeObject(key);
    if (provider != 0) ::NCryptFreeObject(provider);
    long credentials = -1, handshake = -1;
    schannel_uses(imported.leaf, imported.key, credentials, handshake);
    std::printf("    SChannel: credentials %s, handshake %s\n", hex(credentials).c_str(), hex(handshake).c_str());
    JAGE_CHECK(credentials == SEC_E_OK && handshake == SEC_E_OK);
    // after SChannel has used the key, as the listener checks again
    const p::detail::LowIntegrityUse low = p::detail::low_integrity_use(imported.key, path);
    print_low("after the protection and SChannel's use", low);
    JAGE_CHECK(low.token == 0 && low.open != ERROR_SUCCESS && low.read == static_cast<long>(ERROR_ACCESS_DENIED));
    labels.clear();
    JAGE_CHECK(p::detail::key_file_labels(path, labels) == ERROR_SUCCESS && labels == std::vector<std::string>{p::detail::medium_label()});
    const std::wstring name = imported.key;
    imported.close();
    JAGE_CHECK(delete_and_check(name));
}

// A key with the listener's access list and owner whose file label, inherited at the import, is removed: a Low integrity token of the user
// opens it, and the check refuses it by that effect.
JAGE_TEST(net, a_windows_tls_key_without_its_file_label_opens_at_low_integrity_and_is_refused) {
    std::vector<std::uint8_t> fixture;
    JAGE_CHECK(p::read_file(p::join(JAGE_TLS_FIXTURES, "localhost.p12"), fixture));
    if (!jage::test::tls_keys_storable(fixture)) return;
    const std::string user = p::process_user_sid();
    p::detail::TlsBundle imported;
    std::wstring path;
    const bool ready = !user.empty() && import_fixture(imported, path) && set_access_list_and_owner(imported.key, user) && remove_file_label(path);
    JAGE_CHECK(ready);
    if (ready) {
        std::vector<std::string> labels;
        JAGE_CHECK(p::detail::key_file_labels(path, labels) == ERROR_SUCCESS && labels.empty());
        std::printf("    key file without its label: %s\n", file_sddl(path).c_str());
        const p::detail::LowIntegrityUse low = p::detail::low_integrity_use(imported.key, path);
        print_low("without the label", low);
        JAGE_CHECK(low.token == 0 && low.open == ERROR_SUCCESS);
        const std::string failure = p::detail::verify_user_key(imported.key, user);
        std::printf("    check: %s\n", failure.c_str());
        JAGE_CHECK(failure == "a low integrity process of this user opens the key");
    }
    const std::wstring name = imported.key;
    imported.close();
    if (!name.empty()) JAGE_CHECK(delete_and_check(name));
}

// A change of the key's security through NCrypt after the file label is refused by the check, by the access list it read back when the label
// stays and by the Low integrity open when the label goes.
JAGE_TEST(net, a_windows_tls_key_whose_security_changes_after_the_file_label_is_refused) {
    std::vector<std::uint8_t> fixture;
    JAGE_CHECK(p::read_file(p::join(JAGE_TLS_FIXTURES, "localhost.p12"), fixture));
    if (!jage::test::tls_keys_storable(fixture)) return;
    const std::string user = p::process_user_sid();
    p::detail::TlsBundle imported;
    std::wstring path;
    std::string failure;
    const bool ready = !user.empty() && import_fixture(imported, path) && p::detail::protect_user_key(imported.key, user, failure);
    if (!failure.empty()) std::printf("    not protected: %s\n", failure.c_str());
    JAGE_CHECK(ready);
    if (ready) {
        JAGE_CHECK(set_access_list_and_owner(imported.key, user, L"(A;;GR;;;BA)"));
        std::vector<std::string> labels;
        JAGE_CHECK(p::detail::key_file_labels(path, labels) == ERROR_SUCCESS);
        std::printf("    key file after a later access list: %s\n", file_sddl(path).c_str());
        const std::string after = p::detail::verify_user_key(imported.key, user);
        std::printf("    check after a later access list: %s\n", after.c_str());
        JAGE_CHECK(after == (labels.empty() ? "a low integrity process of this user opens the key" : "read back access list"));
    }
    const std::wstring name = imported.key;
    imported.close();
    if (!name.empty()) JAGE_CHECK(delete_and_check(name));
}

namespace {

// The keys this process's listeners recorded, by name.
std::vector<std::wstring> own_recorded_keys() {
    std::vector<std::wstring> out;
    const std::string folder = p::join(p::engine_data_directory(), "tls-keys");
    const std::string prefix = std::to_string(p::current_process_id()) + "-";
    std::vector<p::FileInfo> entries;
    if (!p::list_directory(folder, entries)) return out;
    for (const p::FileInfo& e : entries) {
        std::string name;
        if (e.directory || e.name.rfind(prefix, 0) != 0 || !p::read_text(p::join(folder, e.name), name)) continue;
        std::wstring wide;
        for (const char c : name) wide += static_cast<wchar_t>(c);
        out.push_back(wide);
    }
    return out;
}

bool user_key_exists(const std::wstring& name) {
    NCRYPT_PROV_HANDLE provider = 0;
    NCRYPT_KEY_HANDLE key = 0;
    const bool found = ::NCryptOpenStorageProvider(&provider, MS_KEY_STORAGE_PROVIDER, 0) == ERROR_SUCCESS && ::NCryptOpenKey(provider, &key, name.c_str(), 0, NCRYPT_SILENT_FLAG) == ERROR_SUCCESS;
    if (key != 0) ::NCryptFreeObject(key);
    if (provider != 0) ::NCryptFreeObject(provider);
    return found;
}

}  // namespace

// The import itself leaves no moment where a Low integrity token of the user can use the key: right after it, before any protection, the
// key file already carries the inherited medium label, the Low open is refused and the file read denied; the folder's own label is back.
JAGE_TEST(net, a_windows_tls_key_is_refused_to_low_integrity_right_after_the_import) {
    std::vector<std::uint8_t> fixture;
    JAGE_CHECK(p::read_file(p::join(JAGE_TLS_FIXTURES, "localhost.p12"), fixture));
    if (!jage::test::tls_keys_storable(fixture)) return;
    const std::string user = p::process_user_sid();
    const std::wstring folder = p::detail::user_key_folder(user);
    std::vector<std::string> folder_before, folder_after;
    const DWORD before = p::detail::key_file_labels(folder, folder_before);
    std::printf("    key folder before: %s\n", file_sddl(folder).c_str());
    p::detail::TlsBundle imported;
    std::wstring path;
    const bool ready = !user.empty() && before == ERROR_SUCCESS && import_fixture(imported, path);
    JAGE_CHECK(ready);
    if (!ready) return;
    const p::detail::LowIntegrityUse low = p::detail::low_integrity_use(imported.key, path);
    std::printf("    key file as the import left it: %s\n", file_sddl(path).c_str());
    print_low("right after the import", low);
    JAGE_CHECK(low.token == 0 && low.open != ERROR_SUCCESS && low.read == static_cast<long>(ERROR_ACCESS_DENIED));
    std::vector<std::string> labels;
    JAGE_CHECK(p::detail::key_file_labels(path, labels) == ERROR_SUCCESS && labels == std::vector<std::string>{p::detail::medium_label()});
    std::printf("    key folder after: %s\n", file_sddl(folder).c_str());
    JAGE_CHECK(p::detail::key_file_labels(folder, folder_after) == ERROR_SUCCESS && folder_after == folder_before);
    const std::wstring name = imported.key;
    imported.close();
    JAGE_CHECK(delete_and_check(name));
}

// Two listeners on one bundle share the import's key name: the first one's close leaves the key to the second, whose close deletes it.
JAGE_TEST(net, two_windows_tls_listeners_on_one_bundle_keep_their_shared_key_until_the_last_close) {
    std::vector<std::uint8_t> fixture;
    JAGE_CHECK(p::read_file(p::join(JAGE_TLS_FIXTURES, "localhost.p12"), fixture));
    if (!jage::test::tls_keys_storable(fixture)) return;
    p::TlsListener first, second;
    std::string error;
    const bool up = first.listen("127.0.0.1", 0, fixture, "jage-test", error) && second.listen("127.0.0.1", 0, fixture, "jage-test", error);
    if (!up) std::printf("    the TLS listener did not start: %s\n", error.c_str());
    JAGE_CHECK(up);
    if (!up) return;
    const std::vector<std::wstring> keys = own_recorded_keys();
    for (const std::wstring& key : keys) std::printf("    recorded key: %s\n", narrow(key).c_str());
    JAGE_CHECK(keys.size() == 2 && keys[0] == keys[1]);
    if (keys.size() != 2) return;
    first.close();
    JAGE_CHECK(own_recorded_keys().size() == 1);
    JAGE_CHECK(user_key_exists(keys[0]));
    second.close();
    JAGE_CHECK(own_recorded_keys().empty());
    JAGE_CHECK(!user_key_exists(keys[0]));
}

namespace {

std::wstring wide_of(const std::string& utf8) {
    std::wstring out(utf8.size(), L'\0');
    const int n = utf8.empty() ? 0 : ::MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(), static_cast<int>(out.size()));
    out.resize(static_cast<std::size_t>(n > 0 ? n : 0));
    for (wchar_t& c : out) if (c == L'/') c = L'\\';
    return out;
}

// A folder's label as SDDL, "none" when it has none.
std::string folder_label(const std::wstring& folder) {
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    PACL sacl = nullptr;
    const DWORD status = ::GetNamedSecurityInfoW(folder.c_str(), SE_FILE_OBJECT, static_cast<DWORD>(LABEL_SECURITY_INFORMATION), nullptr, nullptr, nullptr, &sacl, &descriptor);
    std::string out = status != ERROR_SUCCESS ? "read " + hex(static_cast<long>(status)) : (sacl == nullptr || sacl->AceCount == 0) ? "none" : sddl_text(descriptor, static_cast<DWORD>(LABEL_SECURITY_INFORMATION));
    if (descriptor != nullptr) ::LocalFree(descriptor);
    return out;
}

// One crash between the folder label's set and its restore, then the next start: the folder's label afterwards, and whether the record is gone.
std::string crash_then_restart(const std::wstring& folder, const std::string& record, bool drop_record) {
    {
        p::detail::KeyFolderLabel crashed;
        std::string error;
        if (!crashed.begin(folder, record, L"jage-tls-test-folder-" + std::to_wstring(p::current_process_id()), error)) return "first begin: " + error;
        std::printf("    after the crashed start: folder %s, record %s\n", folder_label(folder).c_str(), p::exists(record) ? "kept" : "missing");
        crashed.abandon();
    }
    if (drop_record) (void)p::remove_file(record);
    p::detail::KeyFolderLabel next;
    std::string error;
    if (!next.begin(folder, record, L"jage-tls-test-folder-" + std::to_wstring(p::current_process_id()), error)) return "next begin: " + error;
    const DWORD ended = next.end();
    const std::string after = folder_label(folder);
    std::printf("    after the next start: folder %s, end %s, record %s\n", after.c_str(), hex(static_cast<long>(ended)).c_str(), p::exists(record) ? "kept" : "gone");
    return ended == ERROR_SUCCESS && !p::exists(record) ? after : "end " + hex(static_cast<long>(ended));
}

}  // namespace

// A start that ends between the key folder's label and its restore leaves the folder's earlier label in a record; the next start puts back
// exactly that, for a folder without a label and for one with a label of its own. Without the record the inherit-only label stays.
JAGE_TEST(net, a_windows_key_folder_label_left_by_a_crashed_start_is_restored_from_its_record) {
    jage::test::TempDir scratch("tls-folder-label");
    const std::wstring folder = wide_of(scratch.child("keys"));
    const std::string record = scratch.child("folder-label");
    JAGE_CHECK(p::create_directories(scratch.child("keys")));
    JAGE_CHECK(folder_label(folder) == "none");
    std::printf("    unlabelled folder\n");
    JAGE_CHECK(crash_then_restart(folder, record, false) == "none");
    PSECURITY_DESCRIPTOR own = nullptr;
    const bool labelled = ::ConvertStringSecurityDescriptorToSecurityDescriptorW(L"S:(ML;OICI;NW;;;LW)", SDDL_REVISION_1, &own, nullptr) != 0 &&
                          ::SetFileSecurityW(folder.c_str(), static_cast<DWORD>(LABEL_SECURITY_INFORMATION), own) != 0;
    if (own != nullptr) ::LocalFree(own);
    JAGE_CHECK(labelled);
    const std::string mine = folder_label(folder);
    std::printf("    folder with its own label %s\n", mine.c_str());
    JAGE_CHECK(mine != "none" && crash_then_restart(folder, record, false) == mine);
    std::printf("    record gone after the crash\n");
    const std::string kept = crash_then_restart(folder, record, true);
    JAGE_CHECK(kept != mine && kept != "none" && kept.find("ML;OIIO;") != std::string::npos);
}

namespace {

HCERTSTORE memory_store() { return ::CertOpenStore(CERT_STORE_PROV_MEMORY, 0, 0, CERT_STORE_CREATE_NEW_FLAG, nullptr); }

// A scratch record folder, a memory store in place of the account's Intermediate Certification Authorities store, and a bundle store with
// the chain fixture's intermediate and its self-signed root.
struct ChainFixture {
    jage::test::TempDir scratch{"tls-chain"};
    p::detail::ChainRecords records;
    HCERTSTORE bundle = nullptr;
    PCCERT_CONTEXT intermediate = nullptr;
    std::string thumbprint;
    bool ok = false;
    ChainFixture() {
        records.folder = scratch.child("ca");
        records.label = "test";
        records.store = memory_store();
        bundle = memory_store();
        std::vector<std::uint8_t> middle, root;
        ok = records.store != nullptr && bundle != nullptr && p::read_file(p::join(JAGE_TLS_FIXTURES, "chain-intermediate.der"), middle) &&
             p::read_file(p::join(JAGE_TLS_FIXTURES, "chain-root.der"), root) &&
             ::CertAddEncodedCertificateToStore(bundle, X509_ASN_ENCODING, middle.data(), static_cast<DWORD>(middle.size()), CERT_STORE_ADD_ALWAYS, &intermediate) != FALSE &&
             ::CertAddEncodedCertificateToStore(bundle, X509_ASN_ENCODING, root.data(), static_cast<DWORD>(root.size()), CERT_STORE_ADD_ALWAYS, nullptr) != FALSE;
        if (ok) thumbprint = p::detail::certificate_thumbprint(intermediate);
        ok = ok && !thumbprint.empty();
    }
    ~ChainFixture() {
        if (intermediate != nullptr) ::CertFreeCertificateContext(intermediate);
        if (bundle != nullptr) ::CertCloseStore(bundle, 0);
        if (records.store != nullptr) ::CertCloseStore(records.store, 0);
    }
    ChainFixture(const ChainFixture&) = delete;
    ChainFixture& operator=(const ChainFixture&) = delete;
    [[nodiscard]] int in_store() const {
        int n = 0;
        for (PCCERT_CONTEXT c = ::CertEnumCertificatesInStore(records.store, nullptr); c != nullptr; c = ::CertEnumCertificatesInStore(records.store, c)) n += p::detail::certificate_thumbprint(c) == thumbprint ? 1 : 100;
        return n;
    }
    [[nodiscard]] bool there() const { return in_store() == 1; }
    [[nodiscard]] bool empty() const { return in_store() == 0; }
    void preload() const { (void)::CertAddEncodedCertificateToStore(records.store, X509_ASN_ENCODING, intermediate->pbCertEncoded, intermediate->cbCertEncoded, CERT_STORE_ADD_ALWAYS, nullptr); }
    [[nodiscard]] std::string path(const std::string& name) const { return p::join(records.folder, name); }
    [[nodiscard]] std::string text(const std::string& name) const {
        std::string out;
        (void)p::read_text(path(name), out);
        return out;
    }
};

std::string record_name(std::uint32_t pid, int n) { return std::to_string(pid) + "-000000000000000" + std::to_string(n); }

// An ended process's pid, as build.feed's key test uses it.
constexpr std::uint32_t kEndedPid = 4294967292u;

}  // namespace

// The record goes before the store: the intermediate the start added goes at the last close, the root is never added, and an intermediate
// that was in the store before the start is recorded present and stays. No stored user key needed.
JAGE_TEST(net, a_tls_chain_record_removes_at_the_last_close_only_the_intermediates_it_added) {
    ChainFixture f;
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    const std::string mine = record_name(p::current_process_id(), 1);
    int added = -1, present = -1;
    JAGE_CHECK(p::detail::add_chain(f.records, mine, f.bundle, nullptr, added, present) == ERROR_SUCCESS);
    std::printf("    added %d, present %d, record: %s\n", added, present, f.text(mine).c_str());
    JAGE_CHECK(added == 1 && present == 0 && f.there());
    JAGE_CHECK(f.text(mine) == "store test\n" + f.thumbprint + " added");
    JAGE_CHECK(p::detail::release_chain(f.records, mine) == ERROR_SUCCESS);
    JAGE_CHECK(f.empty() && !p::exists(f.path(mine)));
    f.preload();
    JAGE_CHECK(p::detail::add_chain(f.records, mine, f.bundle, nullptr, added, present) == ERROR_SUCCESS);
    std::printf("    already there: added %d, present %d, record: %s\n", added, present, f.text(mine).c_str());
    JAGE_CHECK(added == 0 && present == 1 && f.text(mine) == "store test\n" + f.thumbprint + " present");
    JAGE_CHECK(p::detail::release_chain(f.records, mine) == ERROR_SUCCESS);
    JAGE_CHECK(f.there() && !p::exists(f.path(mine)));
}

// A second listener's record shares the intermediate the first one added: it stays at the first close and goes at the second.
JAGE_TEST(net, two_tls_chain_records_share_an_added_intermediate_until_the_last_close) {
    ChainFixture f;
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    const std::string first = record_name(p::current_process_id(), 1), second = record_name(p::current_process_id(), 2);
    int added = -1, present = -1;
    JAGE_CHECK(p::detail::add_chain(f.records, first, f.bundle, nullptr, added, present) == ERROR_SUCCESS && added == 1);
    JAGE_CHECK(p::detail::add_chain(f.records, second, f.bundle, nullptr, added, present) == ERROR_SUCCESS);
    std::printf("    second record: %s\n", f.text(second).c_str());
    JAGE_CHECK(added == 1 && present == 0 && f.there());
    JAGE_CHECK(p::detail::release_chain(f.records, first) == ERROR_SUCCESS && f.there() && !p::exists(f.path(first)));
    JAGE_CHECK(p::detail::release_chain(f.records, second) == ERROR_SUCCESS && f.empty() && !p::exists(f.path(second)));
}

// A start that ended without its close leaves its record; the next start removes what it added unless a live record shares it, and an
// unreadable record leaves the store as it is and stays.
JAGE_TEST(net, a_tls_chain_record_left_by_a_crashed_start_is_cleaned_at_the_next_start) {
    ChainFixture f;
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    const std::string crashed = record_name(kEndedPid, 1), live = record_name(p::current_process_id(), 2);
    int added = -1, present = -1;
    JAGE_CHECK(p::detail::add_chain(f.records, crashed, f.bundle, nullptr, added, present) == ERROR_SUCCESS && added == 1 && f.there());
    p::detail::sweep_chains(f.records);
    std::printf("    after the next start: %s, record %s\n", f.empty() ? "store empty" : "intermediate left", p::exists(f.path(crashed)) ? "kept" : "gone");
    JAGE_CHECK(f.empty() && !p::exists(f.path(crashed)));
    const std::string first = record_name(p::current_process_id(), 1);
    JAGE_CHECK(p::detail::add_chain(f.records, first, f.bundle, nullptr, added, present) == ERROR_SUCCESS && added == 1);
    JAGE_CHECK(p::detail::add_chain(f.records, live, f.bundle, nullptr, added, present) == ERROR_SUCCESS && added == 1);
    // the first start ends without its close while the second runs: its record now names an ended process
    const std::string left = f.text(first);
    JAGE_CHECK(p::remove_file(f.path(first)) && p::write_text(f.path(crashed), left));
    p::detail::sweep_chains(f.records);
    std::printf("    with a live sharer: %s, record %s\n", f.there() ? "intermediate kept" : "intermediate gone", p::exists(f.path(crashed)) ? "kept" : "gone");
    JAGE_CHECK(f.there() && !p::exists(f.path(crashed)));
    JAGE_CHECK(p::detail::release_chain(f.records, live) == ERROR_SUCCESS && f.empty());
    f.preload();
    JAGE_CHECK(p::write_text(f.path(crashed), "store test\nnot a thumbprint"));
    p::detail::sweep_chains(f.records);
    std::printf("    unreadable record: %s, record %s\n", f.there() ? "intermediate kept" : "intermediate gone", p::exists(f.path(crashed)) ? "kept" : "gone");
    JAGE_CHECK(f.there() && p::exists(f.path(crashed)));
    JAGE_CHECK(p::remove_file(f.path(crashed)));
}
