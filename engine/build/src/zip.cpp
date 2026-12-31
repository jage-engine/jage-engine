// The deterministic zip writer and the bounded zip reader of APKs and export packages (manual 28, "Android", "Export packages").
#include "jage/build/zip.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <memory>
#include <utility>

#include "jage/assets/image.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"

namespace jage::build {
namespace {

constexpr std::uint32_t kEndSignature = 0x06054b50u, kCentralSignature = 0x02014b50u, kLocalSignature = 0x04034b50u;
constexpr std::size_t kEndSize = 22, kCentralSize = 46, kLocalSize = 30, kMaxComment = 0xFFFF;

std::uint32_t le16(std::span<const std::uint8_t> b, std::size_t at) { return static_cast<std::uint32_t>(b[at]) | (static_cast<std::uint32_t>(b[at + 1]) << 8); }
std::uint32_t le32(std::span<const std::uint8_t> b, std::size_t at) { return le16(b, at) | (le16(b, at + 2) << 16); }

bool valid_name(std::string_view name) {
    if (name.empty() || name.front() == '/' || name.find('\\') != std::string_view::npos || name.find('\0') != std::string_view::npos) return false;
    std::size_t start = 0;
    while (start < name.size()) {
        const std::size_t end = std::min(name.find('/', start), name.size());
        const std::string_view part = name.substr(start, end - start);
        if (part.empty() || part == "." || part == "..") return false;
        start = end + 1;
    }
    std::string folded, error;
    return platform::fold_relative(name, folded, error, platform::FolderItself::Refused, platform::PathForm::Windows);
}

constexpr std::uint16_t kDosDate = (1u << 9) | (1u << 5) | 1u;  // 1981-01-01, the first date every zip reader accepts

void put16(std::vector<std::uint8_t>& out, std::uint32_t v) { out.push_back(static_cast<std::uint8_t>(v)); out.push_back(static_cast<std::uint8_t>(v >> 8)); }
void put32(std::vector<std::uint8_t>& out, std::uint32_t v) { put16(out, v & 0xFFFFu); put16(out, v >> 16); }

std::uint32_t crc32(std::span<const std::uint8_t> data) {
    static const auto table = [] {
        std::array<std::uint32_t, 256> t{};
        for (std::uint32_t i = 0; i < 256; ++i) {
            std::uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = (c & 1u) != 0 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            t[i] = c;
        }
        return t;
    }();
    std::uint32_t crc = 0xFFFFFFFFu;
    for (const std::uint8_t b : data) crc = table[(crc ^ b) & 0xFFu] ^ (crc >> 8);
    return crc ^ 0xFFFFFFFFu;
}

struct Packed {
    std::uint32_t crc = 0;
    std::vector<std::uint8_t> deflated;  // empty for a stored entry
};

constexpr std::size_t kBatchBytes = 256u << 20;  // what is deflated ahead of the archive's end

// The next entries deflated on every worker, as many as kBatchBytes holds and one at least; an entry deflate does not shrink is stored.
void pack_batch(std::span<const ZipEntry> entries, std::vector<Packed>& batch) {
    std::size_t count = 0, bytes = 0;
    while (count < entries.size() && (count == 0 || bytes + entries[count].data.size() <= kBatchBytes)) bytes += entries[count++].data.size();
    batch.assign(count, Packed{});
    const jobs::ScopedStart own_jobs;
    jobs::Counter done;
    jobs::ParallelForDesc work;
    work.name = "deflate";
    work.subsystem = "build";
    work.count = count;
    work.batch = 1;
    work.signal = &done;
    work.fn = [&](std::size_t begin, std::size_t end) {
        for (std::size_t i = begin; i < end; ++i) {
            const ZipEntry& e = entries[i];
            batch[i].crc = crc32(e.data);
            if (!e.deflate || e.data.empty()) continue;
            batch[i].deflated = assets::deflate_small(e.data);
            if (batch[i].deflated.size() >= e.data.size()) batch[i].deflated.clear();
        }
    };
    jobs::parallel_for(std::move(work));
    jobs::wait(done);
}

}  // namespace

bool ZipTree::open(std::string_view package, std::string_view prefix, std::string& error) {
    if (!file_.open(package)) { error = "cannot map the package " + std::string(package); return false; }
    if (!open_bytes(file_.bytes(), prefix, error)) { error = std::string(package) + ": " + error; return false; }
    return true;
}

bool ZipTree::open_owned(std::vector<std::uint8_t> package, std::string_view prefix, std::string& error) {
    owned_ = std::move(package);
    return open_bytes(owned_, prefix, error);
}

bool ZipTree::open_bytes(std::span<const std::uint8_t> b, std::string_view prefix, std::string& error) {
    bytes_ = b;
    entries_.clear();
    directories_.clear();
    if (b.size() < kEndSize) { error = "no zip: shorter than its end record"; return false; }
    // the end record: the last signature within the comment's reach
    std::size_t end = b.size() - kEndSize;
    const std::size_t lowest = b.size() - kEndSize > kMaxComment ? b.size() - kEndSize - kMaxComment : 0;
    while (le32(b, end) != kEndSignature) {
        if (end == lowest) { error = "no zip: no end record"; return false; }
        --end;
    }
    const std::uint32_t count = le16(b, end + 10), central_size = le32(b, end + 12), central_at = le32(b, end + 16);
    if (count == 0xFFFFu || central_size == 0xFFFFFFFFu || central_at == 0xFFFFFFFFu) { error = "a zip64 package, which this reader does not read"; return false; }
    if (static_cast<std::uint64_t>(central_at) + central_size > end) { error = "the central directory lies outside the package"; return false; }
    if (count > kMaxEntries) { error = "more than " + std::to_string(kMaxEntries) + " entries"; return false; }
    std::size_t at = central_at;
    const std::size_t central_end = static_cast<std::size_t>(central_at) + central_size;
    for (std::uint32_t i = 0; i < count; ++i) {
        if (at + kCentralSize > central_end || le32(b, at) != kCentralSignature) { error = "central directory entry " + std::to_string(i) + " is damaged"; return false; }
        const std::uint32_t method = le16(b, at + 10), stored = le32(b, at + 20), size = le32(b, at + 24);
        const std::size_t name_size = le16(b, at + 28), extra = le16(b, at + 30), comment = le16(b, at + 32);
        const std::uint32_t local = le32(b, at + 42);
        if (at + kCentralSize + name_size + extra + comment > central_end) { error = "central directory entry " + std::to_string(i) + " runs past the directory"; return false; }
        const std::string name(reinterpret_cast<const char*>(b.data() + at + kCentralSize), name_size);
        at += kCentralSize + name_size + extra + comment;
        if (name.size() > kMaxName) { error = "an entry name longer than " + std::to_string(kMaxName) + " bytes"; return false; }
        if (!name.starts_with(prefix) || name.size() == prefix.size() || name.back() == '/') continue;
        const std::string relative = name.substr(prefix.size());
        if (!valid_name(relative)) { error = "the entry " + name + " is no relative path"; return false; }
        if (method != 0 && method != 8) { error = name + " is compressed with method " + std::to_string(method) + ", which this reader does not read"; return false; }
        if (method == 0 && stored != size) { error = name + " is stored with two sizes"; return false; }
        if (static_cast<std::uint64_t>(local) + kLocalSize > central_at || le32(b, local) != kLocalSignature) { error = name + " has no local header inside the package"; return false; }
        const std::uint64_t data = static_cast<std::uint64_t>(local) + kLocalSize + le16(b, local + 26) + le16(b, local + 28);
        if (data + stored > central_at) { error = name + " runs past the package's entries"; return false; }
        entries_.push_back(Entry{relative, data, stored, size, method == 8});
    }
    std::sort(entries_.begin(), entries_.end(), [](const Entry& x, const Entry& y) { return x.name < y.name; });
    for (std::size_t i = 1; i < entries_.size(); ++i)
        if (entries_[i].name == entries_[i - 1].name) { error = "the entry " + std::string(prefix) + entries_[i].name + " is in the package twice"; entries_.clear(); return false; }
    directories_.emplace_back();
    for (const Entry& e : entries_)
        for (std::size_t slash = e.name.find('/'); slash != std::string::npos; slash = e.name.find('/', slash + 1)) directories_.push_back(e.name.substr(0, slash));
    std::sort(directories_.begin(), directories_.end());
    directories_.erase(std::unique(directories_.begin(), directories_.end()), directories_.end());
    return true;
}

const ZipTree::Entry* ZipTree::find(std::string_view relative) const {
    const auto it = std::lower_bound(entries_.begin(), entries_.end(), relative, [](const Entry& e, std::string_view r) { return std::string_view(e.name) < r; });
    return it != entries_.end() && it->name == relative ? &*it : nullptr;
}

bool ZipTree::read(std::string_view relative, std::vector<std::uint8_t>& out) const {
    const Entry* e = find(relative);
    if (e == nullptr) return false;
    const std::span<const std::uint8_t> body = bytes_.subspan(static_cast<std::size_t>(e->offset), static_cast<std::size_t>(e->stored));
    if (!e->deflated) { out.assign(body.begin(), body.end()); return true; }
    std::string error;
    if (!assets::inflate(body, out, error, static_cast<std::size_t>(e->size)) || out.size() != e->size) {
        core::emit(core::Severity::Error, "build", "the package entry " + e->name + " does not inflate to its size" + (error.empty() ? std::string() : ": " + error));
        out.clear();
        return false;
    }
    return true;
}

bool ZipTree::stat(std::string_view relative, platform::FileInfo& out) const {
    out = platform::FileInfo{};
    if (const Entry* e = find(relative)) { out.size = e->size; return true; }
    out.directory = std::binary_search(directories_.begin(), directories_.end(), relative, [](const auto& x, const auto& y) { return std::string_view(x) < std::string_view(y); });
    return out.directory;
}

bool ZipTree::list(std::string_view relative, std::vector<platform::FileInfo>& out) const {
    out.clear();
    if (!std::binary_search(directories_.begin(), directories_.end(), relative, [](const auto& x, const auto& y) { return std::string_view(x) < std::string_view(y); })) return false;
    const std::string base = relative.empty() ? std::string() : std::string(relative) + "/";
    for (const std::string& d : directories_)
        if (d.size() > base.size() && d.starts_with(base) && d.find('/', base.size()) == std::string::npos) out.push_back(platform::FileInfo{d.substr(base.size()), 0, 0, true});
    for (const Entry& e : entries_)
        if (e.name.size() > base.size() && e.name.starts_with(base) && e.name.find('/', base.size()) == std::string::npos) out.push_back(platform::FileInfo{e.name.substr(base.size()), e.size, 0, false});
    std::sort(out.begin(), out.end(), [](const platform::FileInfo& x, const platform::FileInfo& y) { return x.name < y.name; });
    return true;
}

bool ZipTree::map(std::string_view relative, std::span<const std::uint8_t>& bytes, std::shared_ptr<const void>& keep) const {
    const Entry* e = find(relative);
    if (e == nullptr || e->deflated) return false;
    std::shared_ptr<const ZipTree> self = weak_from_this().lock();
    if (self == nullptr) return false;
    bytes = bytes_.subspan(static_cast<std::size_t>(e->offset), static_cast<std::size_t>(e->stored));
    keep = std::move(self);
    return true;
}

void ZipTree::unload(std::span<const std::uint8_t> bytes) const noexcept {
    if (!file_.is_open() || bytes.empty() || bytes.data() < bytes_.data() || bytes.data() + bytes.size() > bytes_.data() + bytes_.size()) return;
    file_.unload(static_cast<std::size_t>(bytes.data() - bytes_.data()), bytes.size());
}

void ZipTree::read_ahead(std::span<const std::uint8_t> bytes) const noexcept {
    if (!file_.is_open() || bytes.empty() || bytes.data() < bytes_.data() || bytes.data() + bytes.size() > bytes_.data() + bytes_.size()) return;
    file_.read_ahead(static_cast<std::size_t>(bytes.data() - bytes_.data()), bytes.size());
}

bool ZipTree::offset_of(std::string_view relative, std::uint64_t& offset) const {
    const Entry* e = find(relative);
    if (e == nullptr || e->deflated) return false;
    offset = e->offset;
    return true;
}

std::vector<std::string> ZipTree::names() const {
    std::vector<std::string> out;
    out.reserve(entries_.size());
    for (const Entry& e : entries_) out.push_back(e.name);
    return out;
}

namespace {
// The archive as it grows: each entry's local header and body, its row of the central directory kept for the end.
struct ZipWriter {
    std::vector<std::uint8_t>& out;
    std::string& error;
    std::vector<std::uint8_t> central{};
    std::size_t count = 0;

    bool add(std::string_view name, std::span<const std::uint8_t> body, std::uint64_t size, std::uint32_t crc, bool deflated, bool executable) {
        if (name.empty() || name.size() > 0xFFFFu) { error = "a zip entry name is empty or longer than 65535 bytes"; return false; }
        if (size > 0xFFFFFFFEu || out.size() + 30 + name.size() + body.size() > 0xFFFFFFFEu) { error = "a zip over 4 GiB needs zip64, which this writer does not write"; return false; }
        const std::uint32_t offset = static_cast<std::uint32_t>(out.size());
        const bool utf8 = std::any_of(name.begin(), name.end(), [](char c) { return static_cast<unsigned char>(c) >= 0x80; });
        const std::uint32_t flags = utf8 ? 0x0800u : 0u, method = deflated ? 8u : 0u, version = deflated ? 20u : 10u;
        const auto header = [&](std::vector<std::uint8_t>& to) {
            put16(to, version); put16(to, flags); put16(to, method); put16(to, 0); put16(to, kDosDate);
            put32(to, crc); put32(to, static_cast<std::uint32_t>(body.size())); put32(to, static_cast<std::uint32_t>(size));
            put16(to, static_cast<std::uint32_t>(name.size())); put16(to, 0);
        };
        put32(out, kLocalSignature);
        header(out);
        out.insert(out.end(), name.begin(), name.end());
        out.insert(out.end(), body.begin(), body.end());
        put32(central, kCentralSignature);
        put16(central, executable ? (3u << 8) | version : version);
        header(central);
        put16(central, 0); put16(central, 0); put16(central, 0); put32(central, executable ? 0100755u << 16 : 0u); put32(central, offset);
        central.insert(central.end(), name.begin(), name.end());
        ++count;
        return true;
    }
    void finish() {
        const std::uint32_t at = static_cast<std::uint32_t>(out.size());
        out.insert(out.end(), central.begin(), central.end());
        put32(out, kEndSignature); put16(out, 0); put16(out, 0);
        put16(out, static_cast<std::uint32_t>(count)); put16(out, static_cast<std::uint32_t>(count));
        put32(out, static_cast<std::uint32_t>(central.size())); put32(out, at); put16(out, 0);
    }
};

bool entry_count(std::size_t count, std::string& error) {
    if (count <= 0xFFFFu) return true;
    error = "a zip holds at most 65535 entries without zip64, this one " + std::to_string(count);
    return false;
}
}  // namespace

void pack_zip_entries(std::vector<ZipEntry>&& entries, std::vector<PackedZipEntry>& out) {
    std::vector<ZipEntry> from = std::move(entries);
    std::vector<Packed> batch;
    for (std::size_t begin = 0; begin < from.size(); begin += batch.size()) {
        pack_batch(std::span<const ZipEntry>(from).subspan(begin), batch);
        for (std::size_t i = 0; i < batch.size(); ++i) {
            ZipEntry& e = from[begin + i];
            const bool deflated = !batch[i].deflated.empty();
            const std::uint64_t size = e.data.size();
            out.push_back(PackedZipEntry{std::move(e.name), deflated ? std::move(batch[i].deflated) : std::move(e.data), size, batch[i].crc, deflated, e.executable});
            e.data = std::vector<std::uint8_t>();
        }
    }
}

bool write_zip(std::span<const PackedZipEntry* const> entries, std::vector<std::uint8_t>& out, std::string& error) {
    out.clear();
    if (!entry_count(entries.size(), error)) return false;
    ZipWriter zip{out, error};
    for (const PackedZipEntry* e : entries)
        if (!zip.add(e->name, e->body, e->size, e->crc, e->deflated, e->executable)) return false;
    zip.finish();
    return true;
}

bool write_zip(std::span<const ZipEntry> entries, std::vector<std::uint8_t>& out, std::string& error) {
    out.clear();
    if (!entry_count(entries.size(), error)) return false;
    ZipWriter zip{out, error};
    std::vector<Packed> batch;
    for (std::size_t begin = 0; begin < entries.size(); begin += batch.size()) {
        pack_batch(entries.subspan(begin), batch);
        for (std::size_t i = 0; i < batch.size(); ++i) {
            const ZipEntry& e = entries[begin + i];
            const std::vector<std::uint8_t> deflated = std::move(batch[i].deflated);
            if (!zip.add(e.name, deflated.empty() ? std::span<const std::uint8_t>(e.data) : std::span<const std::uint8_t>(deflated), e.data.size(), batch[i].crc, !deflated.empty(), e.executable)) return false;
        }
    }
    zip.finish();
    return true;
}

}  // namespace jage::build
