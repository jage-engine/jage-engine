#include "jage/player/reports.hpp"

#include <algorithm>
#include <cstdio>

#include "jage/assets/http.hpp"
#include "jage/core/command.hpp"
#include "jage/core/json.hpp"
#include "jage/platform/process.hpp"

namespace jage::telemetry {
namespace {

bool digit(char c) { return c >= '0' && c <= '9'; }
char lower(char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + ('a' - 'A')) : c; }

bool private_key(std::string_view key) {
    constexpr std::string_view keys[] = {
        "user", "username", "login", "account", "name", "player", "character", "email", "mail", "address",
        "ip", "host", "password", "passwd", "pwd", "token", "bearer", "basic", "authorization", "session",
        "key", "secret", "credential", "credentials", "ticket", "dsn", "chat", "whisper", "phone", "path", "auth", "sid", "loginid",
        "cookie", "signature", "userid", "user_id", "playerid", "player_id", "accountid", "account_id", "msg", "text", "say"
    };
    for (auto k : keys)
        if (key == k || (key.size() > k.size() && key.ends_with(k) && (k == "key" || k == "token" || k == "secret" || k == "name"))) return true;
    return false;
}

std::string_view bare(std::string_view token) {
    while (!token.empty() && std::string_view("([{<").find(token.front()) != token.npos) token.remove_prefix(1);
    while (!token.empty() && std::string_view(")]}>.:!?").find(token.back()) != token.npos) token.remove_suffix(1);
    if (token.starts_with('v') || token.starts_with('V')) token.remove_prefix(1);
    return token;
}

// Three numbers, alone or with a tag such as -dev, +abc or -rc.1; four numbers are an address.
bool version_form(std::string_view text) {
    for (int part = 0; part < 3; ++part) {
        if (part > 0) {
            if (!text.starts_with('.')) return false;
            text.remove_prefix(1);
        }
        const auto count = std::min(text.find_first_not_of("0123456789"), text.size());
        if (count == 0) return false;
        text.remove_prefix(count);
    }
    if (text.empty()) return true;
    if (text.size() < 2 || (text[0] != '-' && text[0] != '+') || text[1] < 'a' || text[1] > 'z') return false;
    text.remove_prefix(std::min(text.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-+", 1), text.size()));
    return text.empty() || (text.size() >= 2 && text.size() <= 4 && text[0] == '.' && std::all_of(text.begin() + 1, text.end(), digit));
}

bool is_known(std::string_view token, const KnownVersions& known) {
    token = bare(token);
    const auto same = [token](std::string_view version) {
        version = bare(version);
        return !version.empty() && std::equal(token.begin(), token.end(), version.begin(), version.end(), [](char a, char b) { return a == lower(b); });
    };
    return same(known.engine) || same(known.system.substr(known.system.rfind(' ') + 1)) || (version_form(token) && same(known.game));
}

bool sensitive(std::string_view token, std::string_view user, const KnownVersions& known) {
    if (token.find_first_of("/\\@=%") != token.npos || (!user.empty() && token.find(user) != token.npos)) return true;
    if (is_known(token, known)) return false;
    const auto dots = std::count(token.begin(), token.end(), '.');
    const auto colons = std::count(token.begin(), token.end(), ':');
    const auto digits = std::count_if(token.begin(), token.end(), digit);
    if (colons >= 2 || (dots >= 2 && digits >= 3) || digits >= 7 || token.starts_with("www.")) return true;
    return token.size() >= 24 || token.starts_with("ghp_") || token.starts_with("sk-") || token.starts_with("eyj");
}

std::string normalize_quotes(std::string_view text) {
    std::string result;
    for (std::size_t i = 0; i < text.size();) {
        const auto part = text.substr(i);
        if (part.starts_with("\xe2\x80\x9c") || part.starts_with("\xe2\x80\x9d") ||
            part.starts_with("\xe2\x80\x98") || part.starts_with("\xe2\x80\x99")) {
            result += '"';
            i += 3;
        } else if (part.starts_with("\xc2\xab") || part.starts_with("\xc2\xbb")) {
            result += '"';
            i += 2;
        } else {
            result += text[i++];
        }
    }
    return result;
}

int report_command(std::span<const std::string_view> args) {
    if (args.size() == 3 && args[0] == "scrub" && args[1] == "--text") {
        std::puts(core::json::write_line(core::json::Object{{"text", scrub(args[2])}}).c_str());
        return 0;
    }
    if (args.size() == 3 && args[0] == "check" && args[1] == "--endpoint") {
        const bool ok = valid_endpoint(args[2]);
        std::puts(ok ? "{\"valid\":true}" : "{\"valid\":false}");
        return ok ? 0 : 1;
    }
    core::emit(core::Severity::Error, "report", "use report scrub --text <text> or report check --endpoint <url>");
    return 2;
}

}  // namespace

bool valid_endpoint(std::string_view url) {
    assets::http::Url parsed;
    return url.size() <= 2048 && url.find_first_of("?#\\") == url.npos && assets::http::parse_url(url, parsed) &&
           (parsed.secure || assets::http::is_loopback_host(parsed.host));
}

std::string scrub(std::string_view text) { return scrub(text, {}); }

std::string scrub(std::string_view text, const KnownVersions& known) {
    if (text.size() > 8192 || !core::valid_utf8(text)) return "[redacted]";
    std::string user;
    if (!platform::get_env("USER", user)) (void)platform::get_env("USERNAME", user);
    std::transform(user.begin(), user.end(), user.begin(), lower);
    const auto normalized = normalize_quotes(text);
    text = normalized;
    std::string folded(text);
    std::transform(folded.begin(), folded.end(), folded.begin(), lower);
    std::string out;
    bool hide_next = false;
    for (std::size_t i = 0; i < text.size();) {
        const char c = text[i];
        if (static_cast<unsigned char>(c) <= 32 || c == ',' || c == ';') {
            out += static_cast<unsigned char>(c) <= 32 ? ' ' : c;
            ++i;
            continue;
        }
        if (c == '"' || c == '\'' || c == '`') {
            ++i;
            while (i < text.size()) {
                const char value = text[i++];
                if (value == c) break;
                if (value == '\\' && i < text.size()) ++i;
            }
            out += "[redacted]";
            hide_next = i < text.size() && text[i] == ':';
            continue;
        }
        const std::size_t start = i;
        while (i < text.size() && static_cast<unsigned char>(text[i]) > 32 &&
               std::string_view(",;\"'`").find(text[i]) == text.npos) ++i;
        const auto token = std::string_view(folded).substr(start, i - start);
        if (token.contains('\\') || token.starts_with('/') || token.contains("/home/") || token.contains("/users/")) {
            // An unquoted path may include spaces in any component.
            i = std::min(text.size(), text.find_first_of(",;\t\r\n", i));
            out += "[redacted]";
            hide_next = false;
            continue;
        }
        const auto sep = token.find_first_of(":=");
        auto key = token.substr(0, sep);
        while (!key.empty() && std::string_view("([{").find(key.front()) != text.npos) key.remove_prefix(1);
        const bool label = private_key(key);
        if (hide_next || sensitive(token, user, known) || (label && sep != token.npos)) out += "[redacted]";
        else out.append(text.substr(start, i - start));
        hide_next = (label && (sep == token.npos || sep + 1 == token.size() || token.ends_with(":bearer") || token.ends_with(":basic"))) ||
                    token.ends_with('=') ||
                    (hide_next && (token == ":" || token == "=" || token == "bearer" || token == "basic"));
    }
    if (out.size() > 8192) out.resize(core::utf8_prefix(out, 8192));
    return out;
}

JAGE_COMMAND("report", "player", "preview report redaction or check a project endpoint without sending data",
             "scrub --text <text> | check --endpoint <url>", &report_command, None,
             {.values = "text endpoint"});

}  // namespace jage::telemetry
