#include "report_delivery.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <utility>
#include <vector>

#include "jage/assets/http.hpp"
#include "jage/core/json.hpp"
#include "jage/core/sha256.hpp"
#include "jage/core/version.hpp"
#include "jage/net/crypto.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/secret.hpp"
#include "jage/platform/time.hpp"
#include "jage/player/reports.hpp"

namespace jage::telemetry {
namespace {

constexpr std::int64_t second = 1000000000;
constexpr std::int64_t lifetime = 7 * 86400 * second;
constexpr std::size_t capacity = 8, max_bytes = 4 << 20;
constexpr std::string_view marker = "running";

std::string directory(std::string_view zone) {
    const auto home = platform::persistent_data_path();
    if (home.empty()) return {};
    return platform::join(home, zone.empty() ? "jage-reports" : "jage-zone-" + core::sha256(zone).hex());
}

bool report_file(const platform::FileInfo& f) {
    return !f.directory && !f.link && f.name.size() == 69 && f.name.ends_with(".json") &&
           f.name.find_first_not_of("0123456789abcdef") == 64;
}

bool read(const std::string& root, std::string_view file, std::size_t limit, std::string& text) {
    std::vector<std::uint8_t> bytes;
    if (!platform::read_file_below(root, file, limit, bytes) || bytes.empty()) return false;
    text.assign(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    return true;
}

std::string filename(std::string_view url, std::string_view body) {
    return core::sha256(std::string(url) + "\n" + std::string(body)).hex() + ".json";
}

std::int64_t delay(const assets::http::Response& response, std::int64_t fallback) {
    for (const auto& header : response.headers) {
        if (header.name != "retry-after") continue;
        std::int64_t seconds = 0;
        const auto* end = header.value.data() + header.value.size();
        const auto result = std::from_chars(header.value.data(), end, seconds);
        if (result.ec == std::errc{} && result.ptr == end)
            return std::clamp<std::int64_t>(seconds, 1, 3600) * second;
    }
    return fallback;
}

}  // namespace

std::string receipt() {
    std::array<std::uint8_t, 16> bytes{};
    net::random_bytes(bytes);
    return core::sha256(bytes).hex().substr(0, 32);
}

bool forget_reports() {
    const auto root = directory({});
    if (root.empty() || platform::is_link(root)) return false;
    if (!platform::exists(root)) return true;
    platform::FileLock owner;
    std::vector<platform::FileInfo> files;
    if (!owner.acquire(platform::join(root, "lock")) || !platform::list_directory(root, files)) return false;
    bool ok = true;
    for (const auto& file : files)
        if (report_file(file) && !platform::remove_file(platform::join(root, file.name))) ok = false;
    return ok;
}

Delivery::Delivery(std::string url, std::string zone, std::string token)
    : url_(std::move(url)), zone_(std::move(zone)), root_(directory(zone_)), token_(std::move(token)) {}

bool Delivery::start(std::string_view build, std::string_view crash, std::string_view crash_build) {
    if (root_.empty() || !platform::create_directories(root_) || platform::is_link(root_) ||
        !platform::set_file_mode(root_, 0700) || !owner_.acquire(platform::join(root_, "lock"))) return false;
    if (zone_.empty()) {
        restore();
    } else {
        std::string previous, limit;
        if (platform::get_env("JAGE_ZONE_STALL_SECONDS", limit)) {
            int value = 0;
            const auto* end = limit.data() + limit.size();
            const auto parsed = std::from_chars(limit.data(), end, value);
            if (parsed.ec == std::errc{} && parsed.ptr == end && value > 0) stall_seconds_ = std::min(value, 3600);
        }
        restore();
        if (!crash.empty()) {
            keep_locked("crash", std::string(crash), crash_build);
        } else if (read(root_, marker, 128, previous)) {
            const bool hash = previous.size() == 64 && previous.find_first_not_of("0123456789abcdef") == previous.npos;
            keep_locked("crash", "Previous zone process ended without a clean shutdown",
                        hash || previous == core::version_string() ? previous : scrub(previous));
        }
        if (!platform::write_text(platform::join(root_, marker), build.empty() ? core::version_string() : build)) return false;
    }
    return platform::start_thread_with_stack(platform::ThreadKind::Service, platform::kJobWorkerStackBytes, [](void* data) {
        static_cast<Delivery*>(data)->run();
    }, this, thread_);
}

Delivery::~Delivery() {
    if (!thread_.joinable) { platform::wipe(token_); return; }
    {
        const std::lock_guard lock(mutex_);
        stopping_ = true;
        changed_.notify_one();
    }
    platform::join_thread(thread_);
}

void Delivery::finish() {
    if (!zone_.empty()) (void)platform::remove_file(platform::join(root_, marker));
}

void Delivery::restore() {
    std::vector<platform::FileInfo> files;
    (void)platform::list_directory(root_, files);
    std::sort(files.begin(), files.end(), [](const auto& a, const auto& b) { return a.modified_ns < b.modified_ns; });
    const auto now = platform::wall_ns();
    for (const auto& f : files) {
        if (!report_file(f)) continue;
        std::string body;
        if (f.modified_ns < now - lifetime || f.modified_ns > now || queue_.size() == capacity ||
            !read(root_, f.name, max_bytes, body) || filename(url_, body) != f.name) {
            (void)platform::remove_file(platform::join(root_, f.name));
            continue;
        }
        queue_.push_back({std::move(body), f.name, f.modified_ns});
    }
}

bool Delivery::enqueue(std::string body) {
    const std::lock_guard lock(mutex_);
    if (stopping_ || !zone_.empty() || queue_.size() >= capacity || body.size() > max_bytes) return false;
    const auto file = filename(url_, body);
    if (!platform::write_text(platform::join(root_, file), body)) return false;
    queue_.push_back({std::move(body), file, platform::wall_ns()});
    changed_.notify_one();
    return true;
}

std::uint32_t Delivery::pending() {
    const std::lock_guard lock(mutex_);
    return static_cast<std::uint32_t>(queue_.size());
}

void Delivery::heartbeat() {
    const std::lock_guard lock(mutex_);
    pulse_ = platform::monotonic_ns();
}

void Delivery::issue(std::string_view kind, std::string message) {
    const std::lock_guard lock(mutex_);
    issue_locked(kind, std::move(message), core::game_identity().build);
}

void Delivery::issue_locked(std::string_view kind, std::string message, std::string_view build) {
    const auto now = platform::monotonic_ns();
    while (!recent_.empty() && recent_.front().first <= now - 60 * second) recent_.pop_front();
    if (recent_.size() >= 30 || queue_.size() >= 30 || stopping_) return;
    const auto key = std::string(kind) + ":" + message;
    if (std::any_of(recent_.begin(), recent_.end(), [&](const auto& item) { return item.second == key; })) return;
    recent_.emplace_back(now, key);
    const auto body = core::json::write_line(core::json::Object{
        {"version", 1}, {"id", receipt()}, {"kind", kind}, {"zone", zone_}, {"text", message},
        {"build", build.empty() ? core::version_string() : build}});
    queue_.push_back({body, {}, platform::wall_ns()});
    changed_.notify_one();
}

// A crash notice waits in the zone's folder until the receiver answered it, so a stop or a later crash before then sends it at the next start.
void Delivery::keep_locked(std::string_view kind, std::string message, std::string_view build) {
    const auto body = core::json::write_line(core::json::Object{
        {"version", 1}, {"id", receipt()}, {"kind", kind}, {"zone", zone_}, {"text", std::move(message)},
        {"build", build.empty() ? core::version_string() : build}});
    while (queue_.size() >= capacity) {
        discard(queue_.front());
        queue_.pop_front();
    }
    const auto file = filename(url_, body);
    queue_.push_back({body, platform::write_text(platform::join(root_, file), body) ? file : std::string(), platform::wall_ns()});
    changed_.notify_one();
}

void Delivery::discard(const Item& item) {
    if (!item.file.empty()) (void)platform::remove_file(platform::join(root_, item.file));
}

void Delivery::run() {
    platform::set_current_thread_name("jage-reports");
    assets::http::Options options;
    options.bearer.swap(token_);
    const platform::WipeOnExit clear_token(options.bearer);
    options.timeout_ms = 3000;
    options.max_response_bytes = 4096;
    options.headers.push_back({"Content-Type", "application/json"});
    std::int64_t retry_at = 0, backoff = second;
    std::unique_lock lock(mutex_);
    while (!stopping_) {
        const auto now = platform::monotonic_ns();
        if (pulse_ != 0 && now - pulse_ >= stall_seconds_ * second) {
            pulse_ = 0;
            issue_locked("stall", "Frame heartbeat timed out after " + std::to_string(stall_seconds_) + " s", core::game_identity().build);
        }
        if (queue_.empty() || retry_at > now) {
            if (zone_.empty() && queue_.empty()) changed_.wait(lock);
            else changed_.wait_for(lock, std::chrono::milliseconds(250));
            continue;
        }
        const Item& item = queue_.front();
        if (item.created < platform::wall_ns() - lifetime) {
            discard(item);
            queue_.pop_front();
            continue;
        }
        lock.unlock();
        const auto* bytes = reinterpret_cast<const std::uint8_t*>(item.body.data());
        assets::http::Response response;
        options.deadline_ns = platform::monotonic_ns() + 5 * second;
        const int status = assets::http::request("POST", url_, {bytes, item.body.size()}, response, options) ? response.status : 0;
        lock.lock();
        if (status == 0 || status == 408 || status == 429 || status >= 500) {
            retry_at = platform::monotonic_ns() + delay(response, backoff);
            backoff = std::min(300 * second, backoff * 2);
            continue;
        }
        if (status < 200 || status >= 300) {
            lock.unlock();
            core::emit(core::Severity::Warning, "report", "report refused with HTTP " + std::to_string(status));
            lock.lock();
        }
        backoff = second;
        discard(item);
        queue_.pop_front();
    }
}

}  // namespace jage::telemetry
