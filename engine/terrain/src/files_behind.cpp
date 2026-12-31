#include "jage/terrain/files_behind.hpp"

#include <atomic>
#include <map>
#include <mutex>

#include "jage/platform/file.hpp"

namespace jage::terrain {
namespace {
struct Behind {
    std::uint64_t by = 0;
    bool present = false;
    std::shared_ptr<const std::vector<std::uint8_t>> bytes;
};
struct Store {
    std::mutex mutex;
    std::map<std::string, std::vector<Behind>, std::less<>> files;  // newest write last
    std::atomic<std::size_t> count{0};
    std::uint64_t next = 1;
};
Store& store() { static Store* s = new Store(); return *s; }
std::string key_of(std::string_view path) { return platform::normalize(path); }
bool newest(const std::string& normalized, Behind& out) {
    Store& s = store();
    if (s.count.load(std::memory_order_acquire) == 0) return false;
    const std::lock_guard lock(s.mutex);
    const auto it = s.files.find(normalized);
    if (it == s.files.end() || it->second.empty()) return false;
    out = it->second.back();
    return true;
}
}  // namespace

TileRead read_tile_file_state(const std::string& path, std::vector<std::uint8_t>& out) {
    const std::string key = key_of(path);
    if (Behind b; newest(key, b)) {
        if (b.present && b.bytes != nullptr) out = *b.bytes;
        else out.clear();
        return b.present ? TileRead::Present : TileRead::Absent;
    }
    if (platform::read_file(path, out)) return TileRead::Present;
    if (!platform::exists(path)) { out.clear(); return TileRead::Absent; }
    // Re-check overlay once if a concurrent hide/replace raced with the disk read.
    if (Behind b; newest(key, b)) {
        if (b.present && b.bytes != nullptr) out = *b.bytes;
        else out.clear();
        return b.present ? TileRead::Present : TileRead::Absent;
    }
    if (!platform::exists(path)) { out.clear(); return TileRead::Absent; }
    return TileRead::Error;
}

bool read_tile_file(const std::string& path, std::vector<std::uint8_t>& out) {
    return read_tile_file_state(path, out) == TileRead::Present;
}

bool tile_file_exists(const std::string& path) {
    if (Behind b; newest(key_of(path), b)) return b.present;
    return platform::exists(path);
}

bool tile_file_stamp(const std::string& path, std::string& out) {
    if (Behind b; newest(key_of(path), b)) {
        if (!b.present) return false;
        out = "write " + std::to_string(b.by);
        return true;
    }
    platform::FileInfo info;
    if (!platform::stat(path, info)) return false;
    out = std::to_string(info.size) + " " + std::to_string(info.modified_ns);
    return true;
}

bool has_pending_tile_files(std::string_view folder) {
    Store& s = store();
    if (s.count.load(std::memory_order_acquire) == 0) return false;
    const std::lock_guard lock(s.mutex);
    if (s.files.empty()) return false;
    if (folder.empty()) return true;
    std::string prefix = key_of(folder);
    while (prefix.size() > 1 && prefix.ends_with('/')) prefix.pop_back();
    for (const auto& [p, list] : s.files) {
        if (list.empty()) continue;
        if (p == prefix || (p.size() > prefix.size() && p.starts_with(prefix) && p[prefix.size()] == '/')) return true;
    }
    return false;
}

std::size_t FileWrites::approx_bytes() const noexcept {
    std::size_t total = 0;
    for (const File& f : files_) {
        if (f.before != nullptr) total += f.before->size();
        if (f.after != nullptr) total += f.after->size();
    }
    return total;
}

void FileWrites::show() {
    if (shown_ != 0) return;
    Store& s = store();
    const std::lock_guard lock(s.mutex);
    shown_ = s.next++;
    for (const File& f : files_) {
        s.files[key_of(f.path)].push_back({shown_, f.has_file, f.after});
        s.count.fetch_add(1, std::memory_order_release);
    }
}

void FileWrites::hide() noexcept {
    if (shown_ == 0) return;
    Store& s = store();
    const std::lock_guard lock(s.mutex);
    for (const File& f : files_) {
        const auto it = s.files.find(key_of(f.path));
        if (it == s.files.end()) continue;
        s.count.fetch_sub(std::erase_if(it->second, [&](const Behind& b) { return b.by == shown_; }), std::memory_order_release);
        if (it->second.empty()) s.files.erase(it);
    }
    shown_ = 0;
}

}  // namespace jage::terrain
