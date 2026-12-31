// jage feed-server: the feed service and its accounts (manual 28, "The feed service"); the MCP tool cli.feed-server is its twin.
#include <atomic>
#include <cstdio>
#include <span>
#include <string>
#include <vector>

#include "jage/build/feed.hpp"
#include "jage/build/feed_service.hpp"
#include "jage/core/command.hpp"
#include "jage/core/json.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/secret.hpp"
#include "jage/platform/termination.hpp"
#include "jage/platform/time.hpp"

namespace jage::build {
namespace {

using core::json::Array;
using core::json::Object;
using core::json::Value;

int usage() {
    std::fputs(core::usage_text(*core::find_command("feed-server")).c_str(), stdout);
    return 2;
}

bool whole(std::string_view text, std::uint32_t max, std::uint32_t& out) {
    if (text.empty() || text.size() > 9 || text.find_first_not_of("0123456789") != std::string_view::npos) return false;
    std::uint64_t n = 0;
    for (const char c : text) n = n * 10 + static_cast<std::uint64_t>(c - '0');
    if (n == 0 || n > max) return false;
    out = static_cast<std::uint32_t>(n);
    return true;
}

std::string utc(std::int64_t seconds) {
    char buf[21];
    platform::format_utc(seconds * 1000000000LL, buf);
    return buf;
}

int cmd_serve(std::span<const std::string_view> args) {
    FeedServiceConfig config;
    std::string keys;
    if (platform::get_env("JAGE_FEED_LISTING_PUBLIC_KEYS", keys) && !keys.empty()) {
        for (std::size_t first = 0;;) {
            const std::size_t end = keys.find(';', first);
            config.listing_keys.push_back(keys.substr(first, end - first));
            if (end == std::string::npos) break;
            first = end + 1;
        }
    }
    const platform::WipeOnExit wipe_bundle(config.tls_pkcs12), wipe_password(config.tls_password);
    std::string bind = "127.0.0.1", tls_file, tls_password_env = "JAGE_FEED_TLS_PASSWORD";
    std::uint32_t port = 8790;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string_view a = args[i];
        const bool v = i + 1 < args.size();
        if (a == "--state" && v) config.state = std::string(args[++i]);
        else if (a == "--feed" && v) {
            const std::string_view f = args[++i];
            const std::size_t eq = f.find('=');
            if (eq == std::string_view::npos || eq == 0 || eq + 1 == f.size()) { std::printf("--feed takes <class>=<folder>\n"); return 2; }
            config.feeds.emplace_back(std::string(f.substr(0, eq)), std::string(f.substr(eq + 1)));
        }
        else if (a == "--bind" && v) bind = std::string(args[++i]);
        else if (a == "--port" && v) { if (!whole(args[++i], 65535, port)) { std::printf("--port takes 1 to 65535\n"); return 2; } }
        else if (a == "--tls-p12" && v) tls_file = std::string(args[++i]);
        else if (a == "--tls-password-env" && v) tls_password_env = std::string(args[++i]);
        else if (a == "--rate" && v) { if (!whole(args[++i], 100000, config.requests_per_minute)) { std::printf("--rate takes requests per minute per account, 1 to 100000\n"); return 2; } }
        else if (a == "--failures" && v) { if (!whole(args[++i], 100000, config.failures_per_minute)) { std::printf("--failures takes refused requests per minute, 1 to 100000\n"); return 2; } }
        else if (a == "--workers" && v) { std::uint32_t n = 0; if (whole(args[++i], 64, n)) config.workers = n; else { std::printf("--workers takes requests answered at once, 1 to 64\n"); return 2; } }
        else { std::printf("unknown argument %s\n", platform::shown_argument(a).c_str()); return 2; }
    }
    if (config.state.empty() || config.feeds.empty()) return usage();
    if (!tls_file.empty()) {
        // the bundle holds the service's private key: one without a password is refused before it is read
        if (!platform::get_env(tls_password_env, config.tls_password) || config.tls_password.empty()) {
            std::printf("--tls-p12: the password variable (--tls-password-env, by default JAGE_FEED_TLS_PASSWORD) is unset or empty: a bundle is read only with its password\n");
            return 2;
        }
        if (!platform::read_file(tls_file, config.tls_pkcs12)) { std::printf("cannot read the TLS bundle %s\n", tls_file.c_str()); return 1; }
    }
    std::atomic<bool> stop{false};
    const platform::TerminationStop on_termination(stop);  // Ctrl+C ends serve, so the service's destructor deletes its TLS key
    FeedService service;
    std::string error;
    const bool started = service.start(config, bind, static_cast<std::uint16_t>(port), error);
    platform::wipe(config.tls_pkcs12);
    platform::wipe(config.tls_password);
    if (!started) { std::printf("feed-server failed: %s\n", error.c_str()); return 1; }
    std::string classes;
    for (const auto& [access, folder] : config.feeds) classes += (classes.empty() ? "" : ", ") + access;
    std::printf("feed service on %s://%s:%u serving %s, accounts and audit in %s\n", service.secure() ? "https" : "http", bind.c_str(), service.port(), classes.c_str(), config.state.c_str());
    std::fflush(stdout);
    service.serve(stop);
    return 0;
}

int cmd_account(std::span<const std::string_view> args, bool json) {
    if (args.empty()) return usage();
    const std::string_view sub = args[0];
    std::string state, by, out, feed_url, pin;
    std::uint32_t days = 90;
    std::vector<std::string> positional;
    for (std::size_t i = 1; i < args.size(); ++i) {
        const std::string_view a = args[i];
        const bool v = i + 1 < args.size();
        if (a == "--state" && v) state = std::string(args[++i]);
        else if (a == "--by" && v) by = std::string(args[++i]);
        else if (a == "--out" && v) out = std::string(args[++i]);
        else if (a == "--feed-url" && v) feed_url = std::string(args[++i]);
        else if (a == "--pin" && v) pin = std::string(args[++i]);
        else if (a == "--days" && v) { if (!whole(args[++i], 366, days)) { std::printf("--days takes 1 to 366\n"); return 2; } }
        else if (a == "--json") continue;
        else if (!a.starts_with("--")) positional.emplace_back(a);
        else { std::printf("unknown argument %s\n", platform::shown_argument(a).c_str()); return 2; }
    }
    if (state.empty()) return usage();
    const std::int64_t now = platform::wall_ns() / 1000000000LL;
    std::string error;
    if (sub == "list" && positional.empty()) {
        std::vector<FeedAccount> list;
        if (!feed_accounts(state, list, error)) { std::printf("%s\n", error.c_str()); return 1; }
        Array rows;
        for (const FeedAccount& a : list) {
            std::string classes;
            Array cl;
            for (const std::string& c : a.classes) { classes += (classes.empty() ? "" : ", ") + c; cl.emplace_back(c); }
            const std::string token = a.token_sha256.empty() ? std::string("no token") : (a.token_expires > now ? "a token until " : "a token expired ") + utc(a.token_expires);
            if (json) rows.emplace_back(Object{{"name", Value(a.name)}, {"classes", Value(std::move(cl))}, {"token_expires", Value(a.token_sha256.empty() ? std::string() : utc(a.token_expires))}});
            else std::printf("%s: %s; %s\n", a.name.c_str(), classes.empty() ? "no class" : classes.c_str(), token.c_str());
        }
        if (json) std::printf("%s", core::json::write(Value(Object{{"accounts", Value(std::move(rows))}})).c_str());
        else if (list.empty()) std::printf("no account in %s\n", state.c_str());
        return 0;
    }
    if (sub == "token" && positional.size() == 1) {
        if (out.empty()) { std::printf("--out names the file the token is written to, which goes to the account's holder; the token is never printed\n"); return 2; }
        if (feed_url.empty() && !pin.empty()) { std::printf("--pin goes into an access file: give the service's address with --feed-url\n"); return 2; }
        if (!feed_url.empty() && !check_feed_url(feed_url, error)) { std::printf("--feed-url: %s\n", error.c_str()); return 1; }
        if (!pin.empty() && (pin.size() != 64 || pin.find_first_not_of("0123456789abcdef") != std::string::npos)) { std::printf("--pin is the SHA-256 of the service's certificate as 64 lower-case hex digits\n"); return 2; }
        // the access file's size known before a token is issued: a token of the issued length stands in
        if (!feed_url.empty() && write_feed_access(FeedAccess{feed_url, std::string(64, '0'), pin, positional[0], now + static_cast<std::int64_t>(days) * 86400}).empty()) {
            std::printf("--feed-url makes the access file larger than %u bytes: give a shorter address\n", static_cast<unsigned>(kMaxAccessBytes));
            return 2;
        }
        if (platform::exists(out) || platform::is_link(out)) { std::printf("%s is there already: the token goes into a new file\n", out.c_str()); return 1; }
        // the file created new and its owner's only before the token is issued, never through a link: a refused file leaves the account's token as it was
        if (!platform::create_private(out, {})) { std::printf("cannot create %s as a new file of its own\n", out.c_str()); return 1; }
        std::string token;
        std::int64_t expires = 0;
        if (!issue_feed_token(state, positional[0], days, by, now, token, expires, error)) {
            (void)platform::remove_file(out);
            std::printf("feed-server account token failed: %s\n", error.c_str());
            return 1;
        }
        // with --feed-url an access file: the service's address, the token, the pin and the expiry in one file the holder adds as a feed
        std::string line = feed_url.empty() ? token + "\n" : write_feed_access(FeedAccess{feed_url, token, pin, positional[0], expires});
        platform::AppendFile file;
        const bool written = !line.empty() && file.open(out) && file.write(line) && file.sync();
        file.close();
        token.assign(token.size(), '0');
        line.assign(line.size(), '0');
        if (!written) { (void)platform::remove_file(out); std::printf("cannot write %s: the token is replaced, issue another\n", out.c_str()); return 1; }
        if (json)
            std::printf("%s", core::json::write(Value(Object{{"account", Value(positional[0])}, {"kind", Value(feed_url.empty() ? "token" : "access")}, {"file", Value(out)},
                                                             {"expires", Value(utc(expires))}})).c_str());
        else std::printf("wrote %s of %s, valid until %s, to %s\n", feed_url.empty() ? "a token" : "an access file", positional[0].c_str(), utc(expires).c_str(), out.c_str());
        return 0;
    }
    FeedAccountChange change{};
    std::string access;
    if (sub == "add" && positional.size() == 1) change = FeedAccountChange::Add;
    else if (sub == "remove" && positional.size() == 1) change = FeedAccountChange::Remove;
    else if (sub == "grant" && positional.size() == 2) { change = FeedAccountChange::Grant; access = positional[1]; }
    else if (sub == "revoke" && positional.size() == 2) { change = FeedAccountChange::Revoke; access = positional[1]; }
    else return usage();
    if (!change_feed_account(state, change, positional[0], access, by, now, error)) { std::printf("feed-server account %.*s failed: %s\n", static_cast<int>(sub.size()), sub.data(), error.c_str()); return 1; }
    std::printf("%.*s %s%s%s by %s\n", static_cast<int>(sub.size()), sub.data(), positional[0].c_str(), access.empty() ? "" : " ", access.c_str(), by.c_str());
    return 0;
}

int cmd_feed_server(std::span<const std::string_view> args) {
    if (args.empty()) return usage();
    bool json = false;
    for (const std::string_view a : args) json = json || a == "--json";
    if (args[0] == "serve") return cmd_serve(args.subspan(1));
    if (args[0] == "account") return cmd_account(args.subspan(1), json);
    return usage();
}

}  // namespace
}  // namespace jage::build

JAGE_COMMAND("feed-server", "build",
             "the feed service of export, engine and project packages: serves the folder feed of each access class to the accounts an operator granted that class, "
             "GET /v1/index, /v1/package-index and /v1/packages/<class>/<file> with a bearer token; an account without a class neither sees nor fetches its packages; https, or a loopback address behind a TLS terminator; "
             "accounts, tokens with an expiry and grants are kept in the state folder, every grant, fetch and denial is a line of its audit; "
             "with --feed-url the token goes into an access file (.jageaccess) that names the service, the pin and the expiry as well",
             "serve --state <dir> --feed <class>=<folder>... [--bind <address>] [--port <n>] [--tls-p12 <file> [--tls-password-env <name>]] [--rate <n>] [--failures <n>] [--workers <n>] | "
             "account (add <name> | grant <name> <class> | revoke <name> <class> | remove <name>) --state <dir> --by <operator> | "
             "account token <name> --state <dir> --by <operator> --out <file> [--days <n>] [--feed-url <url> [--pin <sha256>]] [--json] | account list --state <dir> [--json]",
             &jage::build::cmd_feed_server, None,
             {.values = "bind port tls-password-env rate failures workers by days feed-url pin", .paths = "state feed tls-p12 out", .flags = "json"});
