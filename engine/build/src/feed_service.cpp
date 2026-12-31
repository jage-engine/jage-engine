// The feed service: accounts with tokens, entitlements per access class, the audit, rate limits (manual 28, "The feed service").
#include <algorithm>
#include <array>
#include <atomic>
#include <deque>
#include <map>
#include <mutex>
#include <set>
#include <span>

#include <sodium.h>

#include "json_members.hpp"
#include "package_internal.hpp"
#include "jage/build/feed.hpp"
#include "jage/build/feed_service.hpp"
#include "jage/build/pack.hpp"
#include "jage/build/package_feed.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/core/semver.hpp"
#include "jage/core/sha256.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/secret.hpp"
#include "jage/platform/time.hpp"

namespace jage::build {
namespace {

namespace http = assets::http;
using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;

constexpr std::string_view kAccountsFormat = "jage-feed-accounts";
constexpr std::string_view kViewFormat = "jage-export-feed-view";
constexpr std::string_view kPackageIndexPath = "/v1/package-index";
constexpr std::string_view kPackagesPath = "/v1/packages/";
constexpr std::string_view kListingPath = "/v1/hub";
constexpr std::string_view kListingViewFormat = "jage-hub-view";
constexpr std::int64_t kWindowSeconds = 60;

// The route and the signed bytes stay readable by version 1 clients. The service only needs the file table.
struct ListingFile {
    std::string file, sha256;
    std::uint64_t size = 0;
};
struct ToolListing {
    std::uint64_t generation = 0;
    std::vector<ListingFile> files;
};

bool signed_listing(std::string_view text, std::span<const std::string> signatures, std::span<const std::string> keys) {
    const std::span<const std::uint8_t> bytes(reinterpret_cast<const std::uint8_t*>(text.data()), text.size());
    for (const std::string& block : signatures) {
        for (std::size_t first = 0; first < block.size();) {
            const std::size_t end = std::min(block.find('\n', first), block.size());
            const detail::SignatureLine line = detail::signature_line(std::string_view(block).substr(first, end - first));
            first = end + 1;
            if (line.hex.empty()) continue;
            if (!line.access.starts_with("hub:")) return false;
            for (const std::string& key : keys)
                if (line.access == "hub:" + key.substr(0, 16) && verify_signature(key, bytes, line.hex)) return true;
        }
    }
    return false;
}

bool read_tool_listing(const std::string& feed, std::span<const std::string> keys, std::string& text, std::vector<std::string>& signatures,
                       ToolListing& listing, bool& none, std::string& error) {
    const std::string folder = platform::join(feed, "hub"), file = platform::join(folder, "hub.json");
    none = !platform::exists(file);
    if (none) return true;
    constexpr std::uint64_t kMaxListing = std::uint64_t{16} << 20;
    error = "cannot read a signed tool listing";
    if (keys.empty()) return false;
    for (int attempt = 0; attempt < 5; ++attempt) {
        std::string again, sig, next;
        if (!detail::read_text_bounded(file, kMaxListing, text)) return false;
        signatures.clear();
        const bool switching = detail::read_text_bounded(platform::join(folder, "hub.sig.next"), 1024, next);
        if (detail::read_text_bounded(platform::join(folder, "hub.sig"), 1024, sig)) signatures.push_back(sig);
        if (switching) signatures.push_back(next);
        if (detail::read_text_bounded(file, kMaxListing, again) && text == again) break;
        if (attempt == 4) return false;
        platform::sleep_ns(20000000);
    }
    if (!signed_listing(text, signatures, keys)) return false;
    Value v;
    const Value* files = nullptr;
    std::string format;
    std::int64_t version = 0, expires = 0;
    if (!detail::parse(text, v, file, error) || !detail::object_at(v, file, error) || !detail::string_member(v, "format", file, format, error) ||
        format != "jage-hub-listing" || !detail::int_member(v, "version", file, version, error) || version != 1 ||
        !detail::size_member(v, "generation", file, listing.generation, error) || !detail::int_member(v, "expires", file, expires, error) ||
        !detail::array_member(v, "files", file, files, error)) return false;
    std::set<std::string> names;
    for (const Value& row : files->as_array()) {
        ListingFile entry;
        if (!detail::object_at(row, file, error) || !detail::string_member(row, "file", file, entry.file, error) ||
            !entry.file.starts_with("hub-") || !feed_file_name_valid(entry.file) || !names.insert(entry.file).second ||
            !detail::size_member(row, "size", file, entry.size, error) || !detail::string_member(row, "sha256", file, entry.sha256, error) ||
            !detail::hex64(entry.sha256)) return false;
        listing.files.push_back(std::move(entry));
    }
    return true;
}

std::string accounts_path(std::string_view state) { return platform::join(std::string(state), "accounts.json"); }
std::string audit_path(std::string_view state) { return platform::join(std::string(state), "audit.jsonl"); }

bool account_name(std::string_view s) {
    const auto ok = [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '@' || c == '-'; };
    return !s.empty() && s.size() <= 64 && std::all_of(s.begin(), s.end(), ok) && ((s[0] >= 'a' && s[0] <= 'z') || (s[0] >= '0' && s[0] <= '9'));
}

std::int64_t wall_seconds() { return platform::wall_ns() / 1000000000LL; }

bool ipv4_address(std::string_view s) {
    int parts = 0;
    for (;;) {
        const std::size_t dot = s.find('.');
        const std::string_view part = s.substr(0, dot);
        if (part.empty() || part.size() > 3 || (part.size() > 1 && part.front() == '0') || part.find_first_not_of("0123456789") != std::string_view::npos) return false;
        int v = 0;
        for (const char c : part) v = v * 10 + (c - '0');
        if (v > 255) return false;
        ++parts;
        if (dot == std::string_view::npos) break;
        s.remove_prefix(dot + 1);
    }
    return parts == 4;
}

std::string utc(std::int64_t seconds) {
    char buf[21];
    platform::format_utc(seconds * 1000000000LL, buf);
    return buf;
}

// a request path as the audit keeps it: printable ASCII, bounded
std::string loggable(std::string_view s) {
    std::string out;
    for (const char c : s.substr(0, 160)) out.push_back(c >= 0x20 && c < 0x7f ? c : '?');
    return out;
}

std::mutex& audit_mutex() {
    static std::mutex m;
    return m;
}

// false when the line is not on disk: what it records is then not done
bool audit(std::string_view state, std::int64_t now, std::string_view event, Object fields) {
    Object o{{"time", Value(utc(now))}, {"event", Value(std::string(event))}};
    for (auto& f : fields) o.push_back(std::move(f));
    std::string line = core::json::write_line(Value(std::move(o)));
    if (line.empty() || line.back() != '\n') line.push_back('\n');
    const std::lock_guard<std::mutex> lock(audit_mutex());
    platform::AppendFile file;
    if (file.open(audit_path(state)) && file.write(line)) return true;
    core::emit(core::Severity::Error, "build", "the feed service cannot write its audit " + audit_path(state));
    return false;
}

bool load_accounts(std::string_view state, std::vector<FeedAccount>& out, std::string& error) {
    out.clear();
    const std::string file = accounts_path(state);
    if (!platform::exists(file)) return true;
    Value v;
    std::string format;
    const Value* list = nullptr;
    if (!detail::read_json_file(file, v, error) || !detail::object_at(v, file, error) || !detail::string_member(v, "format", file, format, error) ||
        !detail::array_member(v, "accounts", file, list, error))
        return false;
    if (format != kAccountsFormat) { error = file + " is no " + std::string(kAccountsFormat); return false; }
    for (const Value& a : list->as_array()) {
        FeedAccount x;
        const Value* classes = nullptr;
        if (!detail::object_at(a, file, error) || !detail::string_member(a, "name", file, x.name, error) || !detail::array_member(a, "classes", file, classes, error)) return false;
        for (const Value& c : classes->as_array()) if (c.type() == Type::String) x.classes.push_back(c.as_string());
        if (const Value* t = a.find("token"); t != nullptr && t->type() == Type::Object) {
            if (!detail::string_member(*t, "sha256", file, x.token_sha256, error) || !detail::int_member(*t, "expires", file, x.token_expires, error)) return false;
        }
        out.push_back(std::move(x));
    }
    return true;
}

// the state folder holds the accounts and the audit: its owner's alone
bool private_state(std::string_view state, std::string& error) {
    if (platform::create_private_directories(state)) return true;
    error = "cannot make the state folder " + std::string(state) + " a folder of this user's own";
    return false;
}

bool save_accounts(std::string_view state, const std::vector<FeedAccount>& list, std::string& error) {
    Array a;
    for (const FeedAccount& x : list) {
        Array classes;
        for (const std::string& c : x.classes) classes.emplace_back(c);
        Object o{{"name", Value(x.name)}, {"classes", Value(std::move(classes))}};
        if (!x.token_sha256.empty()) o.emplace_back("token", Value(Object{{"sha256", Value(x.token_sha256)}, {"expires", Value(x.token_expires)}}));
        a.emplace_back(std::move(o));
    }
    const std::string file = accounts_path(state);
    if (!private_state(state, error)) return false;
    if (!platform::write_text(file, core::json::write(Value(Object{{"format", Value(kAccountsFormat)}, {"version", Value(std::int64_t{1})}, {"accounts", Value(std::move(a))}})))) {
        error = "cannot write " + file;
        return false;
    }
    return true;
}

// one change of the accounts at a time between processes
bool lock_accounts(std::string_view state, platform::FileLock& lock, std::string& error) {
    if (!private_state(state, error)) return false;
    const std::string file = platform::join(std::string(state), "accounts.lock");
    for (int i = 0; i < 50; ++i) {
        if (lock.acquire(file)) return true;
        platform::sleep_ns(100000000);
    }
    error = "another change of the accounts in " + std::string(state) + " holds its lock";
    return false;
}

// a file's SHA-256 as its index names it, kept only as 64 hex digits since it goes into a header
std::string hex_or_empty(std::string text) { return detail::hex64(text) ? text : std::string(); }

struct FeedFiles {
    std::string access, folder;
    bool exports = false, packages = false;  // which of index.json and packages.json the class folder holds and reads
    std::string export_error, package_error;  // why one of them does not read
    std::string text, package_text;
    std::vector<std::string> signatures, package_signatures;  // each index's signature, and its .next while its publisher is between two steps
    struct File {
        std::string name, sha256;  // the SHA-256 its index names, the file's ETag
        std::uint64_t size = 0;
    };
    std::vector<File> files;  // the archives either index names, with the size it names
    std::vector<std::string> platforms;  // of its export packages
    std::vector<FeedEntry> export_entries;  // its export packages of its own class, for the size of the one an engine would take
    std::vector<std::string> names;      // of its project packages, sorted, each once
};

// one index file of a class folder as its publisher signed it, its class the one configured; `what` names it in errors
bool read_signed(const std::string& folder, std::string_view index_name, std::string_view signature_name, const std::string& access, std::string& text,
                 std::vector<std::string>& signatures, Value& v, std::string& error) {
    const std::string index = platform::join(folder, std::string(index_name));
    if (platform::is_link(index) || platform::is_link(platform::join(folder, std::string(signature_name))) || platform::is_link(platform::join(folder, std::string(signature_name) + ".next"))) {
        error = index + " or its signature is a link";
        return false;
    }
    if (!detail::read_index_files(folder, text, signatures, error, index_name, signature_name) || signatures.empty()) {
        error = "the feed of class " + access + " in " + folder + " has no signed " + std::string(index_name);
        return false;
    }
    core::json::ParseError perr;
    if (!core::json::parse(text, v, perr)) { error = index + " is no JSON"; return false; }
    if (detail::string_or_empty(v, "class") != access) { error = index + " is the index of class " + detail::string_or_empty(v, "class") + ", configured as " + access; return false; }
    if (const Value* list = v.find("packages"); list == nullptr || list->type() != Type::Array) { error = index + " lists no packages"; return false; }
    return true;
}

// a class's indexes as the publisher signed them, read bounded and each on its own; the client verifies the signatures, the service checks that each is the class configured.
// A class folder holds index.json, packages.json or both; false when none of them reads.
bool read_class(const std::string& access, const std::string& folder, FeedFiles& out, std::string& error) {
    out = FeedFiles{};
    out.access = access;
    out.folder = folder;
    const auto present = [&](std::string_view name) { const std::string f = platform::join(folder, std::string(name)); return platform::exists(f) || platform::is_link(f); };
    const bool has_exports = present(kExportIndex), has_packages = present(kPackageIndex);
    if (!has_exports && !has_packages) {
        error = out.export_error = out.package_error = "the feed of class " + access + " in " + folder + " has no signed index";
        return false;
    }
    const auto size_of = [](const Value& p) { const Value* size = p.find("size"); return size != nullptr && size->type() == Type::Int && size->as_int() >= 0 ? size->as_int() : std::int64_t{-1}; };
    if (has_exports) {
        Value v;
        out.exports = read_signed(folder, kExportIndex, kExportIndexSignature, access, out.text, out.signatures, v, out.export_error);
        // an index that lists a package of another class is not served at all, as a client refuses it
        if (out.exports) {
            const Array& listed = v.find("packages")->as_array();
            if (std::any_of(listed.begin(), listed.end(), [&](const Value& p) { return detail::string_or_empty(p, "class") != access; })) {
                out.exports = false;
                out.export_error = "the index.json of class " + access + " in " + folder + " lists a package of another class: refused";
            }
        }
        if (out.exports) {
            for (const Value& p : v.find("packages")->as_array()) {
                const std::string file = detail::string_or_empty(p, "file");
                if (feed_file_name_valid(file) && size_of(p) >= 0) out.files.push_back({file, hex_or_empty(detail::string_or_empty(p, "sha256")), static_cast<std::uint64_t>(size_of(p))});
                const std::string pl = detail::string_or_empty(p, "platform");
                // an entry of another class names nothing of it, so no vendor platform leaves through the licensed class
                if (detail::string_or_empty(p, "kind") != kKindExport || detail::string_or_empty(p, "class") != access || !detail::plain_package_name(pl)) continue;
                if (std::find(out.platforms.begin(), out.platforms.end(), pl) == out.platforms.end()) out.platforms.push_back(pl);
                FeedEntry e;
                std::string ignored;
                e.kind = kKindExport;
                e.platform = pl;
                e.engine_commit = detail::string_or_empty(p, "commit");
                if (const Value* c = p.find("compatible")) {
                    if (!detail::string_member(*c, "from", "", e.compatible_from, ignored) || !detail::string_member(*c, "below", "", e.compatible_below, ignored)) continue;
                }
                if (!detail::size_member(p, "sequence", "", e.sequence, ignored) || !detail::size_member(p, "size", "", e.size, ignored)) continue;
                out.export_entries.push_back(std::move(e));
            }
        } else {
            out.text.clear();
            out.signatures.clear();
        }
    }
    if (has_packages) {
        Value v;
        out.packages = read_signed(folder, kPackageIndex, kPackageIndexSignature, access, out.package_text, out.package_signatures, v, out.package_error);
        if (out.packages) {
            for (const Value& p : v.find("packages")->as_array()) {
                const std::string file = detail::string_or_empty(p, "file"), name = detail::string_or_empty(p, "name");
                if (package_feed_file_name_valid(file) && size_of(p) >= 0) out.files.push_back({file, hex_or_empty(detail::string_or_empty(p, "sha256")), static_cast<std::uint64_t>(size_of(p))});
                if (assets::plain_package_text(name)) out.names.push_back(name);
            }
            std::sort(out.names.begin(), out.names.end());
            out.names.erase(std::unique(out.names.begin(), out.names.end()), out.names.end());
        } else {
            out.package_text.clear();
            out.package_signatures.clear();
        }
    }
    if (out.exports || out.packages) return true;
    error = !out.export_error.empty() ? out.export_error : out.package_error;
    return false;
}

// One range of bytes=a-b, a- or -n is a part or unsatisfiable; anything else is answered whole (RFC 9110).
enum class Ranged { Whole, Part, Unsatisfiable };
Ranged ask_range(std::string_view header, std::uint64_t size, std::uint64_t& first, std::uint64_t& last) {
    if (!header.starts_with("bytes=") || header.find(',') != std::string_view::npos) return Ranged::Whole;
    header.remove_prefix(6);
    const std::size_t dash = header.find('-');
    if (dash == std::string_view::npos) return Ranged::Whole;
    const auto number = [](std::string_view text, std::uint64_t& out) {
        if (text.empty() || text.size() > 18) return false;
        out = 0;
        for (const char c : text) { if (c < '0' || c > '9') return false; out = out * 10 + static_cast<std::uint64_t>(c - '0'); }
        return true;
    };
    const std::string_view a = header.substr(0, dash), b = header.substr(dash + 1);
    std::uint64_t from = 0, to = 0;
    if (a.empty()) {
        if (!number(b, to)) return Ranged::Whole;
        if (to == 0 || size == 0) return Ranged::Unsatisfiable;
        first = size - std::min(to, size);
        last = size - 1;
        return Ranged::Part;
    }
    if (!number(a, from) || (!b.empty() && (!number(b, to) || to < from))) return Ranged::Whole;
    if (from >= size) return Ranged::Unsatisfiable;
    first = from;
    last = b.empty() ? size - 1 : std::min(to, size - 1);
    return Ranged::Part;
}

void respond(http::Response& res, int status, std::string_view body) {
    res.status = status;
    res.content_type = "application/json";
    const std::string text = "{\"error\": \"" + std::string(body) + "\"}\n";
    res.body.assign(text.begin(), text.end());
    if (status == 401) res.headers.push_back(http::Header{"WWW-Authenticate", "Bearer"});
    if (status == 429 || status == 503) res.headers.push_back(http::Header{"Retry-After", "60"});
}

}  // namespace

struct FeedService::Impl {
    FeedServiceConfig config;
    http::Server server;
    std::mutex mutex;
    std::map<std::string, std::deque<std::int64_t>> hits;
    std::map<std::string, std::int64_t> rate_audited;  // an account over its limit is audited once a minute
    std::deque<std::int64_t> failures;
    std::int64_t refused_audited = -kWindowSeconds;  // refused callers over the limit are audited once a minute

    std::int64_t now() const { return config.clock ? config.clock() : wall_seconds(); }

    // within the limit: the hit counted; over it: refused, the hit not counted
    bool allow(std::deque<std::int64_t>& window, std::uint32_t limit, std::int64_t t) {
        while (!window.empty() && window.front() <= t - kWindowSeconds) window.pop_front();
        if (window.size() >= limit) return false;
        window.push_back(t);
        return true;
    }

    // the account a bearer token names, or empty with the reason of the refusal
    std::string authenticate(const http::Request& req, FeedAccount& account, std::int64_t t) {
        const std::string_view header = req.header("authorization");
        if (header.empty()) return "no-token";
        if (header.size() < 8 || (header.substr(0, 7) != "Bearer " && header.substr(0, 7) != "bearer ")) return "bad-token";
        const std::string_view token = header.substr(7);
        if (token.empty() || token.size() > 256) return "bad-token";
        const std::string presented = core::sha256(token).hex();
        const auto bytes = [](std::string_view h) { return std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(h.data()), h.size()); };
        std::vector<FeedAccount> accounts;
        std::string error;
        if (!load_accounts(config.state, accounts, error)) return "accounts-unreadable";
        for (const FeedAccount& a : accounts) {
            if (a.token_sha256.size() != presented.size() || !core::constant_time_equal(bytes(presented), bytes(a.token_sha256))) continue;
            account = a;
            return a.token_expires > t ? std::string() : std::string("expired");
        }
        return "bad-token";
    }

    void deny(http::Response& res, int status, std::string_view reason, std::string_view account, const http::Request& req, std::int64_t t, bool record = true) {
        respond(res, status, status == 401 ? "unauthorized" : status == 404 ? "not found" : status == 405 ? "method not allowed" : status == 413 ? "no body is taken" : status == 416 ? "range not satisfiable" : status == 429 ? "too many requests" : "unavailable");
        if (record) (void)audit(config.state, t, "deny", Object{{"account", Value(std::string(account))}, {"reason", Value(std::string(reason))}, {"method", Value(loggable(req.method))}, {"path", Value(loggable(req.path))}});
    }

    // a refused token counts against the limit of all callers; over it the answer is 429 and one audit line a minute stands for the rest
    void refuse(http::Response& res, int status, const std::string& reason, std::string_view account, const http::Request& req, std::int64_t t) {
        bool over = false, record = true;
        {
            const std::lock_guard<std::mutex> lock(mutex);
            over = !allow(failures, config.failures_per_minute, t);
            if (over) {
                record = refused_audited <= t - kWindowSeconds;
                if (record) refused_audited = t;
            }
        }
        deny(res, over ? 429 : status, over ? "rate-" + reason : reason, account, req, t, record);
    }

    // authentication first: an unauthenticated request learns nothing, whatever it asks for
    bool admit(const http::Request& req, http::Response& res, FeedAccount& account, std::int64_t t) {
        const std::string refused = authenticate(req, account, t);
        if (!refused.empty()) { refuse(res, 401, refused, refused == "expired" ? account.name : std::string(), req, t); return false; }
        bool over = false, record = false;
        {
            const std::lock_guard<std::mutex> lock(mutex);
            over = !allow(hits[account.name], config.requests_per_minute, t);
            if (over) {
                std::int64_t& last = rate_audited.try_emplace(account.name, -kWindowSeconds).first->second;
                record = last <= t - kWindowSeconds;
                if (record) last = t;
            }
        }
        if (over) { deny(res, 429, "rate", account.name, req, t, record); return false; }
        if (req.method != "GET") { deny(res, 405, "method", account.name, req, t); return false; }
        return true;
    }

    // A file in res.body answered whole, by one range (206) or 416, under its SHA-256 ETag; false when the audit cannot be written (503).
    bool answer_file(const http::Request& req, http::Response& res, const std::string& sha256, std::string_view event, Object record, std::string_view account, std::int64_t t) {
        const std::string etag = sha256.empty() ? std::string() : "\"" + sha256 + "\"";
        const std::uint64_t size = res.body.size();
        std::uint64_t first = 0, last = 0;
        const std::string_view if_range = req.header("if-range");
        const bool may_range = if_range.empty() || (!etag.empty() && if_range == etag);
        const Ranged ranged = may_range ? ask_range(req.header("range"), size, first, last) : Ranged::Whole;
        if (ranged == Ranged::Unsatisfiable) {
            res.body.clear();
            deny(res, 416, "range", account, req, t);
            res.headers.push_back(http::Header{"Content-Range", "bytes */" + std::to_string(size)});
            return true;
        }
        if (ranged == Ranged::Part) {
            record.emplace_back("range", Value(std::to_string(first) + "-" + std::to_string(last)));
            res.body.erase(res.body.begin() + static_cast<std::ptrdiff_t>(last + 1), res.body.end());
            res.body.erase(res.body.begin(), res.body.begin() + static_cast<std::ptrdiff_t>(first));
        }
        if (!audit(config.state, t, event, std::move(record))) {
            res.body.clear();
            respond(res, 503, "unavailable");
            return false;
        }
        res.status = ranged == Ranged::Part ? 206 : 200;
        res.content_type = "application/octet-stream";
        res.headers.push_back(http::Header{"Accept-Ranges", "bytes"});
        if (!etag.empty()) res.headers.push_back(http::Header{"ETag", etag});
        if (ranged == Ranged::Part) res.headers.push_back(http::Header{"Content-Range", "bytes " + std::to_string(first) + "-" + std::to_string(last) + "/" + std::to_string(size)});
        return true;
    }

    // the signed tool listing of the public class's folder, to every account; its files looked up by name in it, never joined from the request
    void tool_listing(const http::Request& req, http::Response& res, const FeedAccount& account, std::int64_t t) {
        const auto feed = std::find_if(config.feeds.begin(), config.feeds.end(), [](const auto& f) { return f.first == "public"; });
        std::string text, error;
        std::vector<std::string> sigs;
        bool none = true;
        ToolListing listing;
        if (feed == config.feeds.end() || !read_tool_listing(feed->second, config.listing_keys, text, sigs, listing, none, error) || none) {
            if (!none) (void)audit(config.state, t, "error", Object{{"account", Value(account.name)}, {"class", Value("hub")}, {"reason", Value(error)}});
            deny(res, 404, none ? "no-hub" : "unreadable", account.name, req, t);
            return;
        }
        if (req.path == kListingPath) {
            Array signatures;
            for (const std::string& sg : sigs) signatures.emplace_back(sg);
            const std::string body = core::json::write(Value(Object{{"format", Value(kListingViewFormat)}, {"version", Value(std::int64_t{1})}, {"listing", Value(text)}, {"signatures", Value(std::move(signatures))}}));
            if (!audit(config.state, t, "hub", Object{{"account", Value(account.name)}, {"generation", Value(listing.generation)}})) { respond(res, 503, "unavailable"); return; }
            res.status = 200;
            res.content_type = "application/json";
            res.body.assign(body.begin(), body.end());
            return;
        }
        const std::string name = req.path.substr(kListingPath.size() + 1);
        const auto entry = std::find_if(listing.files.begin(), listing.files.end(), [&](const ListingFile& e) { return e.file == name; });
        if (!feed_file_name_valid(name) || entry == listing.files.end()) { deny(res, 404, "not-found", account.name, req, t); return; }
        const std::string file = platform::join(platform::join(feed->second, "hub"), name);
        if (!platform::read_file_bounded(file, entry->size, res.body) || res.body.size() != entry->size) {
            res.body.clear();
            deny(res, 404, "unreadable", account.name, req, t);
            return;
        }
        (void)answer_file(req, res, entry->sha256, "hub-fetch", Object{{"account", Value(account.name)}, {"file", Value(name)}, {"size", Value(entry->size)}}, account.name, t);
    }

    bool entitled(const FeedAccount& a, std::string_view access) const { return std::find(a.classes.begin(), a.classes.end(), access) != a.classes.end(); }

    void handle(const http::Request& req, http::Response& res) {
        const std::int64_t t = now();
        FeedAccount account;
        if (!admit(req, res, account, t)) return;
        std::string error;
        if (req.path == "/v1/index") {
            Array feeds, classes, licensed, offers;
            bool licensed_held = false;
            // the engine that asks, so an account without the licensed class learns the size of the package it would take and nothing else of it
            const std::string_view engine_version = req.header("jage-engine-version"), engine_commit = req.header("jage-engine-commit");
            core::SemVer named_version;
            // a commit or "unknown", with engine modules followed by "-m<12 hex>" (core::engine_key)
            const bool engine_named = engine_version.size() <= 64 && core::parse_semver(engine_version, named_version) && (feed_keep_commit_valid(engine_commit) || engine_commit_unknown(engine_commit));
            for (const auto& [access, folder] : config.feeds) {
                // a class the account lacks is not read, the licensed class's platforms apart
                if (!entitled(account, access) && access != "licensed") continue;
                FeedFiles f;
                (void)read_class(access, folder, f, error);
                if (!entitled(account, access)) {
                    // the licensed class is known to every engine: an account without it learns its platforms, never a vendor class
                    if (access == "licensed") {
                        for (const std::string& p : f.platforms) {
                            licensed.emplace_back(p);
                            const FeedEntry* pick = engine_named ? choose_export_for(f.export_entries, p, engine_version, engine_commit) : nullptr;
                            if (pick != nullptr) offers.emplace_back(Object{{"platform", Value(p)}, {"size", Value(pick->size)}});
                        }
                    }
                    continue;
                }
                if (access == "licensed") licensed_held = true;
                // a class folder of project packages alone is listed on the package route only; an index.json that does not read leaves the class out of this route only
                if (!f.exports) {
                    if (!f.export_error.empty())
                        (void)audit(config.state, t, "error", Object{{"account", Value(account.name)}, {"class", Value(access)}, {"reason", Value(f.export_error)}});
                    continue;
                }
                Object entry{{"class", Value(access)}, {"index", Value(f.text)}, {"signature", Value(f.signatures.front())}};
                if (f.signatures.size() > 1) entry.emplace_back("next_signature", Value(f.signatures[1]));
                feeds.emplace_back(std::move(entry));
                classes.emplace_back(access);
            }
            Object o{{"format", Value(kViewFormat)}, {"version", Value(std::int64_t{1})}, {"account", Value(account.name)}, {"feeds", Value(std::move(feeds))}};
            if (!licensed_held && !licensed.empty()) {
                o.emplace_back("licensed_platforms", Value(std::move(licensed)));
                o.emplace_back("licensed_offers", Value(std::move(offers)));
            }
            if (!audit(config.state, t, "index", Object{{"account", Value(account.name)}, {"classes", Value(std::move(classes))}})) { respond(res, 503, "unavailable"); return; }
            const std::string text = core::json::write(Value(std::move(o)));
            res.status = 200;
            res.content_type = "application/json";
            res.body.assign(text.begin(), text.end());
            return;
        }
        if (req.path == kPackageIndexPath) {
            Array feeds, classes, licensed;
            bool licensed_held = false;
            for (const auto& [access, folder] : config.feeds) {
                if (!entitled(account, access) && access != "licensed") continue;
                FeedFiles f;
                (void)read_class(access, folder, f, error);
                if (!entitled(account, access)) {
                    // the names the licensed class offers, never its versions, files or anything of a vendor class
                    if (access == "licensed") for (const std::string& n : f.names) licensed.emplace_back(n);
                    continue;
                }
                if (access == "licensed") licensed_held = true;
                if (!f.packages) {
                    if (!f.package_error.empty())
                        (void)audit(config.state, t, "error", Object{{"account", Value(account.name)}, {"class", Value(access)}, {"reason", Value(f.package_error)}});
                    continue;
                }
                Object entry{{"class", Value(access)}, {"index", Value(f.package_text)}, {"signature", Value(f.package_signatures.front())}};
                if (f.package_signatures.size() > 1) entry.emplace_back("next_signature", Value(f.package_signatures[1]));
                feeds.emplace_back(std::move(entry));
                classes.emplace_back(access);
            }
            Object o{{"format", Value(kPackageViewFormat)}, {"version", Value(std::int64_t{1})}, {"account", Value(account.name)}, {"feeds", Value(std::move(feeds))}};
            if (!licensed_held && !licensed.empty()) o.emplace_back("licensed_packages", Value(std::move(licensed)));
            if (!audit(config.state, t, "package-index", Object{{"account", Value(account.name)}, {"classes", Value(std::move(classes))}})) { respond(res, 503, "unavailable"); return; }
            const std::string text = core::json::write(Value(std::move(o)));
            res.status = 200;
            res.content_type = "application/json";
            res.body.assign(text.begin(), text.end());
            return;
        }
        if (req.path == kListingPath || req.path.starts_with(std::string(kListingPath) + "/")) { tool_listing(req, res, account, t); return; }
        if (!req.path.starts_with(kPackagesPath)) { deny(res, 404, "not-found", account.name, req, t); return; }
        // /v1/packages/<class>/<file>: the file is looked up by name in either index of that class, never joined from the request into a path
        const std::string rest = req.path.substr(kPackagesPath.size());
        const std::size_t slash = rest.rfind('/');
        const std::string access = slash == std::string::npos ? std::string() : rest.substr(0, slash), name = slash == std::string::npos ? rest : rest.substr(slash + 1);
        if (!valid_access_class(access, error) || !(feed_file_name_valid(name) || package_feed_file_name_valid(name))) { deny(res, 404, "path", account.name, req, t); return; }
        // a class the account lacks is not looked into: its answer is the 404 of a file that does not exist
        if (!entitled(account, access)) { deny(res, 404, "not-entitled", account.name, req, t); return; }
        const auto feed = std::find_if(config.feeds.begin(), config.feeds.end(), [&](const auto& f) { return f.first == access; });
        FeedFiles f;
        const bool known = feed != config.feeds.end() && read_class(access, feed->second, f, error);
        const auto file = std::find_if(f.files.begin(), f.files.end(), [&](const FeedFiles::File& x) { return x.name == name; });
        const bool listed = known && file != f.files.end();
        if (listed) {
            // read whole into memory, never larger than the size its index names, and never through a link
            const std::string path = platform::join(feed->second, name);
            if (platform::is_link(path) || !platform::read_file_bounded(path, file->size, res.body) || res.body.size() != file->size) {
                res.body.clear();
                deny(res, 404, "unreadable", account.name, req, t);
                return;
            }
            (void)answer_file(req, res, file->sha256, "fetch", Object{{"account", Value(account.name)}, {"class", Value(access)}, {"file", Value(name)}, {"size", Value(file->size)}}, account.name, t);
            return;
        }
        deny(res, 404, "not-found", account.name, req, t);
    }
};

FeedService::FeedService() : impl_(std::make_unique<Impl>()) {}
FeedService::~FeedService() = default;
std::uint16_t FeedService::port() const noexcept { return impl_->server.port(); }
bool FeedService::secure() const noexcept { return impl_->server.secure(); }

void FeedService::answer(const http::Request& request, http::Response& response) {
    response = http::Response{};
    impl_->handle(request, response);
}

bool FeedService::start(const FeedServiceConfig& config, std::string_view bind_address, std::uint16_t port, std::string& error) {
    Impl& s = *impl_;
    if (!ipv4_address(bind_address)) {
        error = "--bind takes an IPv4 address: 127.0.0.1 for this machine (behind a TLS terminator), 0.0.0.0 or one interface's address with --tls-p12; " + std::string(bind_address) + " is none";
        return false;
    }
    if (config.tls_pkcs12.empty() && !http::is_loopback_host(bind_address)) {
        error = "refusing to serve without TLS on " + std::string(bind_address) + ": tokens would cross the network in the clear; give --tls-p12, or bind to 127.0.0.1 behind a TLS terminator";
        return false;
    }
    if (config.listing_keys.size() > 3 || !std::all_of(config.listing_keys.begin(), config.listing_keys.end(), detail::hex64)) {
        error = "JAGE_FEED_LISTING_PUBLIC_KEYS takes up to three public keys of 64 lowercase hex digits separated by a semicolon";
        return false;
    }
    if (config.feeds.empty()) { error = "the service has no feed: --feed <class>=<folder>"; return false; }
    if (config.requests_per_minute == 0 || config.failures_per_minute == 0) { error = "the rate limits are at least 1"; return false; }
    std::vector<std::string> classes, folders;
    for (const auto& [access, folder] : config.feeds) {
        if (!valid_access_class(access, error)) return false;
        if (std::find(classes.begin(), classes.end(), access) != classes.end()) { error = "the class " + access + " has two feeds"; return false; }
        const std::string norm = platform::normalize_as_used(folder);
        if (std::find(folders.begin(), folders.end(), norm) != folders.end()) { error = "the folder " + norm + " is the feed of two classes: every class has a feed of its own"; return false; }
        FeedFiles f;
        if (!read_class(access, norm, f, error)) return false;
        classes.push_back(access);
        folders.push_back(norm);
    }
    if (config.state.empty()) { error = "the service has no state folder: --state <dir>"; return false; }
    if (!private_state(config.state, error)) return false;
    std::vector<FeedAccount> accounts;
    if (!load_accounts(config.state, accounts, error)) return false;
    s.config = config;
    for (std::size_t i = 0; i < folders.size(); ++i) s.config.feeds[i].second = folders[i];
    // the listener imports the bundle at listen, so no copy of the key or its password outlives the start
    platform::wipe(s.config.tls_pkcs12);
    platform::wipe(s.config.tls_password);
    http::TlsIdentity identity;
    const platform::WipeOnExit wipe_bundle(identity.pkcs12), wipe_password(identity.password);
    identity.pkcs12 = config.tls_pkcs12;
    identity.password = config.tls_password;
    return s.server.listen(bind_address, port, config.tls_pkcs12.empty() ? nullptr : &identity, error);
}

void FeedService::serve(const std::atomic<bool>& stop) {
    Impl& s = *impl_;
    http::ServerOptions options;
    options.max_body_bytes = 0;
    options.workers = s.config.workers != 0 ? s.config.workers : 4;
    const http::Handler handler = [&s](const http::Request& req, http::Response& res) { s.handle(req, res); };
    // a body is never read: the head takes the handler's path (401, the account's rate, 405) with the handler's answers, then 413 for a GET with a body
    const http::HeadCheck check = [&s](const http::Request& req, std::uint64_t length, http::Response& answer) {
        if (req.method == "GET" && length == 0) return 0;
        const std::int64_t t = s.now();
        FeedAccount account;
        if (!s.admit(req, answer, account, t)) return answer.status;
        s.deny(answer, 413, "body", account.name, req, t);
        return 413;
    };
    s.server.run(handler, check, options, [&] { return stop.load(); });
}

bool feed_accounts(std::string_view state, std::vector<FeedAccount>& out, std::string& error) { return load_accounts(state, out, error); }

bool change_feed_account(std::string_view state, FeedAccountChange change, std::string_view name, std::string_view access, std::string_view by, std::int64_t now, std::string& error) {
    if (!account_name(name)) { error = "an account's name is lower-case letters, digits, '.', '_', '@' and '-', at most 64, starting with a letter or digit"; return false; }
    if (by.empty()) { error = "--by names the operator who makes the change, for the audit"; return false; }
    if ((change == FeedAccountChange::Grant || change == FeedAccountChange::Revoke) && !valid_access_class(access, error)) return false;
    platform::FileLock lock;
    if (!lock_accounts(state, lock, error)) return false;
    std::vector<FeedAccount> list;
    if (!load_accounts(state, list, error)) return false;
    const auto it = std::find_if(list.begin(), list.end(), [&](const FeedAccount& a) { return a.name == name; });
    const char* event = "";
    if (change == FeedAccountChange::Add) {
        if (it != list.end()) { error = "the account " + std::string(name) + " is there already"; return false; }
        list.push_back(FeedAccount{std::string(name), {}, {}, 0});
        event = "account-add";
    } else {
        if (it == list.end()) { error = "no account is named " + std::string(name); return false; }
        if (change == FeedAccountChange::Remove) { list.erase(it); event = "account-remove"; }
        else if (change == FeedAccountChange::Grant) {
            if (std::find(it->classes.begin(), it->classes.end(), access) != it->classes.end()) { error = std::string(name) + " holds " + std::string(access) + " already"; return false; }
            it->classes.emplace_back(access);
            std::sort(it->classes.begin(), it->classes.end());
            event = "grant";
        } else {
            if (std::erase(it->classes, std::string(access)) == 0) { error = std::string(name) + " does not hold " + std::string(access); return false; }
            event = "revoke";
        }
    }
    // the audit line first: a change it does not record is not made
    Object fields{{"account", Value(std::string(name))}, {"by", Value(std::string(by))}};
    if (change == FeedAccountChange::Grant || change == FeedAccountChange::Revoke) fields.emplace_back("class", Value(std::string(access)));
    if (!audit(state, now, event, std::move(fields))) { error = "cannot write the audit " + audit_path(state); return false; }
    return save_accounts(state, list, error);
}

bool issue_feed_token(std::string_view state, std::string_view name, std::uint32_t days, std::string_view by, std::int64_t now, std::string& token, std::int64_t& expires, std::string& error) {
    token.clear();
    if (by.empty()) { error = "--by names the operator who issues the token, for the audit"; return false; }
    if (days == 0 || days > 366) { error = "a token lasts 1 to 366 days"; return false; }
    if (sodium_init() < 0) { error = "the random source is not available"; return false; }
    platform::FileLock lock;
    if (!lock_accounts(state, lock, error)) return false;
    std::vector<FeedAccount> list;
    if (!load_accounts(state, list, error)) return false;
    const auto it = std::find_if(list.begin(), list.end(), [&](const FeedAccount& a) { return a.name == name; });
    if (it == list.end()) { error = "no account is named " + std::string(name); return false; }
    std::array<std::uint8_t, 32> random{};
    randombytes_buf(random.data(), random.size());
    std::string fresh;
    static constexpr char digits[] = "0123456789abcdef";
    for (const std::uint8_t b : random) { fresh.push_back(digits[static_cast<std::size_t>(b >> 4)]); fresh.push_back(digits[static_cast<std::size_t>(b & 15)]); }
    sodium_memzero(random.data(), random.size());
    it->token_sha256 = core::sha256(fresh).hex();
    it->token_expires = now + static_cast<std::int64_t>(days) * 86400;
    expires = it->token_expires;
    if (!audit(state, now, "token", Object{{"account", Value(std::string(name))}, {"by", Value(std::string(by))}, {"expires", Value(utc(expires))}})) { error = "cannot write the audit " + audit_path(state); return false; }
    if (!save_accounts(state, list, error)) return false;
    token = std::move(fresh);
    return true;
}

}  // namespace jage::build
