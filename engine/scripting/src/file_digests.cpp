#include "file_digests.hpp"

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <iterator>
#include <limits>
#include <utility>
#include <vector>

#include "jage/core/hash.hpp"
#include "jage/core/sha256.hpp"
#include "jage/platform/time.hpp"

namespace jage::scripting {
namespace {
constexpr std::string_view kVersion = "file-digests-1\n";
constexpr std::int64_t kDay = 86'400'000'000'000;
constexpr std::uint8_t kCrLf[] = {'\r', '\n'};

FileDigest digest_of(const std::vector<std::uint8_t>& bytes) {
    FileDigest d;
    d.raw = core::sha256(bytes).hex();
    d.lf = d.raw;
    if (std::find(bytes.begin(), bytes.end(), std::uint8_t{0}) == bytes.end() && std::search(bytes.begin(), bytes.end(), std::begin(kCrLf), std::end(kCrLf)) != bytes.end()) {
        std::vector<std::uint8_t> lf;
        lf.reserve(bytes.size());
        for (std::size_t i = 0; i < bytes.size(); ++i) if (!(bytes[i] == '\r' && i + 1 < bytes.size() && bytes[i + 1] == '\n')) lf.push_back(bytes[i]);
        d.lf = core::sha256(lf).hex();
    }
    char text[17];
    std::snprintf(text, sizeof text, "%016llx", static_cast<unsigned long long>(core::xxh64(bytes.data(), bytes.size())));
    d.content = text;
    return d;
}

// The volume's number is left out: macOS gives a drive another one with every mount.
bool same_file(const platform::FileIdentity& a, const platform::FileIdentity& b) {
    return a.size == b.size && a.modified_ns == b.modified_ns && a.changed_ns == b.changed_ns && a.file == b.file;
}

template <typename T>
bool take(std::string_view& line, T& out) {
    const auto [end, ec] = std::from_chars(line.data(), line.data() + line.size(), out);
    if (ec != std::errc{} || end == line.data() + line.size() || *end != ' ') return false;
    line.remove_prefix(static_cast<std::size_t>(end - line.data()) + 1);
    return true;
}
bool take(std::string_view& line, std::string& out, std::size_t digits) {
    if (line.size() <= digits || line[digits] != ' ') return false;
    out = std::string(line.substr(0, digits));
    line.remove_prefix(digits + 1);
    return true;
}
}  // namespace

bool FileDigests::trusted(const platform::FileIdentity& id, std::int64_t seen_ns) { return platform::read_holds(id, seen_ns); }

FileDigests::FileDigests(std::string file, bool fresh) : file_(std::move(file)), born_ns_(platform::wall_ns()), fresh_(fresh) {
    if (!file_.empty() && !fresh) known_ = load();
}

std::map<std::string, FileDigests::Known> FileDigests::load() const {
    std::map<std::string, Known> out;
    std::string text;
    if (!platform::read_text(file_, text) || !text.starts_with(kVersion)) return out;
    for (std::size_t at = kVersion.size(); at < text.size();) {
        const std::size_t end = std::min(text.find('\n', at), text.size());
        std::string_view line = std::string_view(text).substr(at, end - at);
        at = end + 1;
        Known k;
        if (take(line, k.id.size) && take(line, k.id.modified_ns) && take(line, k.id.changed_ns) && take(line, k.id.volume) && take(line, k.id.file) && take(line, k.seen_ns) &&
            take(line, k.used_ns) && take(line, k.digest.raw, 64) && take(line, k.digest.lf, 64) && take(line, k.digest.content, 16) && !line.empty())
            out.emplace(std::string(line), std::move(k));
    }
    return out;
}

const FileDigest* FileDigests::of(const std::string& path) {
    ++checked_;
    const std::int64_t now = platform::wall_ns();
    platform::FileIdentity id;
    const bool regular = platform::file_identity(path, id);
    if (regular) {
        if (const auto it = known_.find(path); it != known_.end() && same_file(it->second.id, id) && trusted(id, it->second.seen_ns) && local(path, id.volume)) {
            if (now - it->second.used_ns > kDay) { it->second.used_ns = now; changed_ = true; }
            return &it->second.digest;
        }
    }
    ++read_;
    std::vector<std::uint8_t> bytes;
    if (regular && platform::read_file_identity(path, std::numeric_limits<std::uint64_t>::max(), bytes, id)) {
        Known& k = known_[path];
        k = Known{id, now, now, digest_of(bytes)};
        changed_ = true;
        return &k.digest;
    }
    if (known_.erase(path) != 0) changed_ = true;
    if (!platform::read_file(path, bytes)) return nullptr;
    return &(links_[path] = digest_of(bytes));
}

bool FileDigests::local(const std::string& path, std::uint64_t volume) {
    const auto it = local_.find(volume);
    return it != local_.end() ? it->second : local_.emplace(volume, platform::on_local_volume(path)).first->second;
}

void FileDigests::save() {
    if (file_.empty() || !changed_) return;
    const std::int64_t now = platform::wall_ns();
    // what another record of this file saved since: the client's build inside a server's
    for (auto& [path, k] : load())
        if (const auto it = known_.find(path); (it == known_.end() || it->second.seen_ns < k.seen_ns) && (!fresh_ || k.seen_ns >= born_ns_)) known_[path] = std::move(k);
    std::string text(kVersion);
    for (const auto& [path, k] : known_) {
        if (now - k.used_ns > 30 * kDay || path.find('\n') != std::string::npos) continue;
        for (const std::string& part : {std::to_string(k.id.size), std::to_string(k.id.modified_ns), std::to_string(k.id.changed_ns), std::to_string(k.id.volume), std::to_string(k.id.file),
                                        std::to_string(k.seen_ns), std::to_string(k.used_ns), k.digest.raw, k.digest.lf, k.digest.content})
            text += part + " ";
        text += path + "\n";
    }
    if (platform::create_directories(platform::parent_path(file_)) && platform::write_text(file_, text)) changed_ = false;
}
}  // namespace jage::scripting
