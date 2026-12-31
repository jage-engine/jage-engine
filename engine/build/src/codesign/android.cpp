// Android signatures: apksigner of the build tools under the exporter's JDK, the debug key made once by keytool (manual 28, "Platform signatures").
#include "internal.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"

namespace jage::build::codesign::detail {
namespace {

constexpr std::string_view kDebugPassword = "android";  // the SDK's debug keystore convention, no secret
constexpr std::string_view kDebugAlias = "androiddebugkey";
constexpr int kFirstSchemeV2Sdk = 24;

bool keystore_identity(const Request& q) { return q.identity != kDebugKey; }
std::string keystore_file(const Request& q) { return q.identity.substr(std::string_view("keystore:").size()); }

// A password's source as check names it: a variable that is set, a file that only its owner reads.
bool check_source(const SecretSource& s, std::string_view whose, std::string& error) {
    std::string ignored;
    if (!s.env.empty() && !platform::get_env(s.env, ignored)) { error = "the environment variable " + s.env + " of " + std::string(whose) + " is not set"; return false; }
    if (!s.file.empty()) {
        if (!platform::exists(s.file)) { error = "no password file at " + s.file; return false; }
        if (!platform::is_owner_only(s.file)) {
            error = "the password file " + s.file;
            if (platform::is_link(s.file)) {
                error += " is a link: name the file it points to";
            } else if (on("windows")) {
                // the account by its SID, the same text in cmd and PowerShell; the explicit entries go first, the owner last since setting it needs full control
                const std::string sid = "*" + platform::process_user_sid();
                error += " can be read by other accounts or is not this user's own\nas the user that runs jage, run in cmd or PowerShell:\n  icacls \"" + s.file + "\" /reset\n  icacls \"" + s.file +
                         "\" /inheritance:r /grant:r \"" + sid + ":F\"\n  icacls \"" + s.file + "\" /setowner \"" + sid + "\"";
            } else {
                error += " can be read by other users or is not this user's own\nas its owner run:\n  chmod 600 \"" + s.file + "\"" + (on("macos") ? "\n  chmod -N \"" + s.file + "\"" : std::string());
            }
            return false;
        }
    }
    return true;
}

std::string password_argument(const SecretSource& s) { return !s.env.empty() ? "env:" + s.env : "file:" + s.file; }

// The debug keystore: JAGE_ANDROID_DEBUG_KEYSTORE, else <home>/.android/debug.keystore.
bool debug_keystore(std::string& keystore, std::string& error) {
    if (platform::get_env("JAGE_ANDROID_DEBUG_KEYSTORE", keystore) && !keystore.empty()) return true;
    std::string home;
    if (!platform::get_env(on("windows") ? "USERPROFILE" : "HOME", home) || home.empty()) {
        error = "no user home for the Android debug key: set JAGE_ANDROID_DEBUG_KEYSTORE to a keystore file";
        return false;
    }
    keystore = platform::join(platform::join(home, ".android"), std::string(kAndroidDebugKeystore));
    return true;
}

bool tool_file(const std::string& path, std::string& error) {
    if (!path.empty() && platform::exists(path)) return true;
    error = "an Android signature needs a JDK's java and the build tools' lib/apksigner.jar: no " + (path.empty() ? std::string("path given") : path);
    return false;
}

std::string password_option(std::string_view option, const SecretSource& s) { return !s.env.empty() ? std::string(option) + ":env" : std::string(option) + ":file"; }
std::string password_operand(const SecretSource& s) { return !s.env.empty() ? s.env : s.file; }

}  // namespace

bool check_android_identity(const Request& q, std::string& error) {
    const AndroidOptions& a = q.android;
    if (!keystore_identity(q)) {
        if (!a.key_alias.empty() || !(a.store_password == SecretSource{}) || !(a.key_password == SecretSource{})) { error = "the debug key takes no alias and no password source"; return false; }
    } else {
        const std::string keystore = keystore_file(q);
        if (!platform::exists(keystore)) { error = "no keystore at " + keystore; return false; }
        if (a.store_password.env.empty() == a.store_password.file.empty()) {
            error = "the keystore's password comes from one source, an environment variable or a file, never from the command line";
            return false;
        }
        if (!a.key_password.env.empty() && !a.key_password.file.empty()) { error = "the key's password comes from one source, an environment variable or a file"; return false; }
        if (!check_source(a.store_password, "the keystore's password", error) || !check_source(a.key_password, "the key's password", error)) return false;
    }
    return true;
}

bool check_android(const Request& q, std::string& error) {
    const AndroidOptions& a = q.android;
    if (a.min_sdk <= 0) { error = "an Android signature needs the package's minimum SDK"; return false; }
    if (q.kind == Kind::AndroidPackage && a.min_sdk < kFirstSchemeV2Sdk) {
        error = "minimum SDK " + std::to_string(a.min_sdk) +
                ": a package for devices before API 24 needs the JAR signature beside scheme v2, which the engine writes for bundles only; the engine's Android players start at API 30";
        return false;
    }
    if (!a.jarsigner.empty()) {
        if (q.kind != Kind::AndroidBundle) { error = "jarsigner signs a bundle only: an Android package takes apksigner's scheme v2 and v3"; return false; }
        if (!platform::exists(a.jarsigner)) { error = "the jarsigner signer needs the JDK's jarsigner: no " + a.jarsigner; return false; }
        if (keystore_identity(q) && a.key_alias.empty()) { error = "jarsigner names the key by its alias: pass --key-alias"; return false; }
    } else if (!tool_file(a.java, error) || !tool_file(a.apksigner_jar, error)) {
        return false;
    }
    if (!keystore_identity(q)) {
        std::string keystore;
        if (!debug_keystore(keystore, error)) return false;
        const platform::EngineRootAccess debug_key(platform::EngineRoot::AndroidKeystore, platform::parent_path(keystore));
        if (!platform::exists(keystore) && (a.keytool.empty() || !platform::exists(a.keytool))) {
            error = "the Android debug key is made by a JDK's keytool: no " + (a.keytool.empty() ? std::string("path given") : a.keytool);
            return false;
        }
    }
    return true;
}

std::vector<std::string> android_signer_arguments(const Request& q, std::string_view keystore) {
    const AndroidOptions& a = q.android;
    const bool debug = !keystore_identity(q);
    const std::uint8_t schemes = android_schemes(q.kind, a.min_sdk);
    const auto flag = [&](int scheme) { return (schemes & (1u << (scheme - 1))) != 0 ? std::string("true") : std::string("false"); };
    std::vector<std::string> args{"-jar", a.apksigner_jar, "sign", "--ks", std::string(keystore)};
    if (debug) args.insert(args.end(), {"--ks-key-alias", std::string(kDebugAlias)});
    else if (!a.key_alias.empty()) args.insert(args.end(), {"--ks-key-alias", a.key_alias});
    args.insert(args.end(), {"--ks-pass", debug ? "pass:" + std::string(kDebugPassword) : password_argument(a.store_password)});
    if (!debug && !(a.key_password == SecretSource{})) args.insert(args.end(), {"--key-pass", password_argument(a.key_password)});
    args.insert(args.end(), {"--min-sdk-version", std::to_string(a.min_sdk), "--v1-signing-enabled", flag(1), "--v2-signing-enabled", flag(2), "--v3-signing-enabled", flag(3),
                             "--v4-signing-enabled", "false", "--out", operand(q.out), operand(q.path)});
    return args;
}

std::vector<std::string> android_jarsigner_arguments(const Request& q, std::string_view keystore) {
    const AndroidOptions& a = q.android;
    const bool debug = !keystore_identity(q);
    std::vector<std::string> args{"-J-Duser.language=en", "-J-Duser.region=US", "-keystore", std::string(keystore)};
    if (debug) args.insert(args.end(), {"-storepass", std::string(kDebugPassword)});
    else args.insert(args.end(), {password_option("-storepass", a.store_password), password_operand(a.store_password)});
    if (!debug && !(a.key_password == SecretSource{})) args.insert(args.end(), {password_option("-keypass", a.key_password), password_operand(a.key_password)});
    args.insert(args.end(), {"-signedjar", operand(q.out), operand(q.path), debug ? std::string(kDebugAlias) : a.key_alias});
    return args;
}

std::vector<std::pair<std::string, std::string>> android_signer_environment(const Request& q, bool reads_passwords) {
    std::vector<std::pair<std::string, std::string>> env{{"JAGE_BUILD_SIGNING_KEY", ""}, {"JAVA_TOOL_OPTIONS", ""}, {"JDK_JAVA_OPTIONS", ""}, {"_JAVA_OPTIONS", ""}};
    if (reads_passwords) return env;
    for (const SecretSource* s : {&q.android.store_password, &q.android.key_password})
        if (!s->env.empty()) env.emplace_back(s->env, "");
    return env;
}

bool sign_android(const Request& q, Report& report, std::string& error) {
    const bool debug = !keystore_identity(q);
    report.mode = debug ? Mode::Local : Mode::Release;
    std::string keystore = debug ? std::string() : keystore_file(q);
    if (debug) {
        if (!debug_keystore(keystore, error)) return false;
        const platform::EngineRootAccess debug_key(platform::EngineRoot::AndroidKeystore, platform::parent_path(keystore));
        const std::string parent(platform::parent_path(keystore));
        if (!platform::exists(keystore) && !parent.empty() && !platform::create_directories(parent)) { error = "cannot create the Android debug keystore directory " + parent; return false; }
        if (!platform::exists(keystore)) {
            const std::vector<std::string> make{"-genkeypair", "-noprompt", "-keystore", keystore, "-storetype", "PKCS12", "-alias", std::string(kDebugAlias), "-keyalg", "RSA", "-keysize", "2048",
                                                "-validity", "10000", "-dname", "CN=Android Debug,O=Android,C=US", "-storepass", std::string(kDebugPassword), "-keypass", std::string(kDebugPassword)};
            ToolRun r;
            if (!run("keytool", q.android.keytool, make, r, error, kToolSeconds, android_signer_environment(q, false))) return false;
            report.steps.push_back("debug-key " + keystore);
        }
        report.signer = "debug key";
    } else {
        report.signer = "keystore " + std::string(platform::file_name(keystore)) + (q.android.key_alias.empty() ? std::string() : ", alias " + q.android.key_alias);
    }
    ToolRun r;
    const bool jarsigner = !q.android.jarsigner.empty();
    const std::vector<std::string> args = jarsigner ? android_jarsigner_arguments(q, keystore) : android_signer_arguments(q, keystore);
    const std::string tool = jarsigner ? "jarsigner" : "apksigner sign";
    if (!run(tool, jarsigner ? q.android.jarsigner : q.android.java, args, r, error, tool_seconds(artefact_bytes(q.path)), android_signer_environment(q, true))) {
        (void)platform::remove_file(q.out);
        return false;
    }
    if (!platform::exists(q.out)) { error = (jarsigner ? "jarsigner" : "apksigner") + std::string(" wrote no ") + q.out; return false; }
    report.schemes = android_schemes(q.kind, q.android.min_sdk);
    report.steps.push_back("sign " + q.out);
    return true;
}

bool android_identities(std::vector<Report>& out, std::string& error) {
    std::string keystore;
    if (!debug_keystore(keystore, error)) return false;
    const platform::EngineRootAccess debug_key(platform::EngineRoot::AndroidKeystore, platform::parent_path(keystore));
    Report id;
    id.mode = Mode::Local;
    id.signer = "debug key";
    id.steps.push_back(keystore + (platform::exists(keystore) ? ", present" : ", made at the first build"));
    out.push_back(std::move(id));
    return true;
}

}  // namespace jage::build::codesign::detail
