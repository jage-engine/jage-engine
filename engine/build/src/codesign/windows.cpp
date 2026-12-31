// Authenticode: signtool of the newest Windows SDK signs with SHA-256, the system's trust API verifies (manual 28, "Platform signatures").
#include <array>

#include "internal.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"

namespace jage::build::codesign::detail {
namespace {

// the subject of the certificate a Windows job makes for the dry run, trusted by its test user only
constexpr std::string_view kDryRunSubject = "JAGE dry run";

bool find_signtool(std::string& tool, std::string& error) {
    std::string base;
    if (!platform::get_env("ProgramFiles(x86)", base) || base.empty()) { error = "ProgramFiles(x86) is not set: signtool is found in the Windows SDK below it"; return false; }
    const std::string bin = platform::join(base, "Windows Kits/10/bin");
    std::vector<platform::FileInfo> versions;
    if (platform::list_directory(bin, versions)) {
        // the folders are 10.0.<build>.0 in name order: the last that holds signtool is the newest
        for (auto it = versions.rbegin(); it != versions.rend(); ++it) {
            const std::string candidate = platform::join(platform::join(bin, it->name), "x64/signtool.exe");
            if (it->directory && it->name.starts_with("10.") && platform::exists(candidate)) { tool = candidate; return true; }
        }
    }
    error = "signtool.exe is not in " + bin + "/<version>/x64: install the Windows SDK's signing tools";
    return false;
}

// powershell.exe of the system folder: a program name alone would also find one in the working directory
bool find_powershell(std::string& tool, std::string& error) {
    std::string root;
    if (!platform::get_env("SystemRoot", root) || root.empty()) { error = "SystemRoot is not set: powershell.exe is found in its System32 folder"; return false; }
    tool = platform::join(root, "System32/WindowsPowerShell/v1.0/powershell.exe");
    if (platform::exists(tool)) return true;
    error = "no Windows PowerShell at " + tool;
    return false;
}

// Runs one PowerShell command line; its output is the caller's to read.
bool powershell(std::string_view command, ToolRun& r, std::string& error) {
    std::string tool;
    if (!find_powershell(tool, error)) return false;
    const std::array<std::string, 4> args{"-NoProfile", "-NonInteractive", "-Command", std::string(command)};
    return run("powershell", tool, args, r, error);
}

std::vector<std::uint8_t> from_hex(std::string_view hex) {
    std::vector<std::uint8_t> out;
    const auto nibble = [](char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; };
    for (std::size_t k = 0; k + 1 < hex.size(); k += 2) {
        const int hi = nibble(hex[k]), lo = nibble(hex[k + 1]);
        if (hi < 0 || lo < 0) return {};
        out.push_back(static_cast<std::uint8_t>(hi * 16 + lo));
    }
    return out;
}

// The host of a timestamp server's address, never a path or credentials in it.
std::string host_of(std::string_view url) {
    const std::size_t scheme = url.find("://");
    std::string_view rest = scheme == std::string_view::npos ? url : url.substr(scheme + 3);
    rest = rest.substr(0, rest.find('/'));
    const std::size_t at = rest.rfind('@');
    return std::string(at == std::string_view::npos ? rest : rest.substr(at + 1));
}

// a certificate's fields in one line: thumbprint, simple name, its issuer's simple name, the DER bytes as hex
constexpr std::string_view kCertificateLine = "$t = [char]9; $c.Thumbprint + $t + $c.GetNameInfo('SimpleName', $false) + $t + $c.GetNameInfo('SimpleName', $true) + $t + [BitConverter]::ToString($c.RawData).Replace('-', '')";

bool certificate_of(std::string_view line, Report& id) {
    std::vector<std::string_view> fields;
    while (true) {
        const std::size_t tab = line.find('\t');
        fields.push_back(line.substr(0, tab));
        if (tab == std::string_view::npos) break;
        line.remove_prefix(tab + 1);
    }
    if (fields.size() != 4 || !is_sha1(fields[0])) return false;
    id.digest = upper_hex(fields[0]);
    id.signer = trimmed(fields[1]);
    id.issuer = trimmed(fields[2]);
    id.key = public_key_sha256(from_hex(trimmed(fields[3])));
    return !id.key.empty();
}

}  // namespace

bool check_windows_identity(const Request& q, std::string& error) {
    const bool dry = q.identity == kDryRun;
    const std::string& url = q.windows.timestamp_url;
    if (!url.empty() && (dry || !q.windows.timestamp)) { error = "a timestamp server was given for a signature without a timestamp"; return false; }
    if (!url.empty() && !url.starts_with("http://") && !url.starts_with("https://")) { error = "the timestamp server is an http or https address"; return false; }
    if (!q.windows.trust_anchor.empty() && !dry) {
        error = "a Windows trust anchor is for dry-run verification only: a release signature verifies against the system's trusted roots";
        return false;
    }
    if (!dry && q.windows.timestamp && url.empty()) {
        error = "a timestamped Windows signature needs the RFC 3161 server of the certificate's vendor: set the timestamp server (JAGE_WINDOWS_TIMESTAMP_URL in the installer jobs)";
        return false;
    }
    if (!on("windows")) { error = "a Windows signature is made on Windows: sign it there"; return false; }
    if (dry) return true;
    const std::string thumbprint = upper_hex(std::string_view(q.identity).substr(std::string_view("thumbprint:").size()));
    std::vector<Report> held;
    if (!windows_identities(held, error)) return false;
    for (const Report& r : held) if (r.digest == thumbprint) return true;
    error = "the certificate " + thumbprint + " is not in this user's store (Cert:\\CurrentUser\\My) with a code signing use";
    return false;
}

std::vector<std::string> windows_signer_arguments(const Request& q) {
    std::vector<std::string> args{"sign"};
    if (q.identity == kDryRun) args.insert(args.end(), {"/n", std::string(kDryRunSubject)});
    else args.insert(args.end(), {"/sha1", upper_hex(std::string_view(q.identity).substr(std::string_view("thumbprint:").size()))});
    args.insert(args.end(), {"/fd", "SHA256"});
    if (!q.windows.timestamp_url.empty()) args.insert(args.end(), {"/tr", q.windows.timestamp_url, "/td", "SHA256"});
    args.push_back(operand(q.path));
    return args;
}

bool sign_windows(const Request& q, Report& report, std::string& error) {
    const bool dry = q.identity == kDryRun;
    report.mode = dry ? Mode::DryRun : Mode::Release;
    std::string tool;
    if (!find_signtool(tool, error)) return false;
    ToolRun r;
    if (!run("signtool", tool, windows_signer_arguments(q), r, error, tool_seconds(artefact_bytes(q.path)))) {
        if (dry) error += "\nthe dry run signs with the certificate of subject CN=" + std::string(kDryRunSubject) + " in the user's store, which the job makes (manual 28, \"Platform signatures\")";
        else if (!q.windows.timestamp_url.empty()) error += "\nthe timestamp server was " + host_of(q.windows.timestamp_url);
        return false;
    }
    report.steps.push_back("sign " + q.path);
    Report checked;
    if (!verify_windows(q.path, q.windows.trust_anchor, checked, error)) return false;
    report.steps.push_back("verify " + q.path);
    report.signer = checked.signer;
    report.issuer = checked.issuer;
    report.key = checked.key;
    report.digest = checked.digest;
    report.timestamped = checked.timestamped;
    report.revocation = checked.revocation;
    report.revocation_reason = checked.revocation_reason;
    return true;
}

bool verify_windows(std::string_view path, std::span<const std::uint8_t> anchor, Report& report, std::string& error) {
    if (!on("windows")) { error = "a Windows signature is verified on Windows: verify " + std::string(path) + " there"; return false; }
    return verify_windows_image(path, anchor, report, error);
}

#if !defined(_WIN32)
bool verify_windows_image(std::string_view path, std::span<const std::uint8_t>, Report&, std::string& error) {
    error = "a Windows signature is verified on Windows: verify " + std::string(path) + " there";
    return false;
}
#endif

bool windows_identities(std::vector<Report>& out, std::string& error) {
    if (!on("windows")) { error = "Windows signing certificates are in a Windows user's store: list them on Windows"; return false; }
    ToolRun r;
    if (!powershell("Get-ChildItem Cert:\\CurrentUser\\My -CodeSigningCert | ForEach-Object { $c = $_; " + std::string(kCertificateLine) + " }", r, error)) return false;
    for (const std::string_view line : lines_of(r.stdout_text)) {
        Report id;
        if (certificate_of(line, id)) out.push_back(std::move(id));
    }
    return true;
}

}  // namespace jage::build::codesign::detail
