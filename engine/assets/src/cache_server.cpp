// Cache server: bearer tokens, a bounded LRU store, S3 behind it, https on macOS and Windows.
#include "jage/assets/cache_server.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <mutex>
#include <random>
#include <unordered_map>

#include "jage/assets/http.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/sha256.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/secret.hpp"

namespace jage::assets {
namespace {

bool is_hex64(std::string_view s) {
    if (s.size() != 64) return false;
    for (const char c : s) if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    return true;
}
// /d/<64 hex digits>
bool is_derivation_path(std::string_view path) { return path.starts_with("/d/") && is_hex64(path.substr(3)); }

std::string lower(std::string_view s) {
    std::string out(s);
    for (char& c : out) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 32);
    return out;
}

std::string_view trim(std::string_view s JAGE_LIFETIMEBOUND) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.remove_suffix(1);
    return s;
}

// Files <dir>/<2 hex>/<64 hex>; the least recently used go first past the size bound.
class DiskStore {
public:
    enum class Put : std::uint8_t { Stored, Same, Conflict, Failed };

    bool open(const std::string& dir, std::uint64_t max_bytes) {
        dir_ = dir;
        max_ = max_bytes;
        if (!platform::create_directories(dir_)) return false;
        struct Found { std::string hex; std::uint64_t size; std::int64_t modified; };
        std::vector<Found> found;
        std::vector<platform::FileInfo> shards;
        if (!platform::list_directory(dir_, shards)) return false;
        for (const platform::FileInfo& shard : shards) {
            if (!shard.directory || shard.name.size() != 2) continue;
            std::vector<platform::FileInfo> files;
            if (!platform::list_directory(platform::join(dir_, shard.name), files)) continue;
            for (const platform::FileInfo& f : files) {
                if (f.directory) continue;
                if (is_hex64(f.name) && f.name.compare(0, 2, shard.name) == 0) found.push_back(Found{f.name, f.size, f.modified_ns});
                else if (f.name.find(".tmp") != std::string::npos) (void)platform::remove_file(platform::join(platform::join(dir_, shard.name), f.name));  // unfinished write
            }
        }
        std::sort(found.begin(), found.end(), [](const Found& a, const Found& b) { return a.modified < b.modified || (a.modified == b.modified && a.hex < b.hex); });
        std::lock_guard<std::mutex> lock(m_);
        for (const Found& f : found) {
            index_[f.hex] = Entry{f.size, ++tick_, 0};
            by_tick_[tick_] = f.hex;
            bytes_ += f.size;
        }
        evict_locked();
        return true;
    }

    bool read(const std::string& hex, std::vector<std::uint8_t>& out) {
        if (!acquire(hex)) return false;
        const bool ok = platform::read_file(path(hex), out);
        release(hex);
        return ok;
    }
    bool size_of(const std::string& hex, std::uint64_t& size) {
        std::lock_guard<std::mutex> lock(m_);
        if (!touch_locked(hex)) return false;
        size = index_[hex].size;
        return true;
    }
    // One set of bytes per key: the same again is Same, other bytes are a Conflict.
    Put write(const std::string& hex, std::span<const std::uint8_t> data) {
        if (max_ != 0 && data.size() > max_) return Put::Failed;
        if (acquire(hex)) {
            std::vector<std::uint8_t> stored;
            const bool read_ok = platform::read_file(path(hex), stored);
            release(hex);
            if (read_ok) return stored.size() == data.size() && std::equal(stored.begin(), stored.end(), data.begin()) ? Put::Same : Put::Conflict;
        }
        const std::string p = path(hex);
        if (!platform::create_directories(std::string(platform::parent_path(p))) || !platform::write_file(p, data)) return Put::Failed;
        std::lock_guard<std::mutex> lock(m_);
        forget_orphan_locked(hex);
        const auto it = index_.find(hex);
        std::uint32_t readers = 0;
        if (it != index_.end()) { by_tick_.erase(it->second.tick); bytes_ -= it->second.size; readers = it->second.readers; }
        index_[hex] = Entry{data.size(), ++tick_, readers};
        by_tick_[tick_] = hex;
        bytes_ += data.size();
        evict_locked();
        return Put::Stored;
    }
    [[nodiscard]] std::uint64_t entries() const { std::lock_guard<std::mutex> lock(m_); return index_.size(); }
    [[nodiscard]] std::uint64_t bytes() const { std::lock_guard<std::mutex> lock(m_); return bytes_; }
    [[nodiscard]] std::uint64_t evictions() const { std::lock_guard<std::mutex> lock(m_); return evictions_; }

private:
    struct Entry { std::uint64_t size = 0, tick = 0; std::uint32_t readers = 0; };
    struct Orphan { std::string hex; std::uint64_t size; };
    [[nodiscard]] std::string path(const std::string& hex) const { return platform::join(platform::join(dir_, hex.substr(0, 2)), hex); }
    // Marks the entry in use, so eviction leaves its file alone until release.
    bool acquire(const std::string& hex) {
        std::lock_guard<std::mutex> lock(m_);
        if (!touch_locked(hex)) return false;
        ++index_[hex].readers;
        return true;
    }
    void release(const std::string& hex) {
        std::lock_guard<std::mutex> lock(m_);
        const auto it = index_.find(hex);
        if (it != index_.end() && it->second.readers > 0) --it->second.readers;
    }
    bool touch_locked(const std::string& hex) {
        const auto it = index_.find(hex);
        if (it == index_.end()) return false;
        by_tick_.erase(it->second.tick);
        it->second.tick = ++tick_;
        by_tick_[tick_] = hex;
        return true;
    }
    // A file Windows would not delete stays counted until a later try removes it.
    void retry_orphans_locked() {
        for (auto it = orphans_.begin(); it != orphans_.end();) {
            if (platform::remove_file(path(it->hex)) || !platform::exists(path(it->hex))) { bytes_ -= it->size; it = orphans_.erase(it); } else ++it;
        }
    }
    void forget_orphan_locked(const std::string& hex) {
        for (auto it = orphans_.begin(); it != orphans_.end(); ++it) if (it->hex == hex) { bytes_ -= it->size; orphans_.erase(it); return; }
    }
    void evict_locked() {
        retry_orphans_locked();
        for (auto next = by_tick_.begin(); max_ != 0 && bytes_ > max_ && next != by_tick_.end();) {
            const std::string hex = next->second;
            const auto it = index_.find(hex);
            if (it->second.readers > 0) { ++next; continue; }
            const std::uint64_t size = it->second.size;
            next = by_tick_.erase(next);
            index_.erase(it);
            if (platform::remove_file(path(hex)) || !platform::exists(path(hex))) bytes_ -= size; else orphans_.push_back(Orphan{hex, size});
            ++evictions_;
        }
    }
    mutable std::mutex m_;
    std::string dir_;
    std::unordered_map<std::string, Entry> index_;
    std::map<std::uint64_t, std::string> by_tick_;
    std::vector<Orphan> orphans_;
    std::uint64_t tick_ = 0, bytes_ = 0, max_ = 0, evictions_ = 0;
};

}  // namespace

bool parse_token_file(std::string_view text, std::vector<CacheToken>& out, std::string& error) {
    std::size_t line_no = 0;
    while (!text.empty()) {
        const std::size_t eol = text.find('\n');
        std::string_view line = trim(text.substr(0, eol));
        text = eol == std::string_view::npos ? std::string_view() : text.substr(eol + 1);
        ++line_no;
        if (line.empty() || line.front() == '#') continue;
        const std::size_t space = line.find_first_of(" \t");
        const std::string_view token = line.substr(0, space);
        const std::string_view mode = space == std::string_view::npos ? std::string_view("rw") : trim(line.substr(space));
        if (token.size() < 16) { error = "line " + std::to_string(line_no) + ": a token has at least 16 characters"; return false; }
        if (mode != "rw" && mode != "ro") { error = "line " + std::to_string(line_no) + ": the access is ro or rw"; return false; }
        out.push_back(CacheToken{std::string(token), mode == "rw"});
    }
    return true;
}

bool read_token_file(std::string_view path, std::vector<CacheToken>& out, std::string& error) {
    out.clear();
    std::vector<std::uint8_t> bytes;
    std::string text;
    const platform::WipeOnExit wipe_bytes(bytes), wipe_text(text);
    if (!platform::read_key_material("--token-file", path, std::uint64_t{1} << 20, bytes, error)) return false;
    const bool decoded = platform::key_file_text(bytes, text);
    const bool parsed = decoded && parse_token_file(text, out, error);
    if (!decoded) { error = "--token-file: the file is UTF-16 holding more than ASCII: write it as ASCII"; return false; }
    if (!parsed) { out.clear(); error = "--token-file: " + error; return false; }
    if (out.empty()) { error = "--token-file: the file holds no token"; return false; }
    return true;
}

std::string generate_cache_token() {
    static constexpr char digits[] = "0123456789abcdef";
    std::random_device rd;
    std::string token;
    for (int i = 0; i < 8; ++i) {
        const std::uint32_t word = rd();
        for (int shift = 28; shift >= 0; shift -= 4) token += digits[(word >> shift) & 15];
    }
    return token;
}

struct CacheServer::Impl {
    CacheServerConfig config;
    DiskStore disk;
    std::unique_ptr<S3Store> s3;
    http::Server server;
    std::atomic<std::uint64_t> hits{0}, misses{0}, puts{0}, denied{0}, s3_reads{0}, s3_writes{0};
    std::atomic<bool> answered{false};

    static std::string s3_key(const std::string& hex) { return hex.substr(0, 2) + "/" + hex; }

    int authorise(const http::Request& req) {
        if (req.path == "/health" || req.path.compare(0, 9, "/library/") == 0) return 0;
        if (config.open && req.method != "PUT") return 0;
        if (config.tokens.empty() && !config.open) return 0;  // loopback only: start() refuses any other address
        const std::string_view header = req.header("authorization");
        if (header.size() < 8 || lower(header.substr(0, 7)) != "bearer ") { ++denied; return 401; }
        const std::string_view presented = trim(header.substr(7));
        bool known = false, may_write = false;
        for (const CacheToken& t : config.tokens) {
            if (core::constant_time_equal(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(presented.data()), presented.size()), std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(t.token.data()), t.token.size()))) { known = true; may_write = may_write || t.write; }
        }
        if (!known) { ++denied; return 401; }
        if (req.method == "PUT" && !may_write) { ++denied; return 403; }
        return 0;
    }

    // From the head alone: the token, then the body. Only an upload, PUT /d/<hex>, takes one; its length limit is the server's.
    int check_head(const http::Request& req, std::uint64_t length) {
        if (const int refused = authorise(req); refused != 0) return refused;
        if (length == 0) return 0;
        if (req.method == "PUT") return is_derivation_path(req.path) ? 0 : 413;
        return req.method == "GET" || req.method == "HEAD" ? 413 : 405;
    }

    void handle(const http::Request& req, http::Response& res) {
        res.status = 400;
        if (req.path == "/health") { res.status = 200; res.content_type = "text/plain"; res.body = {'o', 'k'}; return; }
        if (!config.library.empty() && (req.method == "GET" || req.method == "HEAD") && req.path.compare(0, 9, "/library/") == 0) {
            const std::string file = req.path.substr(9);
            if (file.empty() || file.find_first_of("/\\:") != std::string::npos || file.find("..") != std::string::npos) return;
            res.status = platform::read_file(platform::join(config.library, file), res.body) ? 200 : 404;
            if (file == "index.json") res.content_type = "application/json";
            if (req.method == "HEAD") { res.content_length = res.body.size(); res.body.clear(); }
            return;
        }
        if (req.path == "/stats" && req.method == "GET") {
            const CacheServerStats s = stats();
            char buf[320];
            std::snprintf(buf, sizeof buf, "{\"hits\":%llu,\"misses\":%llu,\"puts\":%llu,\"evictions\":%llu,\"denied\":%llu,\"s3_reads\":%llu,\"s3_writes\":%llu,\"entries\":%llu,\"bytes\":%llu}",
                static_cast<unsigned long long>(s.hits), static_cast<unsigned long long>(s.misses), static_cast<unsigned long long>(s.puts), static_cast<unsigned long long>(s.evictions), static_cast<unsigned long long>(s.denied),
                static_cast<unsigned long long>(s.s3_reads), static_cast<unsigned long long>(s.s3_writes), static_cast<unsigned long long>(s.entries), static_cast<unsigned long long>(s.bytes));
            res.status = 200;
            res.content_type = "application/json";
            res.body.assign(buf, buf + std::strlen(buf));
            return;
        }
        // GET, PUT and HEAD /d/<hex>: content-addressed, the body is the derivation
        if (!is_derivation_path(req.path)) return;
        const std::string hex = req.path.substr(3);
        if (req.method == "GET") {
            if (disk.read(hex, res.body)) { ++hits; res.status = 200; return; }
            res.body.clear();
            if (s3 != nullptr) {
                ++s3_reads;
                const S3Store::Result r = s3->get(s3_key(hex), res.body);
                if (r == S3Store::Result::Ok) { ++hits; (void)disk.write(hex, res.body); res.status = 200; return; }
                res.body.clear();
                if (r == S3Store::Result::Error) { res.status = 502; return; }
            }
            ++misses;
            res.status = 404;
        } else if (req.method == "HEAD") {
            std::uint64_t size = 0;
            res.status = 404;
            if (disk.size_of(hex, size)) res.status = 200;
            else if (s3 != nullptr) {
                const S3Store::Result r = s3->head(s3_key(hex), size);
                res.status = r == S3Store::Result::Ok ? 200 : r == S3Store::Result::NotFound ? 404 : 502;
            }
            res.content_length = size;
        } else if (req.method == "PUT") {
            const DiskStore::Put put = disk.write(hex, req.body);
            if (put == DiskStore::Put::Conflict) {
                core::emit(core::Severity::Warning, "assets", "cache server: " + hex + " is stored with other bytes (" + core::sha256(req.body).hex() + " offered); derivations of one key must be identical");
                res.status = 409;
                return;
            }
            if (s3 != nullptr) {
                ++s3_writes;
                if (!s3->put(s3_key(hex), req.body)) { res.status = 502; return; }
            } else if (put == DiskStore::Put::Failed) {
                res.status = config.max_bytes != 0 && req.body.size() > config.max_bytes ? 507 : 500;
                return;
            }
            ++puts;
            res.status = 201;
        } else {
            res.status = 405;
        }
    }

    CacheServerStats stats() const {
        CacheServerStats s;
        s.hits = hits; s.misses = misses; s.puts = puts; s.denied = denied; s.s3_reads = s3_reads; s.s3_writes = s3_writes;
        s.evictions = disk.evictions(); s.entries = disk.entries(); s.bytes = disk.bytes();
        return s;
    }
};

CacheServer::CacheServer() : impl_(std::make_unique<Impl>()) {}
CacheServer::~CacheServer() = default;
std::uint16_t CacheServer::port() const noexcept { return impl_->server.port(); }
bool CacheServer::secure() const noexcept { return impl_->server.secure(); }
CacheServerStats CacheServer::stats() const { return impl_->stats(); }

void CacheServer::answer(const http::Request& request, http::Response& response) {
    response = http::Response{};
    if (const int refused = impl_->check_head(request, request.body.size()); refused != 0) { response.status = refused; return; }
    impl_->handle(request, response);
}

bool CacheServer::start(const CacheServerConfig& config, std::string_view bind_address, std::uint16_t port, std::string& error) {
    Impl& s = *impl_;
    if (config.tokens.empty() && !config.open && !http::is_loopback_host(bind_address)) {
        error = "refusing to serve without tokens on " + std::string(bind_address) + ": give --token-file, or --open to serve everyone who can reach it, or bind to 127.0.0.1";
        return false;
    }
    if (config.head_timeout_ms < 1 || config.idle_timeout_ms < 1) {
        error = "the head and idle timeouts are milliseconds of at least 1";
        return false;
    }
    s.config = config;
    // the listener imports the bundle at listen, so the server keeps no copy of the key or its password
    platform::wipe(s.config.tls_pkcs12);
    platform::wipe(s.config.tls_password);
    if (!s.disk.open(config.directory, config.max_bytes)) { error = "cannot use the cache directory " + config.directory; return false; }
    if (config.s3.configured()) s.s3 = std::make_unique<S3Store>(config.s3);
    http::TlsIdentity identity;
    const platform::WipeOnExit wipe_bundle(identity.pkcs12), wipe_password(identity.password);
    identity.pkcs12 = config.tls_pkcs12;
    identity.password = config.tls_password;
    return s.server.listen(bind_address, port, config.tls_pkcs12.empty() ? nullptr : &identity, error);
}

void CacheServer::serve(const std::atomic<bool>& stop, bool once) {
    Impl& s = *impl_;
    s.answered = false;
    http::ServerOptions options;
    options.max_body_bytes = s.config.max_body_bytes;
    options.workers = s.config.workers;
    options.head_timeout_ms = s.config.head_timeout_ms;
    options.idle_timeout_ms = s.config.idle_timeout_ms;
    const http::Handler handler = [&s, once](const http::Request& req, http::Response& res) {
        s.handle(req, res);
        if (once) s.answered = true;
    };
    const http::HeadCheck check = [&s](const http::Request& req, std::uint64_t length, http::Response&) { return s.check_head(req, length); };
    s.server.run(handler, check, options, [&] { return stop.load() || s.answered.load(); });
}

}  // namespace jage::assets
