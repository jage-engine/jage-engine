// The feeds a user reads, their verified views, installs from them and the state of every platform (manual 28, "Feeds").
#include <algorithm>
#include <atomic>
#include <functional>
#include <map>
#include <set>
#include <span>

#include "json_members.hpp"
#include "package_internal.hpp"
#include "jage/assets/http.hpp"
#include "jage/build/engine_parts.hpp"
#include "jage/build/feed.hpp"
#include "jage/core/json.hpp"
#include "jage/core/sha256.hpp"
#include "jage/core/version.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/secret.hpp"
#include "jage/platform/time.hpp"
#include "jage/platform/tls.hpp"

namespace jage::build {
namespace {

namespace http = assets::http;
using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;

constexpr std::string_view kSourcesFormat = "jage-export-feeds";
constexpr std::string_view kViewFormat = "jage-export-feed-view";
constexpr std::uint64_t kMaxViewBytes = std::uint64_t{16} << 20;

std::string sources_path(std::string_view home) { return platform::join(detail::package_home(home), "feeds.json"); }

bool source_name(std::string_view s) {
    return !s.empty() && s.size() <= 64 && std::all_of(s.begin(), s.end(), [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-'; });
}

bool hex64(std::string_view s) { return s.size() == 64 && std::all_of(s.begin(), s.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); }); }

std::string without_slash(std::string_view s) {
    while (s.size() > 1 && s.back() == '/') s.remove_suffix(1);
    return std::string(s);
}

std::string utc(std::int64_t seconds) {
    constexpr std::int64_t kMaxSeconds = 9000000000LL;  // the year 2255: no multiplication below can overflow
    char buf[21];
    platform::format_utc(std::clamp(seconds, -kMaxSeconds, kMaxSeconds) * 1000000000LL, buf);
    return buf;
}

}  // namespace

std::string feed_token_remedy(std::string_view path) {
    if (platform::is_link(path)) return "name the file itself, not the link " + std::string(path);
    if (!platform::exists(path) || !platform::is_regular_file(path) || platform::is_owner_only(path)) return {};
#if defined(_WIN32)
    // the reset first (an explicit entry survives the second command alone), the owner last; the account by SID, the same in cmd and PowerShell
    const std::string quoted = "icacls \"" + std::string(path) + "\" ", sid = "*" + platform::process_user_sid();
    return quoted + "/reset, then " + quoted + "/inheritance:r /grant:r \"" + sid + ":F\", then " + quoted + "/setowner \"" + sid + "\"";
#else
    return "chmod 600 \"" + std::string(path) + "\"";
#endif
}

namespace {
// the reason a token or access file is refused before its bytes are read, with feed_token_remedy's command where one helps
std::string access_refusal(std::string_view path, std::string_view kind = "the access file") {
    const std::string where = std::string(kind) + " " + std::string(path);
    if (!platform::exists(path) && !platform::is_link(path)) return "cannot read " + where;
    if (platform::is_link(path)) return where + " is a link: name the file itself";
    if (!platform::is_regular_file(path)) return where + " is no regular file (a folder, a pipe, a device or an archive's entry): name a file of your own";
    if (platform::is_owner_only(path)) return where + " is larger than " + std::to_string(kMaxAccessBytes) + " bytes, which no token or access file is";
    return where + " may be read by others than its owner, or is another user's: on a file of your own, " + feed_token_remedy(path);
}

// a file saved from a mail or copied from a stick carries its folder's access: rewritten as a new file of this user's alone, never through a link
void narrow_access_file(std::string_view path) {
    if (!platform::exists(path) || platform::is_link(path) || platform::is_owner_only(path)) return;
    std::vector<std::uint8_t> bytes;
    if (!platform::read_file_bounded(path, kMaxAccessBytes, bytes) || bytes.empty() || bytes[0] != '{') return;
    const std::string next = std::string(path) + ".next-" + std::to_string(platform::current_process_id());
    (void)platform::remove_file(next);
    if (!platform::create_private(next, bytes) || !platform::rename(next, path)) (void)platform::remove_file(next);
    platform::wipe(bytes);
}

// the token, the pin and the feed of an access file's bytes
bool parse_feed_access(std::span<const std::uint8_t> bytes, std::string_view path, FeedAccess& out, std::string& error);

// the token, and the pin an access file names; an access file only for the feed it names and before it expires
bool read_token(const FeedSource& s, std::string& token, std::string& pin, std::string& error) {
    return read_feed_token(s, platform::wall_ns() / 1000000000LL, token, pin, nullptr, error);
}
}  // namespace

bool read_feed_token(const FeedSource& s, std::int64_t now, std::string& token, std::string& pin, FeedAccess* access_out, std::string& error) {
    if (access_out != nullptr) *access_out = FeedAccess{};
    if (s.token_file.empty()) { error = "the feed " + s.location + " is a feed service and needs an access token: --token-file <file>, or JAGE_EXPORT_TOKEN naming the file"; return false; }
    // one checked read serves a plain token file and an access file alike: one others may read is refused before a byte is used
    std::vector<std::uint8_t> bytes;
    const platform::WipeOnExit wipe_bytes(bytes);
    if (!platform::read_owner_only_bounded(s.token_file, kMaxAccessBytes, bytes)) { error = access_refusal(s.token_file, "the token file"); return false; }
    if (!bytes.empty() && bytes[0] == '{') {
        FeedAccess access;
        if (!parse_feed_access(bytes, s.token_file, access, error)) return false;
        if (without_slash(access.feed) != without_slash(s.location)) { error = "the access file " + s.token_file + " is for the feed " + access.feed + ", not " + s.location + ": its token goes to no other feed"; return false; }
        if (access.expires <= now) { error = "the access file " + s.token_file + " of " + access.account + " expired on " + utc(access.expires) + ": ask for a new one"; return false; }
        token = std::move(access.token);
        pin = std::move(access.pin);
        if (access_out != nullptr) {
            access_out->feed = access.feed;
            access_out->account = access.account;
            access_out->expires = access.expires;
        }
        return true;
    }
    std::string text(bytes.begin(), bytes.end());
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r' || text.back() == ' ')) text.pop_back();
    if (text.empty() || text.size() > 256 || text.find_first_of(" \t\r\n") != std::string::npos) { error = "the token file " + s.token_file + " holds no access token"; return false; }
    token = std::move(text);
    pin.clear();
    return true;
}

namespace {

// the token and the certificate's pin of a request to the service, or why none is sent
bool request_access(const FeedSource& s, std::string& token, std::string& pin, std::string& error) {
    std::string access_pin;
    if (!check_feed_url(s.location, error) || !read_token(s, token, access_pin, error)) return false;
    if (s.location.starts_with("https://") && !platform::tls_available()) {
        error = http::https_refusal("ask whoever runs the feed " + s.location + " for the file, which jage engine install and jage export install take with --from <file>, "
                                    "or reach the feed through a TLS terminator on this machine, http://127.0.0.1:<port>");
        return false;
    }
    if (!s.pin.empty() && !access_pin.empty() && s.pin != access_pin) {
        error = "--pin " + s.pin + " differs from the pin of the access file " + s.token_file + ": give one of them";
        return false;
    }
    pin = s.pin.empty() ? access_pin : s.pin;
    return true;
}

std::string untrusted_certificate(const FeedSource& s, const std::string& pin) {
    const platform::TlsMissing lack = pin.empty() ? platform::tls_missing() : platform::TlsMissing{};
    return "the feed service " + s.location + " answers with a certificate that does not verify (untrusted, or not the pinned one): refused" + (lack.any() ? "; " + lack.sentence() : "");
}

std::string status_refusal(const FeedSource& s, const std::string& path, int status) {
    if (status == 401) return "the feed service " + s.location + " refused the access token of " + s.token_file + ": it is unknown or expired, ask for a new one";
    if (status == 404) return "the feed service " + s.location + " has no " + path + " for this account";
    if (status == 429 || status == 503) return "the feed service " + s.location + " is busy for this account (" + std::to_string(status) + "): try again in a minute";
    return "the feed service " + s.location + " answered " + std::to_string(status) + " for " + path;
}

bool get(const FeedSource& s, const std::string& path, std::uint64_t max_bytes, http::Response& res, std::string& error, bool* unreachable = nullptr,
         std::function<bool(std::uint64_t, std::uint64_t)> on_body = {}, std::int64_t deadline_ns = 0, std::vector<http::Header> headers = {}) {
    http::Options o;
    if (!request_access(s, o.bearer, o.tls_pin, error)) return false;
    o.timeout_ms = 60000;
    o.connect_timeout_ms = 10000;
    o.deadline_ns = deadline_ns;
    o.max_response_bytes = max_bytes;
    o.on_body = std::move(on_body);
    o.headers = std::move(headers);
    if (!http::request("GET", s.location + path, {}, res, o)) {
        // a certificate that does not verify is a refusal, never a feed that is merely away
        if (res.tls_failed) { error = untrusted_certificate(s, o.tls_pin); return false; }
        // an answer larger than its route takes came from a service that answered: a refusal, never a feed that is merely away
        if (res.status != 0 && (res.content_length > max_bytes || res.body.size() >= max_bytes)) {
            error = "the feed service " + s.location + " answers " + path + " with more than " + std::to_string(max_bytes) + " bytes, which this reader does not take: refused";
            return false;
        }
        if (unreachable != nullptr) *unreachable = true;
        error = res.stalled ? "the feed service " + s.location + " sent nothing for " + std::to_string(o.timeout_ms / 1000) + " s while answering " + path + ": the request was given up"
                            : "the feed service " + s.location + " does not answer";
        return false;
    }
    if (res.status == 200) return true;
    error = status_refusal(s, path, res.status);
    return false;
}

bool verification_refused(const std::string& why) { return why.find("does not verify") != std::string::npos || why.find("verifies with no key") != std::string::npos; }

// a client's own order of the classes a feed offers: a vendor class, then licensed, then public; never the order a service sends
int class_rank(std::string_view access) { return access.starts_with("nda:") ? 0 : access == "licensed" ? 1 : 2; }

// what a feed client keeps in the download folder, told from the tool home's archives there
constexpr std::string_view kFeedDownload = "feed-";
constexpr std::int64_t kStaleDownloadNs = std::int64_t{7} * 24 * 3600 * 1000000000;
constexpr int kDownloadTries = 5;

// partial files and locks no call came back for in seven days
void sweep_downloads(const std::string& folder) {
    std::vector<platform::FileInfo> files;
    if (!platform::list_directory(folder, files)) return;
    for (const platform::FileInfo& f : files)
        if (!f.directory && f.name.starts_with(kFeedDownload) && !f.name.ends_with(".lock") && platform::wall_ns() - f.modified_ns > kStaleDownloadNs) (void)platform::remove_file(platform::join(folder, f.name));
}

Value source_json(const FeedSource& s) {
    Object o{{"name", Value(s.name)}, {"location", Value(s.location)}};
    if (!s.token_file.empty()) o.emplace_back("token_file", Value(s.token_file));
    if (!s.pin.empty()) o.emplace_back("pin", Value(s.pin));
    return Value(std::move(o));
}

bool write_sources(std::string_view home, const std::vector<FeedSource>& list, std::string& error) {
    Array a;
    for (const FeedSource& s : list) a.push_back(source_json(s));
    const std::string file = sources_path(home);
    if (!detail::private_home(home, error)) return false;
    if (!platform::write_text(file, core::json::write(Value(Object{{"format", Value(kSourcesFormat)}, {"version", Value(std::int64_t{1})}, {"feeds", Value(std::move(a))}})))) {
        error = "cannot write " + file;
        return false;
    }
    return true;
}

}  // namespace

namespace detail {

// the key file of one vendor class serves that class only
std::string key_for(std::span<const std::string> key_files, std::string_view access) {
    if (!access.starts_with("nda:")) return {};
    for (const std::string& f : key_files) {
        ExportKey key;
        std::string error;
        if (!f.empty() && read_export_key_file(f, key, error) && key.access == access) return f;
    }
    return {};
}

bool service_get(const FeedSource& s, std::string_view path, std::uint64_t max_bytes, std::vector<std::uint8_t>& body, int& status, std::string& error, bool* unreachable,
                 std::int64_t deadline_ns) {
    http::Response res;
    if (unreachable != nullptr) *unreachable = false;
    const bool ok = get(s, std::string(path), max_bytes, res, error, unreachable, {}, deadline_ns);
    status = res.status;
    if (ok) body = std::move(res.body);
    return ok;
}
Download::~Download() {
    if (!file.empty()) (void)platform::remove_file(file);
}

// the download itself: one process fetches a file, another that needs it waits for it; false with an empty `error` when the server's answer, in `r`, says why
static bool fetch_to_home(std::string_view home, const std::string& url, const std::string& name, std::uint64_t size, const std::string& sha256, http::DownloadOptions o, Download& out,
                          http::DownloadResult& r, std::string& error, ProgressSink* progress) {
    error.clear();
    if (!detail::private_home(home, error)) return false;
    const std::string folder = platform::join(detail::package_home(home), "downloads"), step = "download " + name;
    const std::string target = platform::join(folder, std::string(kFeedDownload) + sha256.substr(0, 16) + "-" + name);
    if (!platform::create_private_directories(folder)) { error = "cannot create " + folder; return false; }
    sweep_downloads(folder);
    if (!report_progress(progress, step, 0, size, error)) return false;
    for (bool busy = false; !out.lock.acquire(target + ".lock", &busy);) {
        if (!busy) { error = "cannot lock " + target + ".lock"; return false; }
        if (!report_progress(progress, step, 0, size, error)) return false;
        platform::sleep_ns(200000000);
    }
    std::atomic<bool> stop{false};
    o.expected_size = size;
    o.expected_sha256 = sha256;
    o.cancel = &stop;
    o.progress = [&](std::uint64_t done, std::uint64_t) {
        if (progress != nullptr && !stop.load() && !progress->report(step, done, size)) stop.store(true);
    };
    std::uint64_t had = 0;
    // a cut connection continues where it ended while each try brings bytes
    for (int i = 0; i < kDownloadTries; ++i) {
        const bool ok = http::download(url, target, o, r);
        if (stop.load()) {
            if (ok) out.file = target;
            error = std::string(kProgressStopped);
            return false;
        }
        if (ok) { out.file = target; return true; }
        platform::FileInfo partial;
        const std::uint64_t has = platform::stat(target + ".partial", partial) ? partial.size : 0;
        if (r.tls_failed || r.wrong_bytes || (r.status != 200 && r.status != 206) || has <= had) break;
        had = has;
    }
    return false;
}

bool fetch_file(std::string_view home, const FeedSource& s, const std::string& access, const std::string& name, std::uint64_t size, const std::string& sha256, Download& out, std::string& error,
                ProgressSink* progress, bool* needs_access) {
    if (needs_access != nullptr) *needs_access = false;
    const std::string path = "/v1/packages/" + access + "/" + name;
    http::DownloadOptions o;
    if (!request_access(s, o.bearer, o.tls_pin, error)) {
        if (std::string ignored; needs_access != nullptr) *needs_access = o.bearer.empty() && check_feed_url(s.location, ignored);
        return false;
    }
    http::DownloadResult r;
    if (fetch_to_home(home, s.location + path, name, size, sha256, o, out, r, error, progress)) return true;
    if (!error.empty()) return false;
    if (needs_access != nullptr) *needs_access = r.status == 401 || r.status == 403;
    if (r.tls_failed) error = untrusted_certificate(s, o.tls_pin);
    else if (r.wrong_bytes) error = "the feed service " + s.location + " sent " + name + " with another size or SHA-256 than its index names";
    else if (r.status == 0) error = "the feed service " + s.location + " does not answer";
    else if (r.status != 200 && r.status != 206) error = status_refusal(s, path, r.status);
    else error = r.error;
    return false;
}

bool fetch_player(std::string_view home, const PlayerList& list, const ListedPlayer& p, Download& out, std::string& error, ProgressSink* progress) {
    const std::string url = list.address + p.file;
    http::DownloadResult r;
    if (fetch_to_home(home, url, p.file, p.size, p.sha256, {}, out, r, error, progress)) return true;
    if (!error.empty()) return false;
    std::string why = r.wrong_bytes ? "the file there has another size or SHA-256 than this engine's list names"
                    : r.tls_failed  ? "the certificate of the server is not one this computer trusts"
                    : r.status == 0 ? "the server does not answer"
                    : r.status != 200 && r.status != 206 ? "the server answers with " + std::to_string(r.status) : r.error;
    error = player_purpose(p) + " (" + download_size(p.size) + ") did not load: " + why + ". Load " + url + " in a browser, on another computer if this one has no network, then install the file with jage export install --from <file>";
    return false;
}

bool fetch_archive(std::string_view home, const FeedSource& s, const FeedEntry& e, Download& out, std::string& error, ProgressSink* progress) {
    return fetch_file(home, s, e.access, e.file, e.size, e.sha256, out, error, progress);
}

bool fetch_archive_bytes(const FeedSource& s, const FeedEntry& e, std::vector<std::uint8_t>& body, std::string& error, ProgressSink* progress) {
    http::Response res;
    const std::string step = "download " + e.file;
    std::function<bool(std::uint64_t, std::uint64_t)> on_body;
    bool stopped = false;
    if (progress != nullptr) {
        if (!report_progress(progress, step, 0, e.size, error)) return false;
        on_body = [progress, &step, &e, &stopped](std::uint64_t received, std::uint64_t) {
            stopped = !progress->report(step, received, e.size);
            return !stopped;
        };
    }
    if (!get(s, "/v1/packages/" + e.access + "/" + e.file, e.size, res, error, nullptr, std::move(on_body))) {
        if (stopped) error = std::string(kProgressStopped);
        return false;
    }
    if (res.body.size() != e.size || detail::hash_hex(res.body) != e.sha256) { error = "the feed service " + s.location + " sent " + e.file + " with another size or SHA-256 than its index names"; return false; }
    body = std::move(res.body);
    return true;
}

}  // namespace detail

using detail::fetch_archive;
using detail::key_for;

bool is_feed_url(std::string_view s) noexcept { return s.starts_with("https://") || s.starts_with("http://"); }

bool check_feed_url(std::string_view url, std::string& error) {
    http::Url u;
    if (!http::parse_url(url, u) || u.host.empty()) { error = std::string(url) + " is no http(s) URL"; return false; }
    if (u.path.find('?') != std::string::npos || u.path.find('#') != std::string::npos) { error = std::string(url) + " carries a query: a feed is https://host[:port][/path]"; return false; }
    if (!u.secure && !http::is_loopback_host(u.host)) { error = std::string(url) + " is plain http to another machine, which would send the access token in the clear: use https"; return false; }
    return true;
}

std::string write_feed_access(const FeedAccess& a) {
    Object o{{"format", Value(kAccessFormat)}, {"version", Value(std::int64_t{1})}, {"feed", Value(a.feed)}, {"token", Value(a.token)}};
    if (!a.pin.empty()) o.emplace_back("pin", Value(a.pin));
    o.emplace_back("account", Value(a.account));
    o.emplace_back("expires", Value(a.expires));
    std::string text = core::json::write(Value(std::move(o)));
    return text.size() > kMaxAccessBytes ? std::string() : text;
}

bool read_feed_access(std::string_view path, FeedAccess& out, std::string& error) {
    out = FeedAccess{};
    std::vector<std::uint8_t> bytes;
    // one descriptor checks and reads it: a file anyone else may read is refused before a byte of the token is used
    if (!platform::read_owner_only_bounded(path, kMaxAccessBytes, bytes)) { error = access_refusal(path); return false; }
    return parse_feed_access(bytes, path, out, error);
}

namespace {
bool parse_feed_access(std::span<const std::uint8_t> bytes, std::string_view path, FeedAccess& out, std::string& error) {
    out = FeedAccess{};
    const std::string where = "the access file " + std::string(path);
    Value v;
    core::json::ParseError perr;
    std::string format;
    std::int64_t version = 0;
    if (!core::json::parse(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()), v, perr)) { error = where + " is no JSON: " + perr.message; return false; }
    if (!detail::object_at(v, where, error) || !detail::string_member(v, "format", where, format, error) || !detail::int_member(v, "version", where, version, error) ||
        !detail::string_member(v, "feed", where, out.feed, error) || !detail::string_member(v, "token", where, out.token, error) || !detail::string_member(v, "account", where, out.account, error) ||
        !detail::int_member(v, "expires", where, out.expires, error))
        return false;
    if (format != kAccessFormat || version != 1) { error = where + " is no " + std::string(kAccessFormat) + " of version 1"; return false; }
    out.pin = detail::string_or_empty(v, "pin");
    if (!check_feed_url(out.feed, error)) { error = where + ": " + error; return false; }
    out.feed = without_slash(out.feed);
    if (out.token.empty() || out.token.size() > 256 || out.token.find_first_of(" \t\r\n") != std::string::npos) { error = where + " holds no access token"; return false; }
    if (!out.pin.empty() && !hex64(out.pin)) { error = where + " names a pin that is no SHA-256 as 64 lower-case hex digits"; return false; }
    return true;
}
}  // namespace

bool feed_source_from_access(std::string_view path, std::string_view name, FeedSource& out, std::string& error) {
    out = FeedSource{};
    narrow_access_file(path);
    FeedAccess access;
    if (!read_feed_access(path, access, error)) return false;
    const std::string canonical = platform::canonical_path(path);
    out.name = name.empty() ? access.account : std::string(name);
    out.location = access.feed;
    out.token_file = canonical.empty() ? platform::normalize(path) : platform::normalize_as_used(canonical);
    return true;
}

bool read_feed_sources(std::string_view home, std::vector<FeedSource>& out, std::string& error) {
    out.clear();
    const std::string file = sources_path(home);
    const platform::EngineRootAccess own_list(platform::EngineRoot::FeedMemory, file, false);
    if (!platform::exists(file)) return true;
    Value v;
    std::string format;
    const Value* list = nullptr;
    if (!detail::read_json_file(file, v, error) || !detail::object_at(v, file, error) || !detail::string_member(v, "format", file, format, error) ||
        !detail::array_member(v, "feeds", file, list, error))
        return false;
    if (format != kSourcesFormat) { error = file + " is no " + std::string(kSourcesFormat); return false; }
    for (const Value& f : list->as_array()) {
        FeedSource s;
        if (!detail::object_at(f, file, error) || !detail::string_member(f, "name", file, s.name, error) || !detail::string_member(f, "location", file, s.location, error)) return false;
        s.token_file = detail::string_or_empty(f, "token_file");
        s.pin = detail::string_or_empty(f, "pin");
        out.push_back(std::move(s));
    }
    return true;
}

bool add_feed_source(std::string_view home, const FeedSource& source, std::string& error) {
    if (!source_name(source.name)) { error = "a feed's name is lower-case letters, digits and hyphens, at most 64"; return false; }
    FeedSource s = source;
    if (is_feed_url(s.location)) {
        s.location = without_slash(s.location);
        if (!check_feed_url(s.location, error)) return false;
        std::string token, pin;
        if (!read_token(s, token, pin, error)) return false;
        if (!s.pin.empty() && !hex64(s.pin)) { error = "--pin is the SHA-256 of the service's certificate as 64 lower-case hex digits"; return false; }
        const std::string token_path = platform::canonical_path(s.token_file);
        s.token_file = token_path.empty() ? platform::normalize(s.token_file) : platform::normalize_as_used(token_path);
    } else {
        if (!platform::is_directory(s.location)) { error = s.location + " is no folder and no https URL"; return false; }
        s.location = feed_location(s.location);
        if (!s.token_file.empty() || !s.pin.empty()) { error = "a folder feed takes no token and no pin"; return false; }
    }
    std::vector<FeedSource> list;
    if (!read_feed_sources(home, list, error)) return false;
    for (const FeedSource& x : list)
        if (x.name == s.name) { error = "a feed named " + s.name + " is there already: remove it first"; return false; }
    list.push_back(std::move(s));
    return write_sources(home, list, error);
}

bool remove_feed_source(std::string_view home, std::string_view name, std::string& error) {
    std::vector<FeedSource> list;
    if (!read_feed_sources(home, list, error)) return false;
    const auto it = std::find_if(list.begin(), list.end(), [&](const FeedSource& s) { return s.name == name; });
    if (it == list.end()) { error = "no feed is named " + std::string(name); return false; }
    const std::string location = it->location;
    list.erase(it);
    return write_sources(home, list, error) && forget_feed_generations(home, location, error);
}

bool resolve_feed(std::string_view home, std::string_view from, std::string_view token_file, std::string_view pin, FeedSource& out, std::string& error) {
    out = FeedSource{};
    if (is_feed_url(from)) {
        out.location = without_slash(from);
        if (!check_feed_url(out.location, error)) return false;
        out.token_file = std::string(token_file);
        if (out.token_file.empty()) (void)platform::get_env("JAGE_EXPORT_TOKEN", out.token_file);
        out.pin = std::string(pin);
        if (!out.pin.empty() && !hex64(out.pin)) { error = "--pin is the SHA-256 of the service's certificate as 64 lower-case hex digits"; return false; }
        return true;
    }
    if (source_name(from)) {
        std::vector<FeedSource> list;
        if (!read_feed_sources(home, list, error)) return false;
        for (const FeedSource& s : list)
            if (s.name == from) { out = s; return true; }
    }
    if (!platform::is_directory(from)) { error = std::string(from) + " is no configured feed (jage export feeds list), no folder feed and no URL"; return false; }
    out.location = feed_location(from);
    return true;
}

bool check_key_files(std::span<const std::string> key_files, std::vector<std::string>& problems) {
    bool all = true;
    for (const std::string& f : key_files) {
        if (f.empty()) continue;
        ExportKey key;
        std::string why;
        if (!read_export_key_file(f, key, why)) { problems.push_back("key file " + f + ": " + why); all = false; }
    }
    return all;
}

bool read_feed_view(std::string_view home, const FeedSource& source, std::span<const std::string> key_files, FeedView& out, std::string& error, bool remember, bool* unreachable, bool editor) {
    out = FeedView{};
    out.location = source.location;
    if (unreachable != nullptr) *unreachable = false;
    if (!is_feed_url(source.location)) {
        if (!platform::is_directory(source.location)) {
            if (unreachable != nullptr) *unreachable = true;
            error = "the folder feed " + source.location + " is not there";
            return false;
        }
        // a vendor class's folder without its key: the class its signature names is listed, nothing of the index is read
        const std::string access = feed_signature_class(source.location);
        const std::string key = key_for(key_files, access);
        if (access.starts_with("nda:") && key.empty() && !export_key_held(home, access)) { out.needs_key.push_back(access); return true; }
        FeedIndex index;
        if (!read_feed_index(source.location, key, home, index, error, editor)) {
            // the key kept for the class no longer verifies its index: a new key of the vendor, or a changed index; either way the class asks for its key file
            if (access.starts_with("nda:") && key.empty() && verification_refused(error)) { out.key_refused.emplace_back(access, error); return true; }
            return false;
        }
        if (!check_feed_generation(home, source.location, index, remember, error)) return false;
        out.classes.push_back(std::move(index));
        return true;
    }
    http::Response res;
    const std::vector<http::Header> engine{{"Jage-Engine-Version", std::string(core::version_name())}, {"Jage-Engine-Commit", engine_commit_name()}};
    if (!get(source, "/v1/index", kMaxViewBytes, res, error, unreachable, {}, http::small_answer_deadline(60000), engine)) return false;
    Value v;
    core::json::ParseError perr;
    const std::string where = source.location + "/v1/index";
    std::string format;
    const Value* feeds = nullptr;
    if (!core::json::parse(std::string_view(reinterpret_cast<const char*>(res.body.data()), res.body.size()), v, perr)) { error = where + " is no JSON: " + perr.message; return false; }
    if (!detail::object_at(v, where, error) || !detail::string_member(v, "format", where, format, error) || !detail::array_member(v, "feeds", where, feeds, error)) return false;
    if (format != kViewFormat) { error = where + " is no " + std::string(kViewFormat); return false; }
    out.account = detail::string_or_empty(v, "account");
    std::set<std::string> seen;
    for (const Value& f : feeds->as_array()) {
        std::string access, text, sig;
        if (!detail::object_at(f, where, error) || !detail::string_member(f, "class", where, access, error) || !detail::string_member(f, "index", where, text, error) ||
            !detail::string_member(f, "signature", where, sig, error))
            return false;
        std::vector<std::string> sigs{sig};
        if (const Value* next = f.find("next_signature"); next != nullptr && next->type() == Type::String) sigs.push_back(next->as_string());
        if (!valid_access_class(access, error)) return false;
        if (!seen.insert(access).second) { error = where + " names the class " + access + " twice"; return false; }
        const std::string key = key_for(key_files, access);
        if (access.starts_with("nda:") && key.empty() && !export_key_held(home, access)) { out.needs_key.push_back(access); continue; }
        FeedIndex index;
        if (!parse_feed_index(text, sigs, key, home, index, error, editor)) {
            if (access.starts_with("nda:") && key.empty() && verification_refused(error)) { out.key_refused.emplace_back(access, error); continue; }
            error = where + ", class " + access + ": " + error;
            return false;
        }
        if (index.access != access) { error = where + " serves the index of class " + index.access + " as the class " + access; return false; }
        if (!check_feed_generation(home, source.location, index, remember, error)) return false;
        out.classes.push_back(std::move(index));
    }
    std::stable_sort(out.classes.begin(), out.classes.end(), [](const FeedIndex& a, const FeedIndex& b) { return class_rank(a.access) != class_rank(b.access) ? class_rank(a.access) < class_rank(b.access) : a.access < b.access; });
    if (const Value* offers = v.find("licensed_platforms"); offers != nullptr && offers->type() == Type::Array)
        for (const Value& p : offers->as_array())
            if (p.type() == Type::String && detail::plain_package_name(p.as_string())) out.licensed_platforms.push_back(p.as_string());
    if (const Value* offers = v.find("licensed_offers"); offers != nullptr && offers->type() == Type::Array)
        for (const Value& o : offers->as_array()) {
            std::string platform_name, ignored;
            std::uint64_t size = 0;
            if (detail::string_member(o, "platform", "", platform_name, ignored) && detail::plain_package_name(platform_name) && detail::size_member(o, "size", "", size, ignored))
                out.licensed_sizes.emplace_back(std::move(platform_name), size);
        }
    return true;
}


bool install_engine_from_feed(std::string_view home, const FeedSource& source, const EngineInstallOptions& options, InstalledEngine& out, std::string& error, ProgressSink* progress) {
    out = InstalledEngine{};
    EngineInstallOptions o = options;
    o.home = std::string(home);
    if (!is_feed_url(source.location)) {
        o.from = source.location;
        if (!report_progress(progress, "install from " + source.location, 0, 0, error)) return false;
        return detail::install_engine_from(o, &source, progress, out, error);
    }
    FeedView view;
    if (!read_feed_view(home, source, {}, view, error, true)) return false;
    const FeedEntry* pick = nullptr;
    std::string access, why;
    // a commit is read against every class first, so one that names engines of two classes is refused
    std::vector<FeedEntry> all;
    if (!options.commit.empty()) for (const FeedIndex& c : view.classes) all.insert(all.end(), c.packages.begin(), c.packages.end());
    if (!all.empty() && choose_engine(all, options.commit, why, options.full) == nullptr) { error = "the feed " + source.location + " offers this account " + why; return false; }
    for (const FeedIndex& c : view.classes)
        if ((pick = choose_engine(c.packages, options.commit, why, options.full, options.version)) != nullptr) { access = c.access; break; }
    if (pick == nullptr) { error = "the feed " + source.location + " offers this account " + (why.empty() ? std::string("no class at all") : why); return false; }
    detail::Download download;
    if (!fetch_archive(home, source, *pick, download, error, progress)) return false;
    if (!report_progress(progress, "verify " + pick->file, 0, 0, error)) return false;
    InstalledEngine checked;
    std::vector<std::string> mismatches;
    if (!verify_engine_archive(download.file, checked, mismatches, error)) { error = pick->file + ": " + error; return false; }
    if (checked.manifest.access != access) { error = pick->file + " is an engine package of class " + checked.manifest.access + ", listed in the index of class " + access + ": refused"; return false; }
    o.from = download.file;
    o.commit.clear();
    o.version.clear();
    if (!report_progress(progress, "install " + pick->file, 0, 0, error)) return false;
    return detail::install_engine_from(o, &source, progress, out, error);
}

bool install_engine_from_feeds(std::string_view home, const EngineInstallOptions& options, InstalledEngine& out, std::string& error, ProgressSink* progress) {
    out = InstalledEngine{};
    std::vector<FeedSource> sources;
    if (!read_feed_sources(home, sources, error)) return false;
    const std::string commit = options.commit.empty() && options.version.empty() ? std::string("an engine") : "the engine " + (options.commit.empty() ? options.version : options.commit);
    EngineInstallOptions one = options;
    if (!options.version.empty() && options.commit.empty() && sources.size() > 1) {
        // a version two feeds give to two engines names neither
        std::vector<std::pair<std::string, std::string>> named;
        for (const FeedSource& source : sources) {
            FeedView view;
            std::string ignored;
            if (!read_feed_view(home, source, {}, view, ignored, false)) continue;
            for (const FeedIndex& c : view.classes)
                if (const FeedEntry* e = choose_engine(c.packages, {}, ignored, options.full, options.version); e != nullptr && std::ranges::find(named, e->engine_commit, &std::pair<std::string, std::string>::first) == named.end())
                    named.emplace_back(e->engine_commit, source.name);
        }
        if (named.size() > 1) {
            error = "the version " + options.version + " names " + std::to_string(named.size()) + " engines: " + named[0].first + " of the feed " + named[0].second + " and " + named[1].first + " of the feed " +
                    named[1].second + ", name one by --commit";
            return false;
        }
        if (named.size() == 1) one.commit = named[0].first;
    }
    std::string answers;
    for (const FeedSource& source : sources) {
        std::string why;
        if (install_engine_from_feed(home, source, one, out, why, progress)) return true;
        if (why == kProgressStopped) { error = std::move(why); return false; }
        answers += "\n  " + source.name + ": " + why;
    }
    error = sources.empty() ? "no feed is configured to install " + commit + " from: name an archive or a feed with --from, or add one with jage export feeds add"
                            : "no configured feed installs " + commit + ", name an archive or another feed with --from:" + answers;
    return false;
}

}  // namespace jage::build
