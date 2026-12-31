// Authenticode verification through the system's trust API, no SDK tool at run time (manual 28, "Platform signatures").
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#define CERT_CHAIN_PARA_HAS_EXTRA_FIELDS
#include <windows.h>
#include <wincrypt.h>
#include <softpub.h>
#include <wintrust.h>
#include <mssip.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "internal.hpp"
#include "jage/core/diagnostics.hpp"

namespace jage::build::codesign::detail {
namespace {

constexpr DWORD kEncoding = X509_ASN_ENCODING | PKCS_7_ASN_ENCODING;
// every revocation lookup of one chain together: an offline machine answers at once, a silent network ends here
constexpr DWORD kRevocationMilliseconds = 10000;

std::wstring wide(std::string_view s) {
    const int n = ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring out(static_cast<std::size_t>(n > 0 ? n : 0), L'\0');
    if (n > 0) (void)::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

std::string narrow(std::wstring_view s) {
    const int n = ::WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<std::size_t>(n > 0 ? n : 0), '\0');
    if (n > 0) (void)::WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n, nullptr, nullptr);
    return out;
}

std::string status_text(LONG status) {
    struct Named {
        LONG code;
        const char* name;
    };
    static const Named kNames[] = {
        {TRUST_E_NOSIGNATURE, "TRUST_E_NOSIGNATURE"}, {TRUST_E_BAD_DIGEST, "TRUST_E_BAD_DIGEST"}, {TRUST_E_SUBJECT_FORM_UNKNOWN, "TRUST_E_SUBJECT_FORM_UNKNOWN"},
        {TRUST_E_SUBJECT_NOT_TRUSTED, "TRUST_E_SUBJECT_NOT_TRUSTED"}, {TRUST_E_EXPLICIT_DISTRUST, "TRUST_E_EXPLICIT_DISTRUST"}, {TRUST_E_CERT_SIGNATURE, "TRUST_E_CERT_SIGNATURE"},
        {TRUST_E_TIME_STAMP, "TRUST_E_TIME_STAMP"}, {TRUST_E_COUNTER_SIGNER, "TRUST_E_COUNTER_SIGNER"}, {TRUST_E_PROVIDER_UNKNOWN, "TRUST_E_PROVIDER_UNKNOWN"},
        {CERT_E_UNTRUSTEDROOT, "CERT_E_UNTRUSTEDROOT"}, {CERT_E_CHAINING, "CERT_E_CHAINING"}, {CERT_E_EXPIRED, "CERT_E_EXPIRED"},
        {CERT_E_VALIDITYPERIODNESTING, "CERT_E_VALIDITYPERIODNESTING"}, {CERT_E_WRONG_USAGE, "CERT_E_WRONG_USAGE"}, {CERT_E_PURPOSE, "CERT_E_PURPOSE"},
        {CERT_E_REVOKED, "CERT_E_REVOKED"}, {CERT_E_REVOCATION_FAILURE, "CERT_E_REVOCATION_FAILURE"}, {CERT_E_UNTRUSTEDTESTROOT, "CERT_E_UNTRUSTEDTESTROOT"},
        {CERT_E_CRITICAL, "CERT_E_CRITICAL"}, {CRYPT_E_SECURITY_SETTINGS, "CRYPT_E_SECURITY_SETTINGS"}, {CRYPT_E_FILE_ERROR, "CRYPT_E_FILE_ERROR"},
        {CRYPT_E_REVOKED, "CRYPT_E_REVOKED"}, {CRYPT_E_NO_MATCH, "CRYPT_E_NO_MATCH"}, {CRYPT_E_BAD_MSG, "CRYPT_E_BAD_MSG"},
        {CRYPT_E_NO_REVOCATION_CHECK, "CRYPT_E_NO_REVOCATION_CHECK"}, {CRYPT_E_REVOCATION_OFFLINE, "CRYPT_E_REVOCATION_OFFLINE"}, {NTE_BAD_HASH, "NTE_BAD_HASH"},
        {NTE_BAD_SIGNATURE, "NTE_BAD_SIGNATURE"}};
    char hex[16];
    (void)std::snprintf(hex, sizeof hex, "0x%08lX", static_cast<unsigned long>(status));
    for (const Named& n : kNames)
        if (n.code == status) return std::string(hex) + " (" + n.name + ")";
    return hex;
}

std::string last_error() { return status_text(static_cast<LONG>(HRESULT_FROM_WIN32(::GetLastError()))); }

std::string name_of(PCCERT_CONTEXT cert, DWORD flags) {
    const DWORD n = ::CertGetNameStringW(cert, CERT_NAME_SIMPLE_DISPLAY_TYPE, flags, nullptr, nullptr, 0);
    if (n <= 1) return {};
    std::wstring w(n, L'\0');
    (void)::CertGetNameStringW(cert, CERT_NAME_SIMPLE_DISPLAY_TYPE, flags, nullptr, w.data(), n);
    w.resize(n - 1);
    return narrow(w);
}

std::string upper_hex_of(const BYTE* bytes, DWORD size) {
    static constexpr char kDigits[] = "0123456789ABCDEF";
    std::string out;
    for (DWORD k = 0; k < size; ++k) {
        out += kDigits[bytes[k] >> 4];
        out += kDigits[bytes[k] & 15];
    }
    return out;
}

struct File {
    HANDLE h = INVALID_HANDLE_VALUE;
    ~File() {
        if (h != INVALID_HANDLE_VALUE) ::CloseHandle(h);
    }
};
struct TrustState {
    WINTRUST_DATA* data;
    GUID action;
    ~TrustState() {
        if (!data->hWVTStateData) return;
        data->dwStateAction = WTD_STATEACTION_CLOSE;
        (void)::WinVerifyTrust(static_cast<HWND>(INVALID_HANDLE_VALUE), &action, data);
    }
};
struct Store {
    HCERTSTORE h = nullptr;
    ~Store() {
        if (h) ::CertCloseStore(h, 0);
    }
};
struct Certificate {
    PCCERT_CONTEXT c = nullptr;
    ~Certificate() {
        if (c) ::CertFreeCertificateContext(c);
    }
};
struct Chain {
    PCCERT_CHAIN_CONTEXT c = nullptr;
    ~Chain() {
        if (c) ::CertFreeCertificateChain(c);
    }
};
struct Engine {
    HCERTSTORE roots = nullptr;
    HCERTCHAINENGINE engine = nullptr;
    ~Engine() {
        if (engine) ::CertFreeCertificateChainEngine(engine);
        if (roots) ::CertCloseStore(roots, 0);
    }
};

// What WinVerifyTrust verified, copied out of its state so the file is let go before any network lookup.
struct Verified {
    Certificate leaf, stamp;
    Store bag;  // the certificates and revocation lists the signature carries
    FILETIME as_of{}, stamp_as_of{};
    std::string digest;
    bool timestamped = false;
};

bool has_attribute(const CRYPT_ATTRIBUTES& attributes, const char* wanted) {
    for (DWORD k = 0; k < attributes.cAttr; ++k)
        if (attributes.rgAttr[k].pszObjId && std::strcmp(attributes.rgAttr[k].pszObjId, wanted) == 0) return true;
    return false;
}

bool strong_digest(const char* algorithm) {
    return algorithm && (std::strcmp(algorithm, szOID_NIST_sha256) == 0 || std::strcmp(algorithm, szOID_NIST_sha384) == 0 || std::strcmp(algorithm, szOID_NIST_sha512) == 0);
}

// One kind of the verified message's items (certificates or revocation lists) copied into a store of their own.
bool copy_items(HCRYPTMSG msg, DWORD count_param, DWORD item_param, bool lists, HCERTSTORE into) {
    DWORD count = 0, size = sizeof count;
    if (!::CryptMsgGetParam(msg, count_param, 0, &count, &size)) return false;
    for (DWORD k = 0; k < count; ++k) {
        size = 0;
        if (!::CryptMsgGetParam(msg, item_param, k, nullptr, &size)) return false;
        std::vector<BYTE> encoded(size);
        if (!::CryptMsgGetParam(msg, item_param, k, encoded.data(), &size)) return false;
        const BOOL added = lists ? ::CertAddEncodedCRLToStore(into, X509_ASN_ENCODING, encoded.data(), size, CERT_STORE_ADD_ALWAYS, nullptr)
                                 : ::CertAddEncodedCertificateToStore(into, X509_ASN_ENCODING, encoded.data(), size, CERT_STORE_ADD_ALWAYS, nullptr);
        if (!added) return false;
    }
    return true;
}

// The primary embedded signature through WinVerifyTrust on the held file; everything the report needs is read from that verification.
bool verify_primary(const std::string& file, const std::wstring& wpath, bool anchored, Verified& out, std::string& error) {
    // held without write or delete sharing: the file WinVerifyTrust hashes is the file named
    File held;
    held.h = ::CreateFileW(wpath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (held.h == INVALID_HANDLE_VALUE) {
        error = file + " cannot be opened for its Authenticode check: " + last_error();
        return false;
    }
    WINTRUST_FILE_INFO info{};
    info.cbStruct = sizeof info;
    info.pcwszFilePath = wpath.c_str();
    info.hFile = held.h;
    WINTRUST_SIGNATURE_SETTINGS settings{};
    settings.cbStruct = sizeof settings;
    settings.dwIndex = 0;
    settings.dwFlags = WSS_VERIFY_SPECIFIC | WSS_GET_SECONDARY_SIG_COUNT;
    WINTRUST_DATA data{};
    data.cbStruct = sizeof data;
    data.dwUIChoice = WTD_UI_NONE;
    data.fdwRevocationChecks = WTD_REVOKE_NONE;
    data.dwUnionChoice = WTD_CHOICE_FILE;
    data.pFile = &info;
    data.dwStateAction = WTD_STATEACTION_VERIFY;
    data.dwProvFlags = WTD_REVOCATION_CHECK_NONE | WTD_DISABLE_MD2_MD4;
    data.pSignatureSettings = &settings;
    TrustState state{&data, WINTRUST_ACTION_GENERIC_VERIFY_V2};
    const LONG status = ::WinVerifyTrust(static_cast<HWND>(INVALID_HANDLE_VALUE), &state.action, &data);
    // with an anchor the system's roots are not asked: an untrusted root is judged afterwards against the anchor alone
    if (status != 0 && !(anchored && (status == CERT_E_UNTRUSTEDROOT || status == CERT_E_CHAINING))) {
        error = file + " fails its Authenticode check: WinVerifyTrust answered " + status_text(status);
        return false;
    }
    if (settings.dwVerifiedSigIndex != 0) {
        error = file + ": WinVerifyTrust verified signature " + std::to_string(settings.dwVerifiedSigIndex) + ", not the primary one";
        return false;
    }
    CRYPT_PROVIDER_DATA* provider = ::WTHelperProvDataFromStateData(data.hWVTStateData);
    CRYPT_PROVIDER_SGNR* signer = provider ? ::WTHelperGetProvSignerFromChain(provider, 0, FALSE, 0) : nullptr;
    CRYPT_PROVIDER_CERT* trusted = signer ? ::WTHelperGetProvCertFromChain(signer, 0) : nullptr;
    if (!trusted || !trusted->pCert || !signer->psSigner || !provider->hMsg || !provider->pPDSip || !provider->pPDSip->psIndirectData) {
        error = file + ": WinVerifyTrust names no signer";
        return false;
    }
    DWORD signers = 0, size = sizeof signers;
    if (!::CryptMsgGetParam(provider->hMsg, CMSG_SIGNER_COUNT_PARAM, 0, &signers, &size) || signers != 1) {
        error = file + ": its embedded signature has " + std::to_string(signers) + " signers, Authenticode has one";
        return false;
    }
    CMSG_SIGNER_INFO& named = *signer->psSigner;
    CERT_INFO& checked = *trusted->pCert->pCertInfo;
    if (!::CertCompareCertificateName(kEncoding, &named.Issuer, &checked.Issuer) || !::CertCompareIntegerBlob(&named.SerialNumber, &checked.SerialNumber)) {
        error = file + ": the certificate WinVerifyTrust checked is not the signer its embedded signature names";
        return false;
    }
    const SIP_INDIRECT_DATA& indirect = *provider->pPDSip->psIndirectData;
    if (!strong_digest(indirect.DigestAlgorithm.pszObjId)) {
        const char* id = indirect.DigestAlgorithm.pszObjId;
        error = file + ": its Authenticode hash is of algorithm " + std::string(id ? id : "none") + "; JAGE takes SHA-256, SHA-384 or SHA-512";
        return false;
    }
    const bool rfc3161 = has_attribute(named.UnauthAttrs, szOID_RFC3161_counterSign), legacy = has_attribute(named.UnauthAttrs, szOID_RSA_counterSign);
    const bool countersigned = signer->csCounterSigners > 0;
    if ((rfc3161 || legacy) != countersigned || (countersigned && signer->pasCounterSigners[0].dwError != 0)) {
        error = file + ": its timestamp does not verify";
        if (countersigned) error += ": " + status_text(static_cast<LONG>(signer->pasCounterSigners[0].dwError));
        return false;
    }
    out.bag.h = ::CertOpenStore(CERT_STORE_PROV_MEMORY, 0, 0, 0, nullptr);
    if (!out.bag.h || !copy_items(provider->hMsg, CMSG_CERT_COUNT_PARAM, CMSG_CERT_PARAM, false, out.bag.h) ||
        !copy_items(provider->hMsg, CMSG_CRL_COUNT_PARAM, CMSG_CRL_PARAM, true, out.bag.h)) {
        error = file + ": the certificates its signature carries cannot be read: " + last_error();
        return false;
    }
    out.leaf.c = ::CertDuplicateCertificateContext(trusted->pCert);
    if (countersigned) {
        const CRYPT_PROVIDER_CERT* stamp = ::WTHelperGetProvCertFromChain(&signer->pasCounterSigners[0], 0);
        if (!stamp || !stamp->pCert) {
            error = file + ": WinVerifyTrust names no timestamp signer";
            return false;
        }
        out.stamp.c = ::CertDuplicateCertificateContext(stamp->pCert);
        out.stamp_as_of = signer->pasCounterSigners[0].sftVerifyAsOf;
    }
    out.as_of = signer->sftVerifyAsOf;
    out.digest = upper_hex_of(indirect.Digest.pbData, indirect.Digest.cbData);
    out.timestamped = rfc3161;
    return true;
}

CERT_CHAIN_PARA chain_para(LPSTR* usage) {
    CERT_CHAIN_PARA para{};
    para.cbSize = sizeof para;
    para.RequestedUsage.dwType = USAGE_MATCH_TYPE_AND;
    para.RequestedUsage.Usage.cUsageIdentifier = 1;
    para.RequestedUsage.Usage.rgpszUsageIdentifier = usage;
    para.dwUrlRetrievalTimeout = kRevocationMilliseconds;
    return para;
}

// The chain to the anchor alone, judged at the time WinVerifyTrust judged it: the timestamp's, else the present.
bool anchored_chain(PCCERT_CONTEXT cert, HCERTSTORE bag, HCERTCHAINENGINE engine, const char* usage, FILETIME* when, const std::string& file, std::string_view role,
                    std::string& error) {
    LPSTR usages[] = {const_cast<LPSTR>(usage)};
    CERT_CHAIN_PARA para = chain_para(usages);
    Chain chain;
    const std::string who = std::string(role) + " " + name_of(cert, 0);
    if (!::CertGetCertificateChain(engine, cert, when, bag, &para, 0, nullptr, &chain.c)) {
        error = file + ": the chain of its " + who + " cannot be built: " + last_error();
        return false;
    }
    CERT_CHAIN_POLICY_PARA policy{};
    policy.cbSize = sizeof policy;
    policy.dwFlags = CERT_CHAIN_POLICY_IGNORE_ALL_REV_UNKNOWN_FLAGS;
    CERT_CHAIN_POLICY_STATUS verdict{};
    verdict.cbSize = sizeof verdict;
    if (!::CertVerifyCertificateChainPolicy(CERT_CHAIN_POLICY_BASE, chain.c, &policy, &verdict) || verdict.dwError != 0) {
        error = file + ": its " + who + " does not chain to the given trust anchor: " + status_text(static_cast<LONG>(verdict.dwError));
        return false;
    }
    return true;
}

// The signer's chain built at the present time, whatever its timestamp says; all lookups of the chain together get kRevocationMilliseconds.
bool revocation_now(PCCERT_CONTEXT cert, HCERTSTORE bag, HCERTCHAINENGINE engine, const std::string& file, Report& out, std::string& error) {
    LPSTR usages[] = {const_cast<LPSTR>(szOID_PKIX_KP_CODE_SIGNING)};
    CERT_CHAIN_PARA para = chain_para(usages);
    Chain chain;
    const DWORD flags = CERT_CHAIN_REVOCATION_CHECK_CHAIN_EXCLUDE_ROOT | CERT_CHAIN_REVOCATION_ACCUMULATIVE_TIMEOUT;
    if (!::CertGetCertificateChain(engine, cert, nullptr, bag, &para, flags, nullptr, &chain.c) || chain.c->cChain == 0) {
        error = file + ": the chain of its signer " + name_of(cert, 0) + " cannot be built for its revocation check: " + last_error();
        return false;
    }
    const DWORD status = chain.c->TrustStatus.dwErrorStatus;
    const CERT_SIMPLE_CHAIN& simple = *chain.c->rgpChain[0];
    if (status & CERT_TRUST_IS_REVOKED) {
        out.revocation = Revocation::Revoked;
        error = file + ": a certificate in the chain of its signer " + name_of(cert, 0) + " is revoked";
        return false;
    }
    if (simple.cElement < 2) {
        out.revocation = Revocation::Unknown;
        out.revocation_reason = "the signer's certificate is its own root, which no list revokes";
    } else if (status & (CERT_TRUST_REVOCATION_STATUS_UNKNOWN | CERT_TRUST_IS_OFFLINE_REVOCATION)) {
        const CERT_REVOCATION_INFO* info = simple.rgpElement[0]->pRevocationInfo;
        out.revocation = Revocation::Unknown;
        out.revocation_reason = "no revocation answer: " + status_text(static_cast<LONG>(info ? info->dwRevocationResult : static_cast<DWORD>(CRYPT_E_NO_REVOCATION_CHECK)));
    } else {
        out.revocation = Revocation::Good;
    }
    return true;
}

}  // namespace

bool verify_windows_image(std::string_view path, std::span<const std::uint8_t> anchor, Report& report, std::string& error) {
    const std::string file(path);
    const bool anchored = !anchor.empty();
    Verified verified;
    if (!verify_primary(file, wide(path), anchored, verified, error)) return false;

    Engine own;
    if (anchored) {
        own.roots = ::CertOpenStore(CERT_STORE_PROV_MEMORY, 0, 0, 0, nullptr);
        CERT_CHAIN_ENGINE_CONFIG config{};
        config.cbSize = sizeof config;
        config.hExclusiveRoot = own.roots;
        if (!own.roots || !::CertAddEncodedCertificateToStore(own.roots, X509_ASN_ENCODING, anchor.data(), static_cast<DWORD>(anchor.size()), CERT_STORE_ADD_ALWAYS, nullptr) ||
            !::CertCreateCertificateChainEngine(&config, &own.engine)) {
            error = "the trust anchor for " + file + " is no certificate: " + last_error();
            return false;
        }
        if (!anchored_chain(verified.leaf.c, verified.bag.h, own.engine, szOID_PKIX_KP_CODE_SIGNING, &verified.as_of, file, "signer", error)) return false;
        if (verified.stamp.c &&
            !anchored_chain(verified.stamp.c, verified.bag.h, own.engine, szOID_PKIX_KP_TIMESTAMP_SIGNING, &verified.stamp_as_of, file, "timestamp signer", error))
            return false;
    }
    Report out;
    if (!revocation_now(verified.leaf.c, verified.bag.h, own.engine, file, out, error)) {
        if (out.revocation == Revocation::Revoked) report.revocation = Revocation::Revoked;
        return false;
    }
    out.mode = Mode::Release;
    out.signer = name_of(verified.leaf.c, 0);
    out.issuer = name_of(verified.leaf.c, CERT_NAME_ISSUER_FLAG);
    out.key = public_key_sha256(std::span<const std::uint8_t>(verified.leaf.c->pbCertEncoded, verified.leaf.c->cbCertEncoded));
    out.digest = std::move(verified.digest);
    out.timestamped = verified.timestamped;
    if (out.key.empty() || out.digest.empty()) {
        error = file + ": its signer's key or its signed hash cannot be read";
        return false;
    }
    if (out.revocation == Revocation::Unknown)
        core::emit(core::Severity::Warning, "codesign", file + ": the revocation status of its signer " + out.signer + " is not known (" + out.revocation_reason + "); accepted");
    out.steps.push_back("verify " + file);
    report = std::move(out);
    return true;
}

}  // namespace jage::build::codesign::detail
