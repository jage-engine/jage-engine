// Key material named on a command line (manual 04, "Secrets on the command line").
#include "jage/platform/secret.hpp"

#include <algorithm>
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"

namespace jage::platform {
namespace {

constexpr std::string_view kEnv = "env:";
constexpr std::string_view kFile = "file:";

// The engine's variables that hold a secret; JAGE_PACK_KEY_<NAME> and the variables env: sources named are added below.
constexpr std::string_view kSecretVariables[] = {"BUTLER_API_KEY",          "JAGE_ADMIN_TOKEN",
                                                 "JAGE_ACCOUNT_PASSWORD",   "JAGE_BUILD_SIGNING_KEY", "JAGE_CACHE_TLS_PASSWORD",       "JAGE_CACHE_TOKEN",
                                                 "JAGE_CONTROL_TOKEN",      "JAGE_EXPORT_SIGNING_KEY", "JAGE_FEED_TLS_PASSWORD",
                                                 "JAGE_INSTANCE_CREDENTIAL", "JAGE_PACKAGE_SIGNING_KEY", "JAGE_S3_ACCESS_KEY",
                                                 "JAGE_S3_SECRET_KEY",      "JAGE_S3_SESSION_TOKEN",  "JAGE_TOKEN_KEY",
                                                 "JAGE_REPORT_ADMIN_TOKEN", "JAGE_ZONE_PEER_TOKEN",   "JAGE_ZONE_REPORT_TOKEN",
                                                 "JAGE_FEED_TOKEN"};  // the last one is read by the feed install script alone

std::mutex& named_lock() {
    static std::mutex m;
    return m;
}
std::vector<std::string>& named_variables() {
    static std::vector<std::string> names;
    return names;
}

bool blank(char c) noexcept { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }

// White space cut on both sides; the bytes the cut leaves behind are zeroed.
void cut_blanks(std::string& s) {
    std::size_t first = 0, end = s.size();
    while (first < end && blank(s[first])) ++first;
    while (end > first && blank(s[end - 1])) --end;
    if (first == 0 && end == s.size()) return;
    std::string kept(s, first, end - first);
    wipe(s);
    s.assign(kept);
    wipe(kept);
}

// The commands that make a file a key file, for the file at <path>; the remedy never names the path itself.
std::string open_remedy() {
#if defined(_WIN32)
    // the account by its SID, the same text in cmd and PowerShell; the explicit entries go first, the owner last since setting it needs full control
    const std::string sid = "*" + process_user_sid();
    return " can be read or changed by other accounts\nas the user that runs jage, with <path> that file, run in cmd or PowerShell:\n"
           "  icacls \"<path>\" /reset\n  icacls \"<path>\" /inheritance:r /grant:r \"" + sid + ":F\"\n  icacls \"<path>\" /setowner \"" + sid + "\"";
#elif defined(__APPLE__)
    return " can be read or changed by other users\nas its owner, with <path> that file, run:\n  chmod 600 \"<path>\"\n  chmod -N \"<path>\"";
#else
    return " can be read or changed by other users\nas its owner, with <path> that file, run:\n  chmod 600 \"<path>\"";
#endif
}

// Another account's file: whose it is, whose it must be, and how it becomes that.
std::string owner_remedy(const KeyFileCheck& c) {
#if defined(_WIN32)
    return " belongs to " + c.owner + " and jage runs as " + c.user + open_remedy().substr(open_remedy().find('\n'));
#else
    return " belongs to user " + c.owner + " and jage runs as user " + c.user + "\nas root, with <path> that file, run:\n  chown " + c.user + " \"<path>\"\n  chmod 600 \"<path>\"";
#endif
}

// `where` says which path without repeating it: "the path after file:" or "the path given".
bool material(const std::string& who, std::string_view where, const std::string& path, std::uint64_t max_bytes, std::vector<std::uint8_t>& out, std::string& error) {
    wipe(out);
    const std::string at(where);
    const KeyFileCheck c = check_key_file(path);
    switch (c.fault) {
        case KeyFileFault::Missing: error = who + ": no file at " + at; return false;
        case KeyFileFault::Link: error = who + ": " + at + " names a link: name the file it points to"; return false;
        case KeyFileFault::NotRegular: error = who + ": " + at + " names no regular file"; return false;
        case KeyFileFault::Owner: error = who + ": the file at " + at + owner_remedy(c); return false;
        case KeyFileFault::Names:
            error = who + ": the file at " + at + " has more than one name (a hard link): remove its other names, or write the key into a new file of its own";
            return false;
        case KeyFileFault::Open: error = who + ": the file at " + at + open_remedy(); return false;
        case KeyFileFault::None: break;
    }
    if (!read_key_file(path, max_bytes, out)) {
        wipe(out);
        error = who + ": cannot read the file at " + at + " as a file of this user's alone of at most " + std::to_string(max_bytes) + " bytes";
        return false;
    }
    return true;
}

}  // namespace

bool read_key_material(std::string_view option, std::string_view path, std::uint64_t max_bytes, std::vector<std::uint8_t>& out, std::string& error) {
    const std::string who(option);
    if (path.empty()) { wipe(out); error = who + " names no file"; return false; }
    return material(who, "the path given", std::string(path), max_bytes, out, error);
}

bool key_file_text(std::span<const std::uint8_t> bytes, std::string& text) {
    wipe(text);
    if (bytes.size() >= 3 && bytes[0] == 0xEF && bytes[1] == 0xBB && bytes[2] == 0xBF) bytes = bytes.subspan(3);
    const bool little = bytes.size() >= 2 && bytes[0] == 0xFF && bytes[1] == 0xFE, big = bytes.size() >= 2 && bytes[0] == 0xFE && bytes[1] == 0xFF;
    if (!little && !big) {
        text.assign(bytes.begin(), bytes.end());
        return true;
    }
    if (bytes.size() % 2 != 0) return false;
    text.reserve(bytes.size() / 2);
    for (std::size_t i = 2; i < bytes.size(); i += 2) {
        const std::uint8_t low = little ? bytes[i] : bytes[i + 1], high = little ? bytes[i + 1] : bytes[i];
        if (high != 0 || low == 0 || low > 0x7F) { wipe(text); return false; }
        text.push_back(static_cast<char>(low));
    }
    return true;
}

bool is_secret_source(std::string_view source) noexcept { return source.starts_with(kEnv) || source.starts_with(kFile); }

bool read_secret(std::string_view option, std::string_view source, std::string& value, std::string& error) {
    wipe(value);
    const std::string who(option);
    if (!is_secret_source(source)) {
        error = who + " takes env:<VARIABLE> or file:<path>, never the secret itself, which every process of the machine could read on the command line";
        return false;
    }
    if (source.starts_with(kEnv)) {
        const std::string name(source.substr(kEnv.size()));
        if (name.empty()) { error = who + ": env: names no variable"; return false; }
        if (!get_env(name, value)) { error = who + ": the variable named after env: is not set"; return false; }
        note_secret_variable(name);
        cut_blanks(value);
        if (value.empty()) { error = who + ": the variable named after env: is empty"; return false; }
        return true;
    }
    const std::string path(source.substr(kFile.size()));
    if (path.empty()) { error = who + ": file: names no path"; return false; }
    std::vector<std::uint8_t> bytes;
    const WipeOnExit wipe_bytes(bytes);
    if (!material(who, "the path after file:", path, kMaxSecretBytes, bytes, error)) return false;
    if (!key_file_text(bytes, value)) { error = who + ": the file at the path after file: is UTF-16 holding more than ASCII: write it as ASCII"; return false; }
    cut_blanks(value);
    if (value.empty()) { error = who + ": the file at the path after file: is empty"; return false; }
    return true;
}

std::span<const std::string_view> secret_variables() noexcept { return kSecretVariables; }

bool is_engine_secret_variable(std::string_view name) {
    std::string upper(name);
    for (char& ch : upper) ch = ch >= 'a' && ch <= 'z' ? static_cast<char>(ch - 'a' + 'A') : ch;
    if (upper.starts_with("JAGE_") && (upper.ends_with("_SIGNING_KEY") || upper.ends_with("_SIGNING_KEY_PREVIOUS"))) return true;
    return upper.starts_with("JAGE_PACK_KEY_") || std::find(std::begin(kSecretVariables), std::end(kSecretVariables), upper) != std::end(kSecretVariables);
}

bool is_secret_variable(std::string_view name) {
    if (is_engine_secret_variable(name)) return true;
#if defined(_WIN32)
    std::string upper(name);
    for (char& ch : upper) ch = ch >= 'a' && ch <= 'z' ? static_cast<char>(ch - 'a' + 'A') : ch;
#endif
    const std::lock_guard<std::mutex> hold(named_lock());
    const std::vector<std::string>& named = named_variables();
#if defined(_WIN32)
    return std::find(named.begin(), named.end(), upper) != named.end();
#else
    return std::find(named.begin(), named.end(), std::string(name)) != named.end();
#endif
}

void note_secret_variable(std::string_view name) {
    std::string key(name);
#if defined(_WIN32)
    for (char& ch : key) ch = ch >= 'a' && ch <= 'z' ? static_cast<char>(ch - 'a' + 'A') : ch;
#endif
    const std::lock_guard<std::mutex> hold(named_lock());
    std::vector<std::string>& named = named_variables();
    if (std::find(named.begin(), named.end(), key) == named.end()) named.push_back(std::move(key));
}

bool child_takes_secrets(std::string_view program) {
    const auto stem = [](std::string_view p) {
        std::string name(file_name(p));
#if defined(_WIN32)
        for (char& ch : name) ch = ch >= 'A' && ch <= 'Z' ? static_cast<char>(ch - 'A' + 'a') : ch;
        if (name.ends_with(".exe")) name.resize(name.size() - 4);
#endif
        return name;
    };
    const std::string child = stem(program);
    return child == "jage" || child == stem(executable_path());
}

std::vector<std::string> secret_variables_named(std::span<const std::string_view> args) {
    std::vector<std::string> names;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string_view a = args[i];
        const std::size_t eq = a.find('=');
        const std::string_view option = a.substr(0, eq), value = eq == std::string_view::npos ? a : a.substr(eq + 1);
        if (value.starts_with(kEnv)) names.emplace_back(value.substr(kEnv.size()));
        if (!option.starts_with("--") || !option.ends_with("-env")) continue;
        if (eq != std::string_view::npos) names.emplace_back(value);
        else if (i + 1 < args.size()) names.emplace_back(args[i + 1]);
    }
    return names;
}

std::string without_secrets(std::string text, std::span<const std::string> named) {
    constexpr std::size_t kShortest = 8;
    constexpr std::string_view kSays[] = {"TOKEN", "SECRET", "PASSWORD", "PASSWD", "PASSPHRASE", "CREDENTIAL", "API_KEY", "APIKEY", "ACCESS_KEY", "PRIVATE_KEY", "SIGNING_KEY"};
    const auto upper_of = [](std::string_view s) {
        std::string upper(s);
        for (char& ch : upper) ch = ch >= 'a' && ch <= 'z' ? static_cast<char>(ch - 'a' + 'A') : ch;
        return upper;
    };
    const EngineRootAccess look(EngineRoot::Toolchain, EveryFolder{});  // whether a value of the starter's own variables is a file's path
    std::vector<std::pair<std::string, std::string>> held;  // what stands in the text, the variable
    for (const std::string& name : environment_names()) {
        const std::string upper = upper_of(name);
        std::string value;
        if (!is_secret_variable(name) && std::none_of(std::begin(kSays), std::end(kSays), [&](std::string_view s) { return upper.find(s) != std::string::npos; }) &&
            std::none_of(named.begin(), named.end(), [&](const std::string& n) { return upper_of(n) == upper; }))
            continue;
        const WipeOnExit wipe_value(value);
        if (!get_env(name, value)) continue;
        cut_blanks(value);
        if (value.size() < kShortest || (is_absolute(value) && exists(value))) continue;
        std::string quoted;  // as a JSON text holds it
        core::json::append_string(quoted, value);
        quoted = quoted.substr(1, quoted.size() - 2);
        if (quoted != value) held.emplace_back(std::move(quoted), name);
        held.emplace_back(value, name);
    }
    std::stable_sort(held.begin(), held.end(), [](const auto& a, const auto& b) { return a.first.size() > b.first.size(); });
    for (auto& [value, name] : held) {
        const std::string shown = "<" + name + ">";
        for (std::size_t at = text.find(value); at != std::string::npos; at = text.find(value, at + shown.size())) text.replace(at, value.size(), shown);
        wipe(value);
    }
    return text;
}

std::string shown_argument(std::string_view argument) {
    const std::size_t eq = argument.find('=');
    if (!argument.starts_with("--") || eq == std::string_view::npos) return std::string(argument);
    return std::string(argument.substr(0, eq)) + "=<value>";
}

}  // namespace jage::platform
