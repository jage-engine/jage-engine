// The signing component (manual 28, "Platform signatures"): every refusal, the dry run's nesting order, the pinned signer calls, the debug key, no secret in any output.
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "jage/build/app.hpp"
#include "jage/build/build.hpp"
#include "jage/build/codesign.hpp"
#include "codesign/internal.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/net.hpp"
#include "jage/platform/process.hpp"
#include "jage/test/test.hpp"
#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <wincrypt.h>
#endif

namespace c = jage::build::codesign;
namespace p = jage::platform;

namespace {

bool has(const std::string& text, std::string_view part) { return text.find(part) != std::string::npos; }
bool on_mac() { return jage::build::host_platform() == "macos"; }
bool on_windows() { return jage::build::host_platform() == "windows"; }

#if defined(_WIN32)
std::string cert_thumbprint(PCCERT_CONTEXT cert) {
    BYTE hash[20]{};
    DWORD size = sizeof hash;
    if (!::CertGetCertificateContextProperty(cert, CERT_HASH_PROP_ID, hash, &size) || size != sizeof hash) return {};
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(40);
    for (BYTE b : hash) {
        out.push_back(kHex[b >> 4]);
        out.push_back(kHex[b & 0x0F]);
    }
    return out;
}

std::vector<std::string> root_store_thumbprints(DWORD location) {
    std::vector<std::string> out;
    HCERTSTORE store = ::CertOpenStore(CERT_STORE_PROV_SYSTEM_W, 0, 0, location | CERT_STORE_READONLY_FLAG, L"ROOT");
    if (!store) return out;
    PCCERT_CONTEXT cert = nullptr;
    while ((cert = ::CertEnumCertificatesInStore(store, cert)) != nullptr) {
        std::string tp = cert_thumbprint(cert);
        if (!tp.empty()) out.push_back(std::move(tp));
    }
    ::CertCloseStore(store, 0);
    std::sort(out.begin(), out.end());
    return out;
}

bool read_user_my_cert_der(std::string_view simple_name, std::vector<std::uint8_t>& der, std::string& thumbprint) {
    der.clear();
    thumbprint.clear();
    HCERTSTORE store = ::CertOpenStore(CERT_STORE_PROV_SYSTEM_W, 0, 0, CERT_SYSTEM_STORE_CURRENT_USER | CERT_STORE_READONLY_FLAG, L"MY");
    if (!store) return false;
    PCCERT_CONTEXT cert = nullptr;
    bool found = false;
    while ((cert = ::CertEnumCertificatesInStore(store, cert)) != nullptr) {
        char name[256]{};
        const DWORD len = ::CertGetNameStringA(cert, CERT_NAME_SIMPLE_DISPLAY_TYPE, 0, nullptr, name, static_cast<DWORD>(sizeof name));
        if (len > 1 && std::string_view(name, len - 1) == simple_name) {
            der.assign(cert->pbCertEncoded, cert->pbCertEncoded + cert->cbCertEncoded);
            thumbprint = cert_thumbprint(cert);
            found = true;
            ::CertFreeCertificateContext(cert);
            break;
        }
    }
    ::CertCloseStore(store, 0);
    return found;
}
#endif


std::string file_in(const std::string& dir, std::string_view name, std::string_view text = "stand-in\n") {
    const std::string f = p::join(dir, name);
    JAGE_CHECK(p::write_text(f, text));
    return f;
}

// a stand-in tool: a shell script the component starts as it starts the vendor's
std::string script(const std::string& dir, std::string_view name, std::string_view body) {
    const std::string f = file_in(dir, name, "#!/bin/sh\nset -eu\n" + std::string(body));
    JAGE_CHECK(p::set_executable(f));
    return f;
}

std::string check_error(const c::Request& q) {
    std::string error;
    JAGE_CHECK(!c::check(q, error));
    return error;
}

std::string sign_error(const c::Request& q) {
    c::Report r;
    std::string error;
    JAGE_CHECK(!c::sign(q, r, error));
    return error;
}

// a bundle whose executable and helper are Mach-O programs of the system, with one resource
std::string make_bundle(const std::string& dir) {
    const std::string app = p::join(dir, "Probe.app");
    JAGE_CHECK(p::create_directories(p::join(app, "Contents/MacOS")) && p::create_directories(p::join(app, "Contents/Resources")));
    // a Mach-O program on a Mac; elsewhere the exporter skips the signature before it reads the file
    std::vector<std::uint8_t> program{'M', 'Z'};
    if (on_mac()) JAGE_CHECK(p::read_file("/usr/bin/true", program));
    for (const char* name : {"Contents/MacOS/Probe", "Contents/MacOS/helper"}) JAGE_CHECK(p::write_file(p::join(app, name), program) && p::set_executable(p::join(app, name)));
    JAGE_CHECK(p::write_text(p::join(app, "Contents/Info.plist"),
                             "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\"><dict><key>CFBundleExecutable</key><string>Probe</string>"
                             "<key>CFBundleIdentifier</key><string>de.silentfuture.probe</string></dict></plist>\n"));
    JAGE_CHECK(p::write_text(p::join(app, "Contents/Resources/data.txt"), "resource\n"));
    return app;
}

std::string write_entitlements(const std::string& dir, std::string_view key) {
    return file_in(dir, "entitlements.plist", "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\"><dict><key>" + std::string(key) + "</key><true/></dict></plist>\n");
}

std::string codesign_display(const std::string& path, bool entitlements) {
    const std::vector<std::string_view> args = entitlements ? std::vector<std::string_view>{"--display", "--entitlements", "-", "--xml", path} : std::vector<std::string_view>{"--display", "--verbose=4", path};
    p::ProcessResult r;
    JAGE_CHECK(p::run_process(p::ProgramClass::Toolchain, "/usr/bin/codesign", args, r) && r.exit_code == 0);
    return r.stdout_text + r.stderr_text;
}

// an Android request with every tool present as a stand-in file
c::Request android_request(const std::string& dir, c::Kind kind, std::string identity) {
    c::Request q;
    q.kind = kind;
    q.path = file_in(dir, kind == c::Kind::AndroidPackage ? "aligned.apk" : "unsigned.aab");
    q.out = p::join(dir, kind == c::Kind::AndroidPackage ? "game.apk" : "game.aab");
    q.identity = std::move(identity);
    q.android.min_sdk = 30;
    q.android.java = file_in(dir, "java");
    q.android.apksigner_jar = file_in(dir, "apksigner.jar");
    q.android.keytool = file_in(dir, "keytool");
    return q;
}

class Variable {
public:
    Variable(std::string name, const std::string& value) : name_(std::move(name)) {
        had_ = p::get_env(name_, before_);
        JAGE_CHECK(p::set_env(name_, value));
    }
    ~Variable() { (void)(had_ ? p::set_env(name_, before_) : p::unset_env(name_)); }
    Variable(const Variable&) = delete;
    Variable& operator=(const Variable&) = delete;
private:
    std::string name_, before_;
    bool had_ = false;
};

// The anchor's revocation list on the loopback address the fixture certificates name (make_fixtures.py, CRL_PORT), for crypt32 to fetch.
class ListServer {
public:
    static constexpr std::uint16_t kPort = 47391;
    ListServer() = default;
    ListServer(const ListServer&) = delete;
    ListServer& operator=(const ListServer&) = delete;
    ~ListServer() {
        stop_.store(true);
        if (thread_) thread_->join();
    }
    [[nodiscard]] bool start(std::vector<std::uint8_t> list) {
        list_ = std::move(list);
        if (!p::net_init() || !listener_.listen("127.0.0.1", kPort)) return false;
        thread_ = std::make_unique<jage::test::Thread>([this] { serve(); });
        return true;
    }
    [[nodiscard]] int served() const noexcept { return served_.load(); }
private:
    void serve() {
        while (!stop_.load()) {
            p::TcpStream c;
            if (!listener_.accept(c, 100)) continue;
            std::string head;
            std::uint8_t buf[1024];
            while (head.find("\r\n\r\n") == std::string::npos && c.wait_readable(5000)) {
                const std::ptrdiff_t n = c.recv_some(buf);
                if (n <= 0) break;
                head.append(reinterpret_cast<const char*>(buf), static_cast<std::size_t>(n));
            }
            const std::string answer = "HTTP/1.1 200 OK\r\nContent-Type: application/pkix-crl\r\nContent-Length: " + std::to_string(list_.size()) + "\r\nConnection: close\r\n\r\n";
            if (head.starts_with("GET /") && c.send_all(answer) && c.send_all(list_)) served_.fetch_add(1);
        }
    }
    std::vector<std::uint8_t> list_;
    p::TcpListener listener_;
    std::atomic<bool> stop_{false};
    std::atomic<int> served_{0};
    std::unique_ptr<jage::test::Thread> thread_;
};

}  // namespace

JAGE_TEST(codesign, the_dry_run_signs_nested_code_first_hardened_with_the_given_entitlements_and_verify_names_a_changed_file) {
    if (!on_mac()) return;
    const jage::test::TempDir tmp("codesign-dry-run");
    const std::string dir = tmp.path(), app = make_bundle(dir);
    c::Request q;
    q.path = app;
    q.kind = c::Kind::AppleBundle;
    q.identity = std::string(c::kDryRun);
    q.apple.entitlements = write_entitlements(dir, "com.apple.security.cs.allow-jit");
    q.apple.nested = {"Contents/MacOS/helper"};
    c::Report report;
    std::string error;
    const bool signed_ok = c::sign(q, report, error);
    if (!signed_ok) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(signed_ok && report.mode == c::Mode::DryRun && report.skipped.empty());
    // the helper, then the bundle, then the check of the whole
    JAGE_CHECK(report.steps.size() == 3 && report.steps[0] == "sign " + p::join(app, "Contents/MacOS/helper") && report.steps[1] == "sign " + app && report.steps[2] == "verify " + app);
    JAGE_CHECK(report.signer == "ad hoc" && report.digest.size() == 40 && !report.timestamped);
    JAGE_CHECK(has(codesign_display(app, true), "com.apple.security.cs.allow-jit") && has(codesign_display(app, false), "flags=0x10002(adhoc,runtime)"));
    const std::string helper = p::join(app, "Contents/MacOS/helper");
    JAGE_CHECK(has(codesign_display(helper, false), "flags=0x10002(adhoc,runtime)") && !has(codesign_display(helper, true), "allow-jit"));
    c::Report checked;
    JAGE_CHECK(c::verify(app, c::Kind::AppleBundle, checked, error) && checked.signer == "ad hoc" && checked.digest == report.digest && !checked.notarized && !checked.stapled);
    // a resource changed after the signature: verify names the file
    JAGE_CHECK(p::write_text(p::join(app, "Contents/Resources/data.txt"), "changed\n"));
    JAGE_CHECK(!c::verify(app, c::Kind::AppleBundle, checked, error) && has(error, "file modified:") && has(error, "Contents/Resources/data.txt"));
    // nested code signed after its container breaks the container's seal
    const std::string_view resign[] = {"--force", "--sign", "-", "--identifier", "other", helper};
    p::ProcessResult r;
    JAGE_CHECK(p::write_text(p::join(app, "Contents/Resources/data.txt"), "resource\n") && c::sign(q, report, error) && c::verify(app, c::Kind::AppleBundle, checked, error));
    JAGE_CHECK(p::run_process(p::ProgramClass::Toolchain, "/usr/bin/codesign", resign, r) && r.exit_code == 0 && !c::verify(app, c::Kind::AppleBundle, checked, error));
}

// A signature check that lists no changed file names the last line the tool wrote.
JAGE_TEST(codesign, a_check_without_a_changed_file_names_the_last_line_of_the_tool) {
    if (!on_mac()) return;
    const jage::test::TempDir tmp("codesign-unsigned");
    const std::string app = make_bundle(tmp.path());
    c::Report checked;
    std::string error, why;
    JAGE_CHECK(!c::verify(app, c::Kind::AppleBundle, checked, error) && has(error, app + " fails its signature check: " + app + ": "));
    JAGE_CHECK(c::verify_requirement(app, c::Kind::AppleBundle, "anchor apple", why) == c::Verdict::Refused && has(why, "it fails its signature check: " + app + ": "));
}

// The iOS exporter's form: nested code relative to the bundle, no hardened runtime; a path out of the bundle, by name or through a link, is refused.
JAGE_TEST(codesign, nested_code_is_named_relative_to_the_bundle) {
    if (!on_mac()) return;
    const jage::test::TempDir tmp("codesign-nested");
    const std::string dir = tmp.path(), app = make_bundle(dir);
    const std::string helper = p::join(app, "Contents/MacOS/helper");
    c::Request q;
    q.path = app;
    q.kind = c::Kind::AppleBundle;
    q.identity = std::string(c::kAdHoc);
    q.apple.hardened = q.apple.timestamp = false;
    q.apple.nested = {"Contents/MacOS/helper"};
    c::Report report;
    std::string error;
    const bool signed_ok = c::sign(q, report, error);
    if (!signed_ok) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(signed_ok && report.mode == c::Mode::Local && report.steps.size() == 3 && report.steps[0] == "sign " + helper);
    JAGE_CHECK(has(codesign_display(helper, false), "flags=0x2(adhoc)"));
    q.apple.nested = {file_in(dir, "outside")};
    JAGE_CHECK(has(check_error(q), "lies outside " + app) && has(check_error(q), "is absolute"));
    // a link inside the bundle to a file outside it: codesign --force would rewrite that file
    const std::string outside = p::join(dir, "outside"), escape = p::join(app, "Contents/MacOS/escape");
    const std::string_view link[] = {"-s", outside, escape};
    p::ProcessResult r;
    JAGE_CHECK(p::run_process(p::ProgramClass::Toolchain, "/bin/ln", link, r) && r.exit_code == 0);
    q.apple.nested = {"Contents/MacOS/escape"};
    JAGE_CHECK(has(check_error(q), "lies outside " + app) && has(check_error(q), "goes through the link"));
}

// get-task-allow in the dry run: an iOS development signature carries it; an iOS distribution signature and a macOS Developer ID one refuse it.
JAGE_TEST(codesign, get_task_allow_is_carried_by_an_ios_development_signature_alone) {
    if (!on_mac()) return;
    const jage::test::TempDir tmp("codesign-task-allow");
    const std::string dir = tmp.path(), ios_app = p::join(dir, "Phone.app");
    std::vector<std::uint8_t> program;
    JAGE_CHECK(p::create_directories(ios_app) && p::read_file("/usr/bin/true", program) && p::write_file(p::join(ios_app, "Phone"), program) && p::set_executable(p::join(ios_app, "Phone")));
    JAGE_CHECK(p::write_text(p::join(ios_app, "Info.plist"), "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\"><dict><key>CFBundleExecutable</key><string>Phone</string>"
                                                             "<key>CFBundleIdentifier</key><string>de.silentfuture.phone</string></dict></plist>\n"));
    c::Request q;
    q.path = ios_app;
    q.kind = c::Kind::AppleBundle;
    q.identity = std::string(c::kDryRun);
    q.apple.hardened = q.apple.timestamp = false;
    q.apple.entitlements = write_entitlements(dir, "get-task-allow");
    // iOS development: an Apple Development identity (the dry run stands in for it) with a development profile
    q.apple.development = true;
    c::Report report;
    std::string error;
    const bool signed_ok = c::sign(q, report, error);
    if (!signed_ok) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(signed_ok && report.mode == c::Mode::DryRun && has(codesign_display(ios_app, true), "get-task-allow"));
    q.identity = "Apple Development: Nobody (ZZZZZZZZZZ)";
    JAGE_CHECK(c::check(q, error));
    // iOS distribution: an App Store or ad hoc distribution profile, an Apple Distribution identity, an ad hoc signature
    for (const std::string_view id : {c::kDryRun, std::string_view("Apple Distribution: Nobody (ZZZZZZZZZZ)"), c::kAdHoc}) {
        q.identity = std::string(id);
        q.apple.development = id != c::kDryRun;
        JAGE_CHECK(has(check_error(q), "grants get-task-allow, which lets any debugger attach") && has(check_error(q), "Developer ID, App Store and ad hoc distribution signatures"));
    }
    q.apple.entitlements = file_in(dir, "distribution.plist", "<plist version=\"1.0\"><dict><key>get-task-allow</key>\n  <false/></dict></plist>\n");
    q.identity = std::string(c::kDryRun);
    q.apple.development = false;
    JAGE_CHECK(c::check(q, error));
    // macOS Developer ID: the macOS key, and a development claim on a macOS bundle
    const std::string mac_app = make_bundle(dir);
    q.path = mac_app;
    q.apple.hardened = q.apple.timestamp = true;
    q.apple.entitlements = write_entitlements(dir, "com.apple.security.get-task-allow");
    for (const std::string_view id : {c::kDryRun, std::string_view("Developer ID Application: Nobody (ZZZZZZZZZZ)")}) {
        q.identity = std::string(id);
        JAGE_CHECK(has(check_error(q), "this is no iOS development signature"));
    }
    q.identity = std::string(c::kDryRun);
    q.apple.development = true;
    JAGE_CHECK(has(check_error(q), "is a macOS bundle"));
}

JAGE_TEST(codesign, the_ad_hoc_bundle_signature_of_the_macos_exporter_stays_without_hardened_runtime) {
    const jage::test::TempDir tmp("codesign-exporter");
    const std::string dir = tmp.path(), app = make_bundle(dir);
    // the Info.plist the exporter writes, which sign_app_bundle reads for the executable's name
    jage::build::AppSettings settings;
    settings.name = "Probe";
    settings.identifier = "de.silentfuture.probe";
    JAGE_CHECK(p::write_text(p::join(app, "Contents/Info.plist"), jage::build::info_plist(settings, "Probe", 1, std::string(64, '0'), "15.0")));
    std::string skipped, error;
    const bool signed_ok = jage::build::sign_app_bundle(app, "-", skipped, error);
    if (!signed_ok) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(signed_ok);
    if (!on_mac()) { JAGE_CHECK(has(skipped, "macOS only")); return; }
    JAGE_CHECK(skipped.empty() && has(codesign_display(app, false), "flags=0x2(adhoc)") && has(codesign_display(app, false), "Identifier=de.silentfuture.probe"));
}

JAGE_TEST(codesign, an_installer_package_dry_run_checks_its_structure_and_leaves_it_byte_identical) {
    if (!on_mac()) return;
    const jage::test::TempDir tmp("codesign-package");
    const std::string dir = tmp.path(), root = p::join(dir, "root");
    JAGE_CHECK(p::create_directories(root) && p::write_text(p::join(root, "file.txt"), "payload\n"));
    const std::string component = p::join(dir, "component.pkg"), pkg = p::join(dir, "Probe-unsigned.pkg");
    const std::string_view build[] = {"--quiet", "--root", root, "--identifier", "de.silentfuture.probe", "--version", "1", "--install-location", "/tmp/jage-probe", component};
    const std::string_view product[] = {"--quiet", "--package", component, pkg};
    p::ProcessResult r;
    JAGE_CHECK(p::run_process(p::ProgramClass::Toolchain, "/usr/bin/pkgbuild", build, r) && r.exit_code == 0 && p::run_process(p::ProgramClass::Toolchain, "/usr/bin/productbuild", product, r) && r.exit_code == 0);
    std::vector<std::uint8_t> before, after;
    JAGE_CHECK(p::read_file(pkg, before));
    c::Request q;
    q.path = pkg;
    q.kind = c::Kind::AppleInstaller;
    q.identity = std::string(c::kDryRun);
    c::Report report;
    std::string error;
    JAGE_CHECK(c::sign(q, report, error) && report.mode == c::Mode::DryRun && report.skipped == "a dry run leaves an installer package unsigned" &&
               report.steps == std::vector<std::string>{"structure " + pkg});
    JAGE_CHECK(p::read_file(pkg, after) && after == before);
    JAGE_CHECK(!c::verify(pkg, c::Kind::AppleInstaller, report, error) && has(error, "no valid installer signature"));
    q.identity = std::string(c::kAdHoc);
    JAGE_CHECK(check_error(q) == "an installer package has no ad hoc signature: pass a Developer ID Installer identity or dry-run");
    q.identity = std::string(c::kDryRun);
    q.apple.hardened = false;
    JAGE_CHECK(check_error(q) == "an installer package takes no hardened runtime, entitlements, identifier or nested code");
    // a file that is no package fails the structure check
    q.apple.hardened = true;
    q.path = file_in(dir, "not.pkg", "not a package\n");
    JAGE_CHECK(has(sign_error(q), "pkgutil failed with exit code"));
}

JAGE_TEST(codesign, an_apple_identity_entitlement_or_tool_that_does_not_hold_is_refused_before_anything_is_signed) {
    if (!on_mac()) return;
    const jage::test::TempDir tmp("codesign-apple-refusals");
    const std::string dir = tmp.path(), app = make_bundle(dir);
    c::Request q;
    q.path = app;
    q.kind = c::Kind::AppleBundle;
    JAGE_CHECK(has(check_error(q), "JAGE_APPLE_SIGN_IDENTITY") && has(check_error(q), "dry-run"));
    q.identity = std::string(c::kDryRun);
    q.apple.entitlements = write_entitlements(dir, "com.apple.security.get-task-allow");
    JAGE_CHECK(has(check_error(q), "get-task-allow"));
    q.apple.entitlements.clear();
    q.apple.nested = {"../outside"};
    JAGE_CHECK(has(check_error(q), "lies outside"));
    q.apple.nested = {"Contents/MacOS/absent"};
    JAGE_CHECK(has(check_error(q), "does not exist"));
    q.apple.nested.clear();
    // a name no certificate of this keychain carries: refused with the listing, nothing signed
    q.identity = "Developer ID Application: Nobody Of This Keychain (ZZZZZZZZZZ)";
    const std::string unknown = sign_error(q);
    JAGE_CHECK(has(unknown, "is no signing identity of this Mac") && has(unknown, "security find-identity -v -p codesigning lists"));
    JAGE_CHECK(!p::exists(p::join(app, "Contents/_CodeSignature")));
    // Xcode's notary tool is missing when xcrun finds no developer folder
    c::Report report;
    std::string error;
    {
        const Variable no_xcode("DEVELOPER_DIR", p::join(dir, "no-xcode"));
        JAGE_CHECK(!c::notarize(app, "profile-of-the-test", report, error) && has(error, "notarytool is not found by xcrun"));
    }
    JAGE_CHECK(!c::notarize(app, "", report, error) && has(error, "JAGE_NOTARY_KEYCHAIN_PROFILE"));
    JAGE_CHECK(c::notarize(app, c::kDryRun, report, error) && report.mode == c::Mode::DryRun && has(report.skipped, "submits nothing") && !report.notarized);
    // the dry run refuses what the release path refuses
    JAGE_CHECK(!c::notarize(p::join(dir, "absent.pkg"), c::kDryRun, report, error) && error == "nothing to notarise at " + p::join(dir, "absent.pkg"));
    JAGE_CHECK(!c::notarize(file_in(dir, "notes.txt"), c::kDryRun, report, error) && has(error, "is no Apple bundle, package or image"));
}

JAGE_TEST(codesign, a_disk_image_dry_run_is_signed_checked_by_hdiutil_and_verified) {
    if (!on_mac()) return;
    const jage::test::TempDir tmp("codesign-image");
    const std::string dir = tmp.path(), root = p::join(dir, "root"), image = p::join(dir, "Probe.dmg");
    JAGE_CHECK(p::create_directories(root) && p::write_text(p::join(root, "file.txt"), "payload\n"));
    const std::string_view create[] = {"create", "-quiet", "-srcfolder", root, "-volname", "Probe", "-format", "UDZO", image};
    p::ProcessResult r;
    JAGE_CHECK(p::run_process(p::ProgramClass::Toolchain, "/usr/bin/hdiutil", create, r) && r.exit_code == 0);
    c::Request q;
    q.path = image;
    q.kind = c::Kind::AppleDiskImage;
    q.identity = std::string(c::kDryRun);
    c::Report report;
    std::string error;
    const bool signed_ok = c::sign(q, report, error);
    if (!signed_ok) std::printf("    %s\n", error.c_str());
    JAGE_CHECK((signed_ok && report.mode == c::Mode::DryRun && report.steps == std::vector<std::string>{"sign " + image, "structure " + image, "verify " + image}));
    c::Report checked;
    JAGE_CHECK(c::verify(image, c::Kind::AppleDiskImage, checked, error) && checked.signer == "ad hoc" && checked.digest == report.digest && checked.issuer.empty() && checked.key.empty());
}

JAGE_TEST(codesign, a_request_with_another_familys_options_is_refused) {
    const jage::test::TempDir tmp("codesign-families");
    const std::string dir = tmp.path();
    c::Request q;
    q.path = file_in(dir, "file.bin");
    q.kind = c::Kind::AppleCode;
    q.identity = std::string(c::kAdHoc);
    q.android.min_sdk = 30;
    JAGE_CHECK(check_error(q) == "Apple code takes no android options: min_sdk");
    q.android = {};
    q.windows.timestamp = false;
    JAGE_CHECK(check_error(q) == "Apple code takes no windows options: timestamp");
    q.windows = {};
    q.out = p::join(dir, "other.bin");
    JAGE_CHECK(check_error(q) == "Apple code is signed in place: out must be empty");
    q.out.clear();
    q.kind = c::Kind::WindowsImage;
    q.apple.hardened = false;
    JAGE_CHECK(check_error(q) == "a Windows image takes no apple options: hardened");
    c::Request a = android_request(dir, c::Kind::AndroidPackage, std::string(c::kDebugKey));
    a.windows.timestamp_url = "https://timestamp.example";
    JAGE_CHECK(check_error(a) == "an Android package takes no windows options: timestamp_url");
    a.windows = {};
    a.apple.nested = {"lib"};
    JAGE_CHECK(check_error(a) == "an Android package takes no apple options: nested");
    a.apple = {};
    for (const std::string& out : {std::string(), a.path}) {
        a.out = out;
        JAGE_CHECK(check_error(a) == "an Android package is signed into a second file: give out, another path than the input");
    }
    // the same requests without their artefact: stage 1 passes, check refuses the missing input
    q.kind = c::Kind::AppleBundle;
    q.apple = {};
    q.path.clear();
    std::string error;
    JAGE_CHECK(c::check_identity(q, error) && check_error(q) == "nothing to sign at ");
    const Variable keystore_home("JAGE_ANDROID_DEBUG_KEYSTORE", p::join(dir, "keys/debug.keystore"));
    c::Request d;
    d.kind = c::Kind::AndroidBundle;
    d.identity = std::string(c::kDebugKey);
    JAGE_CHECK(c::check_identity(d, error) && check_error(d) == "nothing to sign at ");
    c::Request w;
    w.kind = c::Kind::WindowsImage;
    w.identity = std::string(c::kDryRun);
    if (on_windows()) JAGE_CHECK(c::check_identity(w, error) && check_error(w) == "nothing to sign at ");
    else JAGE_CHECK(check_error(w) == "a Windows signature is made on Windows: sign it there");
}

JAGE_TEST(codesign, an_android_request_names_one_key_and_one_password_source) {
    const jage::test::TempDir tmp("codesign-android-check");
    const std::string dir = tmp.path();
    const Variable keystore_home("JAGE_ANDROID_DEBUG_KEYSTORE", p::join(dir, "keys/debug.keystore"));
    for (const std::string_view id : {c::kDryRun, c::kAdHoc}) {
        c::Request q = android_request(dir, c::Kind::AndroidPackage, std::string(id));
        JAGE_CHECK(has(check_error(q), id == c::kDryRun ? "an Android package has no dry run" : "signed with the identity debug or keystore:<file>"));
    }
    // stage 1 alone on a request that has no input, output, minimum SDK or tools, as an exporter calls it with its options
    c::Request early;
    early.kind = c::Kind::AndroidPackage;
    early.identity = "keystore:" + p::join(dir, "absent.p12");
    std::string early_error;
    JAGE_CHECK(!c::check_identity(early, early_error) && early_error == "no keystore at " + p::join(dir, "absent.p12"));
    c::Request q = android_request(dir, c::Kind::AndroidPackage, "keystore:" + p::join(dir, "absent.p12"));
    JAGE_CHECK(check_error(q) == "no keystore at " + p::join(dir, "absent.p12"));
    q.identity = "keystore:" + file_in(dir, "release.p12");
    JAGE_CHECK(has(check_error(q), "comes from one source") && has(check_error(q), "never from the command line"));
    q.android.store_password = {"JAGE_TEST_UNSET_STORE_PASSWORD", p::join(dir, "pw.txt")};
    JAGE_CHECK(has(check_error(q), "comes from one source"));
    q.android.store_password = {"JAGE_TEST_UNSET_STORE_PASSWORD", ""};
    JAGE_CHECK(check_error(q) == "the environment variable JAGE_TEST_UNSET_STORE_PASSWORD of the keystore's password is not set");
    q.android.store_password = {"", p::join(dir, "pw.txt")};
    JAGE_CHECK(check_error(q) == "no password file at " + p::join(dir, "pw.txt"));
    const std::string pw = file_in(dir, "pw.txt", "secret\n");
    if (on_windows()) {
        // the three printed lines, run as printed and in their order, make a file the check accepts
        const std::string sid = "*" + p::process_user_sid(), full = sid + ":F";
        JAGE_CHECK(sid.starts_with("*S-1-") && check_error(q) == "the password file " + pw + " can be read by other accounts or is not this user's own\nas the user that runs jage, run in cmd or PowerShell:\n  icacls \"" + pw +
                                                    "\" /reset\n  icacls \"" + pw + "\" /inheritance:r /grant:r \"" + full + "\"\n  icacls \"" + pw + "\" /setowner \"" + sid + "\"");
        std::string root;
        JAGE_CHECK(p::get_env("SystemRoot", root));
        const std::string icacls = p::join(root, "System32/icacls.exe");
        const std::string_view reset[] = {pw, "/reset"};
        const std::string_view list[] = {pw, "/inheritance:r", "/grant:r", full};
        const std::string_view owner[] = {pw, "/setowner", sid};
        p::ProcessResult r;
        JAGE_CHECK(p::run_process(p::ProgramClass::Engine, icacls, reset, r) && r.exit_code == 0 && p::run_process(p::ProgramClass::Engine, icacls, list, r) && r.exit_code == 0 && p::run_process(p::ProgramClass::Engine, icacls, owner, r) && r.exit_code == 0 &&
                   p::is_owner_only(pw));
    } else {
        JAGE_CHECK(check_error(q) == "the password file " + pw + " can be read by other users or is not this user's own\nas its owner run:\n  chmod 600 \"" + pw + "\"" + (on_mac() ? "\n  chmod -N \"" + pw + "\"" : std::string()));
        JAGE_CHECK(p::set_owner_only(pw));
    }
    std::string error;
    JAGE_CHECK(c::check(q, error));
    q.android.key_password = {"JAGE_TEST_UNSET_KEY_PASSWORD", pw};
    JAGE_CHECK(check_error(q) == "the key's password comes from one source, an environment variable or a file");
    q.android.key_password = {};
    q.android.min_sdk = 23;
    JAGE_CHECK(has(check_error(q), "minimum SDK 23: a package for devices before API 24 needs the JAR signature"));
    q.android.min_sdk = 0;
    JAGE_CHECK(check_error(q) == "an Android signature needs the package's minimum SDK");
    c::Request bundle = android_request(dir, c::Kind::AndroidBundle, std::string(c::kDebugKey));
    bundle.android.min_sdk = 23;
    JAGE_CHECK(c::check(bundle, error));
    bundle.android.key_alias = "upload";
    JAGE_CHECK(check_error(bundle) == "the debug key takes no alias and no password source");
    bundle.android.key_alias.clear();
    bundle.android.keytool = p::join(dir, "no-keytool");
    JAGE_CHECK(check_error(bundle) == "the Android debug key is made by a JDK's keytool: no " + bundle.android.keytool);
    bundle.android.apksigner_jar.clear();
    JAGE_CHECK(has(check_error(bundle), "needs a JDK's java and the build tools' lib/apksigner.jar: no path given"));
    // the identity and secret rules alone, without an input, as an exporter checks its options
    c::Request options;
    options.kind = c::Kind::AndroidPackage;
    options.identity = q.identity;
    options.android.store_password = {"", pw};
    JAGE_CHECK(c::check_identity(options, error) && !c::check(options, error));
    // the Android kinds have no verify and no notarisation
    c::Report report;
    JAGE_CHECK(!c::verify(q.path, c::Kind::AndroidPackage, report, error) && has(error, "checked by the vendor's verifier in the tests android.apk and android.aab"));
    JAGE_CHECK(!c::notarize(q.path, "profile", report, error) && error == "notarisation is Apple's: " + q.path + " is no Apple bundle, package or image");
    std::vector<c::Report> ids;
    JAGE_CHECK(c::identities(c::Kind::AndroidBundle, ids, error) && ids.size() == 1 && ids[0].mode == c::Mode::Local && ids[0].steps.size() == 1 &&
               ids[0].steps[0] == p::join(dir, "keys/debug.keystore") + ", made at the first build");
}

JAGE_TEST(codesign, android_schemes_follow_the_kind) {
    for (const int sdk : {24, 30, 36}) JAGE_CHECK(c::android_schemes(c::Kind::AndroidPackage, sdk) == 0b110);
    for (const int sdk : {1, 23, 30}) JAGE_CHECK(c::android_schemes(c::Kind::AndroidBundle, sdk) == 0b001);
    JAGE_CHECK(c::android_schemes(c::Kind::AppleBundle, 30) == 0 && c::android_schemes(c::Kind::WindowsImage, 30) == 0);
}

JAGE_TEST(codesign, the_android_signer_arguments_are_pinned) {
    const jage::test::TempDir tmp("codesign-android-arguments");
    const std::string dir = tmp.path();
    c::Request q = android_request(dir, c::Kind::AndroidPackage, std::string(c::kDebugKey));
    const std::string jar = q.android.apksigner_jar, in = q.path, out = q.out;
    // the debug package: the vector of the exporter before the move, element for element
    JAGE_CHECK((c::detail::android_signer_arguments(q, "/k/debug.keystore") ==
                std::vector<std::string>{"-jar", jar, "sign", "--ks", "/k/debug.keystore", "--ks-key-alias", "androiddebugkey", "--ks-pass", "pass:android", "--min-sdk-version", "30",
                                         "--v1-signing-enabled", "false", "--v2-signing-enabled", "true", "--v3-signing-enabled", "true", "--v4-signing-enabled", "false", "--out", out, in}));
    q.identity = "keystore:/k/release.p12";
    q.android.store_password = {"STORE_PASS", ""};
    JAGE_CHECK((c::detail::android_signer_arguments(q, "/k/release.p12") ==
                std::vector<std::string>{"-jar", jar, "sign", "--ks", "/k/release.p12", "--ks-pass", "env:STORE_PASS", "--min-sdk-version", "30", "--v1-signing-enabled", "false",
                                         "--v2-signing-enabled", "true", "--v3-signing-enabled", "true", "--v4-signing-enabled", "false", "--out", out, in}));
    q.android.key_alias = "upload";
    q.android.store_password = {"", "/k/store.txt"};
    q.android.key_password = {"KEY_PASS", ""};
    JAGE_CHECK((c::detail::android_signer_arguments(q, "/k/release.p12") ==
                std::vector<std::string>{"-jar", jar, "sign", "--ks", "/k/release.p12", "--ks-key-alias", "upload", "--ks-pass", "file:/k/store.txt", "--key-pass", "env:KEY_PASS",
                                         "--min-sdk-version", "30", "--v1-signing-enabled", "false", "--v2-signing-enabled", "true", "--v3-signing-enabled", "true",
                                         "--v4-signing-enabled", "false", "--out", out, in}));
    c::Request b = android_request(dir, c::Kind::AndroidBundle, "keystore:/k/release.p12");
    b.android.store_password = {"STORE_PASS", ""};
    JAGE_CHECK((c::detail::android_signer_arguments(b, "/k/release.p12") ==
                std::vector<std::string>{"-jar", jar, "sign", "--ks", "/k/release.p12", "--ks-pass", "env:STORE_PASS", "--min-sdk-version", "30", "--v1-signing-enabled", "true",
                                         "--v2-signing-enabled", "false", "--v3-signing-enabled", "false", "--v4-signing-enabled", "false", "--out", b.out, b.path}));
}

// The jarsigner signer of a bundle: Google's documented command with the password's env: or file: form, the alias named, refused for a package;
// a signer's run keeps only the password variables it reads and never the manifest signing seed or the JVM's option variables.
JAGE_TEST(codesign, the_android_jarsigner_arguments_and_the_signer_environment_are_pinned) {
    const jage::test::TempDir tmp("codesign-android-jarsigner");
    const std::string dir = tmp.path();
    c::Request b = android_request(dir, c::Kind::AndroidBundle, "keystore:/k/upload.p12");
    b.android.jarsigner = file_in(dir, "jarsigner");
    b.android.key_alias = "upload";
    b.android.store_password = {"STORE_PASS", ""};
    JAGE_CHECK((c::detail::android_jarsigner_arguments(b, "/k/upload.p12") ==
                std::vector<std::string>{"-J-Duser.language=en", "-J-Duser.region=US", "-keystore", "/k/upload.p12", "-storepass:env", "STORE_PASS", "-signedjar", b.out, b.path, "upload"}));
    b.android.store_password = {"", "/k/store.txt"};
    b.android.key_password = {"KEY_PASS", ""};
    JAGE_CHECK((c::detail::android_jarsigner_arguments(b, "/k/upload.p12") ==
                std::vector<std::string>{"-J-Duser.language=en", "-J-Duser.region=US", "-keystore", "/k/upload.p12", "-storepass:file", "/k/store.txt", "-keypass:env", "KEY_PASS", "-signedjar", b.out,
                                         b.path, "upload"}));
    c::Request d = android_request(dir, c::Kind::AndroidBundle, std::string(c::kDebugKey));
    d.android.jarsigner = b.android.jarsigner;
    JAGE_CHECK((c::detail::android_jarsigner_arguments(d, "/k/debug.keystore") ==
                std::vector<std::string>{"-J-Duser.language=en", "-J-Duser.region=US", "-keystore", "/k/debug.keystore", "-storepass", "android", "-signedjar", d.out, d.path, "androiddebugkey"}));
    // the refusals of the check: a package, a keystore without its alias, no jarsigner file
    const Variable keystore_home("JAGE_ANDROID_DEBUG_KEYSTORE", p::join(dir, "keys/debug.keystore"));
    c::Request q = android_request(dir, c::Kind::AndroidBundle, "keystore:" + file_in(dir, "upload.p12"));
    q.android.store_password = {"JAGE_TEST_JARSIGNER_PASS", ""};
    const Variable pass("JAGE_TEST_JARSIGNER_PASS", "stand-in");
    q.android.jarsigner = b.android.jarsigner;
    JAGE_CHECK(check_error(q) == "jarsigner names the key by its alias: pass --key-alias");
    q.android.key_alias = "upload";
    std::string error;
    JAGE_CHECK(c::check(q, error));
    q.android.jarsigner = p::join(dir, "no-jarsigner");
    JAGE_CHECK(check_error(q) == "the jarsigner signer needs the JDK's jarsigner: no " + q.android.jarsigner);
    c::Request package = android_request(dir, c::Kind::AndroidPackage, std::string(c::kDebugKey));
    package.android.jarsigner = b.android.jarsigner;
    JAGE_CHECK(has(check_error(package), "jarsigner signs a bundle only"));
    // the environment: the signer reads its password variables, every other run gets them empty
    b.android.store_password = {"STORE_PASS", ""};
    using Env = std::vector<std::pair<std::string, std::string>>;
    const Env base{{"JAGE_BUILD_SIGNING_KEY", ""}, {"JAVA_TOOL_OPTIONS", ""}, {"JDK_JAVA_OPTIONS", ""}, {"_JAVA_OPTIONS", ""}};
    JAGE_CHECK(c::detail::android_signer_environment(b, true) == base);
    Env without = base;
    without.insert(without.end(), {{"STORE_PASS", ""}, {"KEY_PASS", ""}});
    JAGE_CHECK(c::detail::android_signer_environment(b, false) == without);
}

JAGE_TEST(codesign, the_windows_timestamp_server_is_the_callers_and_the_signer_arguments_are_pinned) {
    const jage::test::TempDir tmp("codesign-windows");
    const std::string dir = tmp.path();
    c::Request q;
    q.path = file_in(dir, "JAGE.exe");
    q.kind = c::Kind::WindowsImage;
    q.identity = "thumbprint:0123456789abcdef0123456789abcdef01234567";
    JAGE_CHECK(has(check_error(q), "needs the RFC 3161 server of the certificate's vendor") && has(check_error(q), "JAGE_WINDOWS_TIMESTAMP_URL"));
    q.windows.timestamp_url = "ftp://timestamp.example";
    JAGE_CHECK(check_error(q) == "the timestamp server is an http or https address");
    q.windows.timestamp_url = "http://timestamp.example";
    std::string error;
    JAGE_CHECK(on_windows() || check_error(q) == "a Windows signature is made on Windows: sign it there");
    JAGE_CHECK((c::detail::windows_signer_arguments(q) ==
                std::vector<std::string>{"sign", "/sha1", "0123456789ABCDEF0123456789ABCDEF01234567", "/fd", "SHA256", "/tr", "http://timestamp.example", "/td", "SHA256", q.path}));
    q.windows.timestamp = false;
    JAGE_CHECK(check_error(q) == "a timestamp server was given for a signature without a timestamp");
    q.windows.timestamp_url.clear();
    JAGE_CHECK((c::detail::windows_signer_arguments(q) == std::vector<std::string>{"sign", "/sha1", "0123456789ABCDEF0123456789ABCDEF01234567", "/fd", "SHA256", q.path}));
    q.windows = {};
    q.identity = std::string(c::kDryRun);
    JAGE_CHECK((c::detail::windows_signer_arguments(q) == std::vector<std::string>{"sign", "/n", "JAGE dry run", "/fd", "SHA256", q.path}));
    q.windows.timestamp_url = "https://timestamp.example";
    JAGE_CHECK(check_error(q) == "a timestamp server was given for a signature without a timestamp");
    q.windows = {};
    q.identity = "artifact-signing:/k/metadata.json";
    JAGE_CHECK(check_error(q) == "a Windows signature takes thumbprint:<sha1> or dry-run");
    // trust_anchor is refused on release Windows requests, on non-Windows kinds and on non-Windows verify
    q.windows = {};
    q.identity = "thumbprint:0123456789abcdef0123456789abcdef01234567";
    q.windows.timestamp_url = "https://timestamp.example";
    q.windows.trust_anchor = {0x30, 0x00};
    JAGE_CHECK(has(check_error(q), "dry-run verification only"));
    c::Request apple_q;
    apple_q.path = q.path;
    apple_q.kind = c::Kind::AppleCode;
    apple_q.identity = std::string(c::kAdHoc);
    apple_q.windows.trust_anchor = {0x30, 0x00};
    JAGE_CHECK(check_error(apple_q) == "Apple code takes no windows options: trust_anchor");
    c::Report vr;
    JAGE_CHECK(!c::verify(q.path, c::Kind::AppleCode, vr, error, q.windows.trust_anchor) && error == "a trust anchor applies to Windows images only");
    if (!on_windows()) {
        q.windows = {};
        q.identity = std::string(c::kDryRun);
        q.windows.trust_anchor = {0x30, 0x00};
        JAGE_CHECK(sign_error(q) == "a Windows signature is made on Windows: sign it there");
        JAGE_CHECK(!c::verify(q.path, c::Kind::WindowsImage, vr, error, q.windows.trust_anchor) && has(error, "a Windows signature is verified on Windows"));
    }
}

// Bug: a rename changed the signers' names in the Windows case and not in the signed images: every host reads them here
JAGE_TEST(codesign, the_signed_fixtures_carry_the_names_the_windows_case_expects) {
    const std::initializer_list<std::pair<const char*, const char*>> signers = {
        {"signed.exe", "JAGE test signer"}, {"timestamped.exe", "JAGE test signer"}, {"nested.exe", "JAGE test signer"}, {"checked.exe", "JAGE checked signer"},
        {"revoked.exe", "JAGE revoked signer"}, {"other.exe", "JAGE other signer"}, {"anchor.cer", "JAGE test anchor"}, {"anchor.crl", "JAGE test anchor"}};
    for (const auto& [file, name] : signers) {
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(p::read_file(p::join(JAGE_AUTHENTICODE_FIXTURES, file), bytes));
        const bool held = has(std::string(bytes.begin(), bytes.end()), name);
        if (!held) std::printf("    %s does not carry %s: run make_fixtures.py\n", file, name);
        JAGE_CHECK(held);
    }
}

// The fixtures of fixtures/authenticode/make_fixtures.py: the test anchor reaches the verifier as an argument and enters no certificate store.
JAGE_TEST(codesign, a_windows_image_is_verified_through_the_systems_trust_api_without_signtool) {
    JAGE_CHECK(c::revocation_name(c::Revocation::NotChecked) == "not checked" && c::revocation_name(c::Revocation::Unknown) == "unknown");
    const std::string dir = JAGE_AUTHENTICODE_FIXTURES;
    std::vector<std::uint8_t> anchor, list;
    JAGE_CHECK(p::read_file(p::join(dir, "anchor.cer"), anchor) && !anchor.empty() && p::read_file(p::join(dir, "anchor.crl"), list) && !list.empty());
    const auto refusal = [&](const std::string& file, std::span<const std::uint8_t> root) {
        c::Report report;
        std::string error;
        JAGE_CHECK(!c::verify(file, c::Kind::WindowsImage, report, error, root) && report.signer.empty() && report.steps.empty());
        std::printf("    refused: %s (revocation %s)\n", error.c_str(), std::string(c::revocation_name(report.revocation)).c_str());
        return error;
    };
    const auto accepted = [&](const std::string& file, std::span<const std::uint8_t> root) {
        c::Report report;
        std::string error;
        const bool ok = c::verify(file, c::Kind::WindowsImage, report, error, root);
        if (!ok) std::printf("    %s\n", error.c_str());
        JAGE_CHECK(ok && report.mode == c::Mode::Release && report.steps == std::vector<std::string>{"verify " + file});
        std::printf("    %s: signer %s, issuer %s, key %s, digest %s, timestamped %d, revocation %s %s\n", file.c_str(), report.signer.c_str(), report.issuer.c_str(), report.key.c_str(),
                    report.digest.c_str(), report.timestamped ? 1 : 0, std::string(c::revocation_name(report.revocation)).c_str(), report.revocation_reason.c_str());
        return report;
    };
    const std::string plain = p::join(dir, "signed.exe"), stamped = p::join(dir, "timestamped.exe");
    if (!on_windows()) {
        JAGE_CHECK(refusal(plain, anchor) == "a Windows signature is verified on Windows: verify " + plain + " there");
        return;
    }
    // no Windows SDK and no PATH: signtool is out of reach
    const Variable no_sdk("ProgramFiles(x86)", p::join(dir, "no-windows-sdk")), no_path("PATH", p::join(dir, "no-path"));
    const std::string digest = "08A1A5C0F38F262DCE4D2ED39768AD0A802CC2BA4D560DAF1256C007BB47831E";
    // the nested second signature of another signer changes nothing: the primary one is verified and reported
    for (const std::string& file : {plain, stamped, p::join(dir, "nested.exe")}) {
        const c::Report report = accepted(file, anchor);
        JAGE_CHECK(report.signer == "JAGE test signer" && report.issuer == "JAGE test anchor" && report.digest == digest);
        JAGE_CHECK(report.key == "e3d035d31a6189957b924f2f72e5c792f0e4e6ac9ab87bf742314b99ac32183d" && report.timestamped == (file == stamped));
        JAGE_CHECK(report.revocation == c::Revocation::Unknown && report.revocation_reason == "no revocation answer: 0x80092012 (CRYPT_E_NO_REVOCATION_CHECK)");
    }
    // revocation is judged at the present: revoked after its timestamp's time is revoked
    ListServer lists;
    JAGE_CHECK(lists.start(list));
    const c::Report checked = accepted(p::join(dir, "checked.exe"), anchor);
    JAGE_CHECK(checked.signer == "JAGE checked signer" && checked.timestamped && checked.revocation == c::Revocation::Good && checked.revocation_reason.empty());
    const std::string revoked = p::join(dir, "revoked.exe");
    c::Report revoked_report;
    std::string error;
    JAGE_CHECK(!c::verify(revoked, c::Kind::WindowsImage, revoked_report, error, anchor) && revoked_report.signer.empty());
    std::printf("    refused: %s (revocation %s; %d lists served)\n", error.c_str(), std::string(c::revocation_name(revoked_report.revocation)).c_str(), lists.served());
    JAGE_CHECK(error == revoked + ": a certificate in the chain of its signer JAGE revoked signer is revoked" && revoked_report.revocation == c::Revocation::Revoked);
    // the system's roots never hold the test anchor, and the signature carries the leaf alone
    c::Report by_system;
    JAGE_CHECK(!c::verify(plain, c::Kind::WindowsImage, by_system, error));
    std::printf("    without the anchor: %s\n", error.c_str());
    JAGE_CHECK(error == plain + " fails its Authenticode check: WinVerifyTrust answered 0x800B010A (CERT_E_CHAINING)");
    const jage::test::TempDir tmp("codesign-authenticode");
    std::vector<std::uint8_t> bytes;
    const std::string tampered = p::join(tmp.path(), "tampered.exe");
    JAGE_CHECK(p::read_file(stamped, bytes) && bytes.size() > 0x201);
    bytes[0x201] ^= 0x01;
    JAGE_CHECK(p::write_file(tampered, bytes));
    JAGE_CHECK(refusal(tampered, anchor) == tampered + " fails its Authenticode check: WinVerifyTrust answered 0x80096010 (TRUST_E_BAD_DIGEST)");
    const std::string unsigned_exe = p::join(dir, "unsigned.exe"), other = p::join(dir, "other.exe"), badstamp = p::join(dir, "badstamp.exe"), sha1 = p::join(dir, "sha1.exe");
    JAGE_CHECK(refusal(unsigned_exe, anchor) == unsigned_exe + " fails its Authenticode check: WinVerifyTrust answered 0x800B0100 (TRUST_E_NOSIGNATURE)");
    JAGE_CHECK(has(refusal(other, anchor), other + ": its signer JAGE other signer does not chain to the given trust anchor: 0x"));
    // a timestamp token over another signature's imprint is WinVerifyTrust's refusal, never an untimestamped pass
    JAGE_CHECK(refusal(badstamp, anchor) == badstamp + " fails its Authenticode check: WinVerifyTrust answered 0x80090002 (NTE_BAD_HASH)");
    JAGE_CHECK(refusal(sha1, anchor) == sha1 + ": its Authenticode hash is of algorithm 1.3.14.3.2.26; JAGE takes SHA-256, SHA-384 or SHA-512");
    // the production path: the system's roots, no anchor; an embedded signature passes, a catalog's is never taken
    std::string root;
    JAGE_CHECK(p::get_env("SystemRoot", root));
    const c::Report system = accepted(p::join(root, "explorer.exe"), {});
    JAGE_CHECK(!system.signer.empty() && !system.issuer.empty() && system.key.size() == 64 && system.digest.size() >= 64 && system.revocation != c::Revocation::Revoked);
    const std::string catalog_only = p::join(root, "System32/whoami.exe");
    JAGE_CHECK(refusal(catalog_only, {}) == catalog_only + " fails its Authenticode check: WinVerifyTrust answered 0x800B0100 (TRUST_E_NOSIGNATURE)");
}

// A client compares the signer's key: the SHA-256 of the leaf's SubjectPublicKeyInfo, as `openssl pkey -pubin -outform der | shasum -a 256` gives it.
JAGE_TEST(codesign, the_key_of_a_certificate_is_the_sha256_of_its_subject_public_key_info) {
    const std::string hex =
        "308201523081f9a003020102020107300a06082a8648ce3d04030230193117301506035504030c0e4a414745206b65792070726f6265301e170d3236313230373030313133365a170d333631323034303031313336"
        "5a30193117301506035504030c0e4a414745206b65792070726f62653059301306072a8648ce3d020106082a8648ce3d030107034200047fafb4281734492adb7761d475c5f9dbb4718a20f00849807cc5848c736e"
        "85f1d305932e866e0b6b5f170c6d339e5a7733fc5edf4ec8f2895ecd79303dad550ba3323030301d0603551d0e0416041408bd3fdedeff136e56bc4a43ded0d6a8e82d03da300f0603551d130101ff040530030101"
        "ff300a06082a8648ce3d0403020348003045022100a1f3830f7357079391c956af3e594b10790bee96533dd3ae73e49d88098413eb0220268db1bb678f2bd7dc45ec4699723dc693a95a25b7cc802ef17afcc2de3b"
        "cfc9";
    std::vector<std::uint8_t> der;
    const auto nibble = [](char ch) { return ch <= '9' ? ch - '0' : ch - 'a' + 10; };
    for (std::size_t k = 0; k + 1 < hex.size(); k += 2) der.push_back(static_cast<std::uint8_t>(nibble(hex[k]) * 16 + nibble(hex[k + 1])));
    JAGE_CHECK(c::detail::public_key_sha256(der) == "7b68f1c54e246cbd2323c850177adb4e7d4ee591db2bf6e38dd1150149edae83");
    der.resize(100);
    JAGE_CHECK(c::detail::public_key_sha256(der).empty() && c::detail::public_key_sha256({}).empty());
}

// The Windows dry run end to end with an in-memory trust anchor: signed and verified without writing any root store.
JAGE_TEST(codesign, the_windows_dry_run_signs_and_verifies_with_the_jobs_certificate) {
#if !defined(_WIN32)
    return;
#else
    if (!on_windows()) return;
    std::vector<c::Report> ids;
    std::string error;
    JAGE_CHECK(c::identities(c::Kind::WindowsImage, ids, error));
    const auto dry = std::find_if(ids.begin(), ids.end(), [](const c::Report& r) { return r.signer == "JAGE dry run"; });
    if (dry == ids.end()) {
        std::printf("    skipped: no certificate of subject CN=JAGE dry run in Cert:\\CurrentUser\\My (manual 28, \"Platform signatures\")\n");
        return;
    }
    const std::vector<std::string> user_roots_before = root_store_thumbprints(CERT_SYSTEM_STORE_CURRENT_USER);
    const std::vector<std::string> machine_roots_before = root_store_thumbprints(CERT_SYSTEM_STORE_LOCAL_MACHINE);
    std::vector<std::uint8_t> anchor;
    std::string thumbprint;
    JAGE_CHECK(read_user_my_cert_der("JAGE dry run", anchor, thumbprint) && !anchor.empty());
    const bool in_root_store = std::binary_search(user_roots_before.begin(), user_roots_before.end(), thumbprint) ||
                               std::binary_search(machine_roots_before.begin(), machine_roots_before.end(), thumbprint);
    const jage::test::TempDir tmp("codesign-windows-dry-run");
    const std::string exe = p::join(tmp.path(), "probe.exe");
    std::string root;
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(p::get_env("SystemRoot", root) && p::read_file(p::join(root, "System32/whoami.exe"), bytes) && p::write_file(exe, bytes));
    c::Request q;
    q.path = exe;
    q.kind = c::Kind::WindowsImage;
    q.identity = std::string(c::kDryRun);
    q.windows.trust_anchor = anchor;
    c::Report report;
    const bool signed_ok = c::sign(q, report, error);
    if (!signed_ok) std::printf("    %s\n", error.c_str());
    JAGE_CHECK((signed_ok && report.mode == c::Mode::DryRun && report.steps == std::vector<std::string>{"sign " + exe, "verify " + exe} && !report.timestamped));
    JAGE_CHECK(report.signer == "JAGE dry run" && report.issuer == "JAGE dry run" && report.key == dry->key && report.digest.size() == 64);
    JAGE_CHECK(report.revocation == c::Revocation::Unknown && report.revocation_reason == "the signer's certificate is its own root, which no list revokes");
    c::Report verified;
    JAGE_CHECK(c::verify(exe, c::Kind::WindowsImage, verified, error, anchor) && verified.signer == "JAGE dry run" && verified.key == dry->key && verified.digest == report.digest);
    std::vector<std::uint8_t> wrong_anchor;
    JAGE_CHECK(p::read_file(p::join(JAGE_AUTHENTICODE_FIXTURES, "anchor.cer"), wrong_anchor) && !wrong_anchor.empty());
    c::Report wrong_report;
    JAGE_CHECK(!c::verify(exe, c::Kind::WindowsImage, wrong_report, error, wrong_anchor) && has(error, "does not chain to the given trust anchor"));
    if (!in_root_store) {
        c::Report system_report;
        JAGE_CHECK(!c::verify(exe, c::Kind::WindowsImage, system_report, error) && has(error, "CERT_E_UNTRUSTEDROOT"));
    }
    JAGE_CHECK(root_store_thumbprints(CERT_SYSTEM_STORE_CURRENT_USER) == user_roots_before);
    JAGE_CHECK(root_store_thumbprints(CERT_SYSTEM_STORE_LOCAL_MACHINE) == machine_roots_before);
    std::printf("    signed %s with trust anchor (in_root_store=%d, stores unchanged): signer %s, issuer %s, key %s, revocation %s\n",
                exe.c_str(), in_root_store ? 1 : 0, report.signer.c_str(), report.issuer.c_str(), report.key.c_str(),
                std::string(c::revocation_name(report.revocation)).c_str());
#endif
}

// A tool that outlives its limit is stopped and named; the limit grows with the artefact it reads.
JAGE_TEST(codesign, a_tool_that_outlives_its_limit_is_stopped) {
    JAGE_CHECK(c::detail::tool_seconds(0) == 300 && c::detail::tool_seconds(800ull << 20) == 400 && c::detail::tool_seconds(~0ull) == 300 + 86400);
    if (on_windows()) return;
    const jage::test::TempDir tmp("codesign-limit");
    const std::string sleeper = script(tmp.path(), "sleeper", "echo waiting for a person\nsleep 30\n");
    c::detail::ToolRun run;
    std::string error;
    JAGE_CHECK(!c::detail::start("stand-in", sleeper, {}, run, error, 1) && has(error, "stand-in did not end within 1 s and was stopped, its last line: waiting for a person; a locked keychain"));
}

JAGE_TEST(codesign, the_debug_key_is_made_once_outside_the_output_folder) {
    if (on_windows()) return;
    const jage::test::TempDir tmp("codesign-debug-key");
    const std::string dir = tmp.path(), keys = p::join(dir, "keys/debug.keystore"), calls = p::join(dir, "keytool-calls.txt");
    const Variable keystore_home("JAGE_ANDROID_DEBUG_KEYSTORE", keys);
    c::Request q = android_request(dir, c::Kind::AndroidPackage, std::string(c::kDebugKey));
    // keytool records its call and writes the keystore after -keystore; java writes the file after --out
    q.android.keytool = script(dir, "keytool", "echo \"$1\" >> '" + calls + "'\nwhile [ $# -gt 0 ]; do if [ \"$1\" = -keystore ]; then echo key > \"$2\"; fi; shift; done\n");
    q.android.java = script(dir, "java", "while [ $# -gt 0 ]; do if [ \"$1\" = --out ]; then echo signed > \"$2\"; fi; shift; done\n");
    for (int round = 0; round < 2; ++round) {
        c::Report report;
        std::string error;
        const bool ok = c::sign(q, report, error);
        if (!ok) std::printf("    %s\n", error.c_str());
        JAGE_CHECK(ok && report.mode == c::Mode::Local && report.skipped.empty() && report.signer == "debug key" && report.schemes == 0b110 && p::exists(q.out));
        JAGE_CHECK(report.steps.size() == (round == 0 ? 2u : 1u) && report.steps.back() == "sign " + q.out && (round != 0 || report.steps[0] == "debug-key " + keys));
    }
    std::string recorded;
    JAGE_CHECK(p::read_text(calls, recorded) && recorded == "-genkeypair\n" && p::exists(keys));
    // a signer that fails leaves no half-written output
    q.android.java = script(dir, "java-fails", "echo partial > \"$(eval echo \\${$(($#-1))})\"\necho 'apksigner: the key does not open' >&2\nexit 1\n");
    const std::string error = sign_error(q);
    JAGE_CHECK(has(error, "apksigner sign failed with exit code 1:") && has(error, "the key does not open") && !p::exists(q.out));
}

JAGE_TEST(codesign, a_secret_reaches_no_log_line) {
    if (on_windows()) return;
    const jage::test::TempDir tmp("codesign-secret");
    const std::string dir = tmp.path();
    const std::string env_marker = "env-marker-7f3a9c", file_marker = "file-marker-41d2e8";
    const std::string pw = file_in(dir, "key-password.txt", file_marker + "\n"), keystore = file_in(dir, "release.p12"), seen = p::join(dir, "arguments.txt");
    JAGE_CHECK(p::set_owner_only(pw));
    const std::string ok_java = script(dir, "java-ok", "echo \"$@\" > '" + seen + "'\nwhile [ $# -gt 0 ]; do if [ \"$1\" = --out ]; then echo signed > \"$2\"; fi; shift; done\n");
    const std::string bad_java = script(dir, "java-bad", "echo \"$@\" > '" + seen + "'\necho \"$@\"\necho \"$@\" >&2\nexit 1\n");
    const std::pair<std::string, std::string> environment[] = {{"JAGE_TEST_STORE_SECRET", env_marker}};
    for (const char* kind : {"package", "bundle"}) {
        for (const std::string& java : {ok_java, bad_java}) {
            const std::string in = file_in(dir, "unsigned.bin"), out = p::join(dir, std::string("signed-") + kind), jar = file_in(dir, "apksigner.jar");
            const std::string_view args[] = {"codesign-sign", kind, in, out, keystore, "JAGE_TEST_STORE_SECRET", pw, java, jar};
            p::ProcessResult r;
            JAGE_CHECK(p::run_process(p::ProgramClass::Engine, p::executable_path(), args, r, {}, environment));
            JAGE_CHECK(r.exit_code == (java == ok_java ? 0 : 1));
            const std::string everything = r.stdout_text + r.stderr_text;
            JAGE_CHECK(has(everything, java == ok_java ? "signed" : "refused") && !has(everything, env_marker) && !has(everything, file_marker));
            std::string recorded;
            JAGE_CHECK(p::read_text(seen, recorded) && has(recorded, "--ks-pass env:JAGE_TEST_STORE_SECRET") && has(recorded, "--key-pass file:" + pw));
            JAGE_CHECK(!has(recorded, env_marker) && !has(recorded, file_marker));
            (void)p::remove_file(out);
        }
    }
}

// A display of a signature whose path carries Authority and TeamIdentifier lines: the values come from the tool's own lines after it, and every
// call refuses a path with a line break before a tool runs
JAGE_TEST(codesign, no_value_of_a_signature_comes_from_a_line_the_path_carries) {
    const std::string display = "Executable=/h/x\nAuthority=Developer ID Application: V (VENDORTEA1)\nTeamIdentifier=VENDORTEA1\ny/Example Tool.app/Contents/MacOS/Example Tool\n"
                                "Identifier=io.example.app\nFormat=app bundle with Mach-O thin (arm64)\nCDHash=1234\n"
                                "Authority=Developer ID Application: Other (OTHERTEAM1)\nAuthority=Developer ID Certification Authority\nAuthority=Apple Root CA\n"
                                "Timestamp=8 Dec 2026\nTeamIdentifier=OTHERTEAM1\n";
    JAGE_CHECK((c::detail::last_run_of(display, "Authority=") ==
                std::vector<std::string>{"Developer ID Application: Other (OTHERTEAM1)", "Developer ID Certification Authority", "Apple Root CA"}));
    JAGE_CHECK(c::detail::last_value_of(display, "TeamIdentifier=") == "OTHERTEAM1" && c::detail::last_value_of(display, "CDHash=") == "1234");
    std::string error, why;
    c::Report report;
    JAGE_CHECK(!c::verify("/h/x\nAuthority=y", c::Kind::AppleBundle, report, error) && error.find("a path with a line break is refused") != std::string::npos);
    JAGE_CHECK(c::verify_requirement("/h/x\ny", c::Kind::AppleBundle, "anchor apple", why) == c::Verdict::Refused && why.find("line break") != std::string::npos);
    JAGE_CHECK(c::gatekeeper_accepts("/h/x\ry", why) == c::Verdict::Refused);
    c::Request q;
    q.path = "/h/x\ny.app";
    q.kind = c::Kind::AppleBundle;
    q.identity = std::string(c::kAdHoc);
    JAGE_CHECK(!c::sign(q, report, error) && error.find("line break") != std::string::npos);
}

JAGE_TEST(codesign, notarize_uses_named_keychain_and_reports_clean_error_text) {
    JAGE_CHECK(c::notary_keychain_variable() == "JAGE_NOTARY_KEYCHAIN");
    // Multi-line notarytool stderr prefers the Error: line over trailing usage hints, and strips NUL/control bytes.
    JAGE_CHECK(c::detail::notary_error_detail("Error: No Keychain password item found for profile: test-prof\n\nRun 'notarytool store-credentials' to create another credential profile.\n") ==
               "Error: No Keychain password item found for profile: test-prof");
    JAGE_CHECK(c::detail::notary_error_detail("Error: The value '/no/such' is invalid for '--keychain <keychain>'.\nHelp: pass path\nUsage: notarytool submit\n  See 'notarytool submit --help'.\n") ==
               "Error: The value '/no/such' is invalid for '--keychain <keychain>'.");
    std::string raw_with_nuls = "Error: keychain";
    raw_with_nuls.push_back('\0');
    raw_with_nuls.push_back('\0');
    raw_with_nuls += "Locked";
    raw_with_nuls.push_back('\x01');
    raw_with_nuls.push_back('\x1b');
    raw_with_nuls += "(default)\n";
    const std::string cleaned = c::detail::notary_error_detail(raw_with_nuls);
    JAGE_CHECK(cleaned == "Error: keychainLocked(default)" && cleaned.find('\0') == std::string::npos);
    if (!on_mac()) return;
    const jage::test::TempDir tmp("codesign-notary-kc");
    const std::string dir = tmp.path();
    const std::string app = p::join(dir, "Probe.app");
    JAGE_CHECK(p::create_directories(p::join(app, "Contents")) && p::write_text(p::join(app, "Contents/Info.plist"), "<plist/>"));
    const std::string absent = p::join(dir, "absent.keychain-db");
    c::Report report;
    std::string error;
    JAGE_CHECK(!c::notarize(app, c::kDryRun, report, error, absent) && error == "no notary keychain file at " + absent);
    const std::string kc = p::join(dir, "test-notary.keychain-db");
    struct KeychainGuard {
        std::string path;
        bool created = false;
        ~KeychainGuard() {
            if (!created) return;
            p::ProcessResult del_r;
            const std::string_view del_kc[] = {"delete-keychain", path};
            (void)p::run_process(p::ProgramClass::Toolchain, "/usr/bin/security", del_kc, del_r);
        }
    } kc_guard{kc, false};
    p::ProcessResult sr;
    const std::string_view create_kc[] = {"create-keychain", "-p", "jage-test-pw", kc};
    const std::string_view unlock_kc[] = {"unlock-keychain", "-p", "jage-test-pw", kc};
    const bool created = p::run_process(p::ProgramClass::Toolchain, "/usr/bin/security", create_kc, sr) && sr.exit_code == 0;
    kc_guard.created = created;
    JAGE_CHECK(created);
    JAGE_CHECK(p::run_process(p::ProgramClass::Toolchain, "/usr/bin/security", unlock_kc, sr) && sr.exit_code == 0);
    JAGE_CHECK(c::notarize(app, c::kDryRun, report, error, kc) && report.mode == c::Mode::DryRun);
    const auto has_control = [](const std::string& s) {
        return std::any_of(s.begin(), s.end(), [](char ch) { const auto u = static_cast<unsigned char>(ch); return u < 0x20 || u == 0x7f; });
    };
    // Unlocked custom keychain bypasses a locked default keychain and reports the missing profile on its Error: line.
    JAGE_CHECK(!c::notarize(app, "jage-test-missing-profile", report, error, kc));
    JAGE_CHECK(has(error, "notarytool did not submit") && has(error, "Error:") && has(error, "jage-test-missing-profile") && !has_control(error));
}
