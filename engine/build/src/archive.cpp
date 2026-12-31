#include "jage/build/archive.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstring>
#include <map>
#include <set>
#include <span>
#include <vector>

#include "jage/assets/image.hpp"
#include "jage/assets/inflate.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"

namespace jage::build {
namespace {

constexpr std::size_t kPiece = std::size_t{1} << 20;
constexpr std::size_t kMaxLinkTarget = 4096;
constexpr std::size_t kMaxMeta = std::size_t{1} << 20;

std::uint32_t le16(const std::uint8_t* p) noexcept { return static_cast<std::uint32_t>(p[0]) | static_cast<std::uint32_t>(p[1]) << 8; }
std::uint32_t le32(const std::uint8_t* p) noexcept { return le16(p) | le16(p + 2) << 16; }
std::uint64_t le64(const std::uint8_t* p) noexcept { return static_cast<std::uint64_t>(le32(p)) | static_cast<std::uint64_t>(le32(p + 4)) << 32; }

bool is_absolute_name(std::string_view name) noexcept {
    return name.starts_with('/') || (name.size() >= 2 && name[1] == ':' && ((name[0] >= 'A' && name[0] <= 'Z') || (name[0] >= 'a' && name[0] <= 'z')));
}

std::vector<std::string_view> parts_of(std::string_view path) {
    std::vector<std::string_view> parts;
    while (!path.empty()) {
        const std::size_t slash = path.find('/');
        const std::string_view part = path.substr(0, slash);
        if (!part.empty() && part != ".") parts.push_back(part);
        if (slash == std::string_view::npos) break;
        path.remove_prefix(slash + 1);
    }
    return parts;
}

std::string joined(std::span<const std::string_view> parts) {
    std::string out;
    for (const std::string_view p : parts) { if (!out.empty()) out += '/'; out += p; }
    return out;
}

std::string parent_of(std::string_view rel) {
    const std::size_t slash = rel.rfind('/');
    return slash == std::string_view::npos ? std::string() : std::string(rel.substr(0, slash));
}

// Copies a file in pieces: what a Windows link and a tar hard link become.
bool copy_file_in_pieces(const std::string& from, const std::string& to, bool executable) {
    platform::FileInfo info;
    if (!platform::stat(from, info) || info.directory) return false;
    if (info.size == 0) return platform::write_file(to, {}) && (!executable || platform::set_executable(to));
    platform::MappedFile mapped;
    platform::AppendFile out;
    if (!mapped.open(from) || !out.open(to)) return false;
    const std::span<const std::uint8_t> bytes = mapped.bytes();
    for (std::size_t at = 0; at < bytes.size(); at += kPiece) {
        const std::size_t n = std::min(kPiece, bytes.size() - at);
        if (!out.write(std::string_view(reinterpret_cast<const char*>(bytes.data() + at), n))) return false;
        mapped.unload(at, n);
    }
    out.close();
    return !executable || platform::set_executable(to);
}

bool has_control_byte(std::string_view text) noexcept {
    return std::any_of(text.begin(), text.end(), [](char c) { return static_cast<unsigned char>(c) < 0x20 || c == 0x7f; });
}

#if defined(_WIN32)
// What Windows cannot hold as a name: a reserved character, a device name, a trailing dot or space.
std::string windows_name_problem(std::string_view part) {
    if (part.find_first_of("<>:\"|?*") != std::string_view::npos) return "a character Windows does not allow in a name";
    if (part.back() == '.' || part.back() == ' ') return "a name ending in a dot or a space, which Windows drops";
    std::string base(part.substr(0, part.find('.')));
    while (!base.empty() && base.back() == ' ') base.pop_back();
    for (char& c : base) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    const bool numbered = base.size() == 4 && (base.starts_with("COM") || base.starts_with("LPT")) && base[3] >= '0' && base[3] <= '9';
    if (numbered || base == "CON" || base == "PRN" || base == "AUX" || base == "NUL") return "the Windows device name " + base;
    return {};
}
#endif

// The tree being unpacked: paths checked and stripped, files written in pieces, links kept for the end.
class Unpacker {
public:
    Unpacker(std::string root, int strip, const UnpackLimits& limits) : root_(std::move(root)), strip_(strip), limits_(limits) {}
    std::string error;

    // An entry's path below the root after the strip; `skip` when the strip left nothing.
    bool entry_path(std::string_view raw, std::string& out, bool& skip) {
        skip = false;
        if (raw.empty()) return fail("an entry without a name");
        const std::string shown(raw);
        if (raw.find('\\') != std::string_view::npos) return fail("entry " + shown + ": a backslash in its path");
        if (has_control_byte(raw)) return fail("entry " + shown + ": a control byte in its path");
        if (is_absolute_name(raw)) return fail("entry " + shown + ": an absolute path");
        std::vector<std::string_view> parts = parts_of(raw);
        if (std::find(parts.begin(), parts.end(), std::string_view("..")) != parts.end()) return fail("entry " + shown + ": a .. part in its path");
        if (parts.size() <= static_cast<std::size_t>(strip_)) { skip = true; return true; }
        const std::span<const std::string_view> kept = std::span<const std::string_view>(parts).subspan(static_cast<std::size_t>(strip_));
#if defined(_WIN32)
        for (const std::string_view p : kept) if (const std::string why = windows_name_problem(p); !why.empty()) return fail("entry " + shown + ": " + why);
#endif
        out = joined(kept);
        return true;
    }
    bool count_entry() {
        if (++entries_ > limits_.max_entries) return fail("more than " + std::to_string(limits_.max_entries) + " entries");
        return true;
    }
    bool add_directory(const std::string& rel) {
        if (links_.count(rel) != 0) return fail(rel + " is both a link and a folder");
        if (!platform::create_directories(platform::join(root_, rel))) return fail("cannot create the folder " + rel);
        return true;
    }
    bool begin_file(const std::string& rel, bool executable) {
        if (links_.count(rel) != 0) return fail(rel + " is both a link and a file");
        const std::string path = platform::join(root_, rel);
        if (platform::is_directory(path)) return fail(rel + " is both a folder and a file");
        const std::string parent = parent_of(rel);
        if (!parent.empty() && !platform::create_directories(platform::join(root_, parent))) return fail("cannot create the folder " + parent);
        if (platform::exists(path) && !platform::remove_file(path)) return fail("cannot replace " + rel);
        if (!file_.open(path)) return fail("cannot write " + rel);
        current_ = rel;
        executable_ = executable;
        files_.insert(rel);
        return true;
    }
    bool write(std::span<const std::uint8_t> bytes) {
        if (bytes.size() > limits_.max_bytes - std::min(limits_.max_bytes, written_)) return fail("unpacks to more than " + std::to_string(limits_.max_bytes) + " bytes");
        written_ += bytes.size();
        if (!file_.write(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()))) return fail("cannot write " + current_);
        return true;
    }
    bool end_file() {
        file_.close();
        if (executable_ && !platform::set_executable(platform::join(root_, current_))) return fail("cannot mark " + current_ + " executable");
        return true;
    }
    bool add_link(const std::string& rel, std::string target) {
        if (target.empty() || target.size() > kMaxLinkTarget) return fail("link " + rel + ": a target of " + std::to_string(target.size()) + " bytes");
        if (files_.count(rel) != 0 || platform::is_directory(platform::join(root_, rel))) return fail(rel + " is both a link and a file or folder");
        links_[rel] = std::move(target);
        return true;
    }
    // A tar hard link: a copy of a file the archive wrote before it.
    bool add_hard_link(const std::string& rel, std::string_view raw_target, bool executable) {
        std::string target;
        bool skip = false;
        if (!entry_path(raw_target, target, skip)) return false;
        if (skip || files_.count(target) == 0) return fail("hard link " + rel + ": its target " + std::string(raw_target) + " is no file of the archive before it");
        if (!begin_file(rel, false)) return false;
        file_.close();
        platform::FileInfo info;
        if (!platform::stat(platform::join(root_, target), info)) return fail("cannot read " + target);
        if (info.size > limits_.max_bytes - std::min(limits_.max_bytes, written_)) return fail("unpacks to more than " + std::to_string(limits_.max_bytes) + " bytes");
        written_ += info.size;
        (void)platform::remove_file(platform::join(root_, rel));
        if (!copy_file_in_pieces(platform::join(root_, target), platform::join(root_, rel), executable)) return fail("cannot copy " + target + " to " + rel);
        return true;
    }
    // A refused or cut archive: the open file closed before its folder goes.
    void abandon() noexcept { file_.close(); }
    // The links, after every file: each target checked against the root, then made.
    bool finish() {
        for (const auto& [rel, target] : links_) if (!check_link(rel, target)) return false;
#if defined(_WIN32)
        return copy_links();
#else
        for (const auto& [rel, target] : links_) {
            const std::string parent = parent_of(rel);
            if (!no_link_above(rel)) return false;
            if (!parent.empty() && !platform::create_directories(platform::join(root_, parent))) return fail("cannot create the folder " + parent);
            const std::string path = platform::join(root_, rel);
            if (platform::exists(path) || platform::is_link(path)) return fail(rel + " is both a link and a file or folder");
            if (!platform::create_symlink(target, path)) return fail("cannot create the link " + rel);
        }
        // names the volume folds together (case, Unicode normalisation) meet only in the tree, so the targets are walked there once all exist
        for (const auto& [rel, target] : links_) if (!target_stays_on_tree(rel, target)) return false;
        return true;
#endif
    }

private:
    bool fail(std::string why) {
        file_.close();
        if (error.empty()) error = std::move(why);
        return false;
    }
    // Inside the root at every step; no link above the link itself, and no ".." after a part that is a link.
    bool check_link(const std::string& rel, const std::string& target) {
        const std::string outside = "link " + rel + " points outside the archive: " + target;
        if (target.find('\\') != std::string::npos || is_absolute_name(target)) return fail(outside);
        if (has_control_byte(target)) return fail("link " + rel + ": a control byte in its target");
        std::vector<std::string> stack;
        const std::string parent = parent_of(rel);
        for (const std::string_view p : parts_of(parent)) {
            stack.emplace_back(p);
            const std::string above = join_all(stack);
            if (links_.count(above) != 0) return fail("link " + rel + " lies below the link " + above);
        }
        bool through_link = false;
        for (const std::string_view p : parts_of(target)) {
            if (p == "..") {
                if (through_link) return fail("link " + rel + " goes .. through another link: " + target);
                if (stack.empty()) return fail(outside);
                stack.pop_back();
                continue;
            }
#if defined(_WIN32)
            if (const std::string why = windows_name_problem(p); !why.empty()) return fail("link " + rel + ": " + why + " in its target");
#endif
            stack.emplace_back(p);
            if (links_.count(join_all(stack)) != 0) through_link = true;
        }
        return true;
    }
#if !defined(_WIN32)
    // Before a link is made: no folder above it is a link on the volume, whatever its name in the archive.
    bool no_link_above(const std::string& rel) {
        const std::string parent = parent_of(rel);
        std::string above;
        for (const std::string_view p : parts_of(parent)) {
            above += above.empty() ? std::string(p) : "/" + std::string(p);
            if (platform::is_link(platform::join(root_, above))) return fail("link " + rel + " lies below the link " + above);
        }
        return true;
    }
    // The target walked on the volume: inside the root at every step, and no ".." once a part is a link there.
    bool target_stays_on_tree(const std::string& rel, const std::string& target) {
        std::vector<std::string> stack;
        const std::string parent = parent_of(rel);
        for (const std::string_view p : parts_of(parent)) stack.emplace_back(p);
        bool through_link = false;
        for (const std::string_view p : parts_of(target)) {
            if (p == "..") {
                if (through_link) return fail("link " + rel + " goes .. through another link: " + target);
                if (stack.empty()) return fail("link " + rel + " points outside the archive: " + target);
                stack.pop_back();
                continue;
            }
            stack.emplace_back(p);
            if (!through_link && platform::is_link(platform::join(root_, join_all(stack)))) through_link = true;
        }
        return true;
    }
#endif
    static std::string join_all(const std::vector<std::string>& parts) {
        std::string out;
        for (const std::string& p : parts) { if (!out.empty()) out += '/'; out += p; }
        return out;
    }
#if defined(_WIN32)
    // A link's target as a path of the tree: links on the way replaced by what they name; empty for a cycle.
    std::string resolve(const std::string& rel, int depth) const {
        if (depth > 40) return {};
        std::vector<std::string> stack;
        const std::string parent = parent_of(rel);
        for (const std::string_view p : parts_of(parent)) stack.emplace_back(p);
        for (const std::string_view p : parts_of(links_.at(rel))) {
            if (p == "..") { if (!stack.empty()) stack.pop_back(); continue; }
            stack.emplace_back(p);
            const std::string here = join_all(stack);
            if (links_.count(here) != 0) {
                const std::string through = resolve(here, depth + 1);
                if (through.empty()) return {};
                stack.clear();
                for (const std::string_view q : parts_of(through)) stack.emplace_back(q);
            }
        }
        return stack.empty() ? std::string(".") : join_all(stack);
    }
    bool copy_links() {
        std::map<std::string, std::string> pending;
        for (const auto& [rel, target] : links_) {
            const std::string resolved = resolve(rel, 0);
            if (resolved.empty()) return fail("link " + rel + " is part of a cycle of links");
            if (resolved == "." || resolved == rel || resolved.starts_with(rel + "/") || rel.starts_with(resolved + "/")) return fail("link " + rel + " names a folder that holds it");
            pending[rel] = resolved;
        }
        while (!pending.empty()) {
            bool progress = false;
            for (auto it = pending.begin(); it != pending.end();) {
                const std::string& source = it->second;
                const bool waits = std::any_of(pending.begin(), pending.end(), [&](const auto& other) { return other.first != it->first && (other.first == source || other.first.starts_with(source + "/")); });
                if (waits) { ++it; continue; }
                const std::string from = platform::join(root_, source), to = platform::join(root_, it->first);
                const std::string parent = parent_of(it->first);
                if (!parent.empty() && !platform::create_directories(platform::join(root_, parent))) return fail("cannot create the folder " + parent);
                if (platform::exists(to)) return fail(it->first + " is both a link and a file or folder");
                if (!platform::exists(from)) {
                    core::emit(core::Severity::Warning, "build", "unpack: the link " + it->first + " names nothing in the archive (" + links_.at(it->first) + ") and is left out");
                } else if (platform::is_directory(from)) {
                    // the volume decides what is the same folder: names that differ in case meet here
                    const std::string real_from = platform::resolved_path(from), real_parent = platform::resolved_path(parent.empty() ? root_ : platform::join(root_, parent));
                    if (real_from.empty() || real_parent.empty() || real_parent == real_from || real_parent.starts_with(real_from + "/")) return fail("link " + it->first + " names a folder that holds it");
                    if (!copy_tree(from, to)) return false;
                } else if (!copy_counted(from, to)) {
                    return false;
                }
                it = pending.erase(it);
                progress = true;
            }
            if (!progress) return fail("the links " + pending.begin()->first + " and others wait on each other");
        }
        return true;
    }
    // A copy for a link counts against the limits as the files the archive holds do.
    bool copy_counted(const std::string& from, const std::string& to) {
        platform::FileInfo info;
        if (!platform::stat(from, info)) return fail("cannot read " + from);
        if (info.size > limits_.max_bytes - std::min(limits_.max_bytes, written_)) return fail("unpacks to more than " + std::to_string(limits_.max_bytes) + " bytes");
        written_ += info.size;
        if (!copy_file_in_pieces(from, to, platform::is_executable(from))) return fail("cannot copy " + from + " to " + to);
        return true;
    }
    bool copy_tree(const std::string& from, const std::string& to) {
        std::vector<platform::FileInfo> entries;
        if (!platform::list_directory(from, entries)) return fail("cannot read the folder " + from);
        if (!platform::create_directories(to)) return fail("cannot create the folder " + to);
        for (const platform::FileInfo& e : entries) {
            if (!count_entry()) return false;
            const std::string a = platform::join(from, e.name), b = platform::join(to, e.name);
            if (e.directory ? !copy_tree(a, b) : !copy_counted(a, b)) return false;
        }
        return true;
    }
#endif

    std::string root_;
    int strip_;
    UnpackLimits limits_;
    std::uint64_t entries_ = 0, written_ = 0;
    platform::AppendFile file_;
    std::string current_;
    bool executable_ = false;
    std::set<std::string> files_;
    std::map<std::string, std::string> links_;
};

// ---- zip ----

struct ZipItem {
    std::string name;
    std::uint64_t compressed = 0, size = 0, offset = 0;
    std::uint32_t crc = 0, mode = 0;
    std::uint16_t method = 0, flags = 0;
    bool unix_mode = false, dos_directory = false;
};

constexpr std::uint32_t kTypeMask = 0170000, kTypeLink = 0120000, kTypeDirectory = 0040000;

bool read_zip_directory(std::span<const std::uint8_t> z, const UnpackLimits& limits, std::vector<ZipItem>& items, std::string& error) {
    if (z.size() < 22) { error = "no zip archive (too short)"; return false; }
    std::size_t eocd = std::string::npos;
    const std::size_t lowest = z.size() >= 22 + 65535 ? z.size() - 22 - 65535 : 0;
    for (std::size_t at = z.size() - 22 + 1; at-- > lowest;) {
        if (le32(z.data() + at) == 0x06054b50u && at + 22 + le16(z.data() + at + 20) == z.size()) { eocd = at; break; }
    }
    if (eocd == std::string::npos) { error = "no zip archive (no end of central directory)"; return false; }
    const std::uint8_t* e = z.data() + eocd;
    if (le16(e + 4) != 0 || le16(e + 6) != 0) { error = "a zip archive over several disks"; return false; }
    std::uint64_t count = le16(e + 10), cd_size = le32(e + 12), cd_offset = le32(e + 16);
    if (eocd >= 20 && le32(z.data() + eocd - 20) == 0x07064b50u) {
        const std::uint64_t record = le64(z.data() + eocd - 20 + 8);
        if (record > eocd - 20 || eocd - 20 - record < 56 || le32(z.data() + record) != 0x06064b50u) { error = "a broken zip64 end of central directory"; return false; }
        const std::uint8_t* r = z.data() + record;
        if (le32(r + 16) != 0 || le32(r + 20) != 0) { error = "a zip archive over several disks"; return false; }
        count = le64(r + 32);
        cd_size = le64(r + 40);
        cd_offset = le64(r + 48);
    } else if (count == 0xFFFF || cd_size == 0xFFFFFFFFu || cd_offset == 0xFFFFFFFFu) {
        error = "a zip64 archive without its end of central directory";
        return false;
    }
    if (count > limits.max_entries) { error = "more than " + std::to_string(limits.max_entries) + " entries"; return false; }
    if (cd_offset > eocd || cd_size > eocd - cd_offset) { error = "the central directory lies outside the archive"; return false; }
    items.reserve(static_cast<std::size_t>(count));
    std::size_t at = static_cast<std::size_t>(cd_offset);
    const std::size_t end = static_cast<std::size_t>(cd_offset + cd_size);
    std::uint64_t total = 0;
    for (std::uint64_t i = 0; i < count; ++i) {
        if (end - at < 46 || le32(z.data() + at) != 0x02014b50u) { error = "a broken central directory entry"; return false; }
        const std::uint8_t* c = z.data() + at;
        const std::size_t name_len = le16(c + 28), extra_len = le16(c + 30), comment_len = le16(c + 32);
        if (end - at - 46 < name_len + extra_len + comment_len) { error = "a broken central directory entry"; return false; }
        ZipItem item;
        item.name.assign(reinterpret_cast<const char*>(c + 46), name_len);
        item.flags = static_cast<std::uint16_t>(le16(c + 8));
        item.method = static_cast<std::uint16_t>(le16(c + 10));
        item.crc = le32(c + 16);
        item.compressed = le32(c + 20);
        item.size = le32(c + 24);
        item.offset = le32(c + 42);
        const std::uint32_t external = le32(c + 38);
        item.unix_mode = (le16(c + 4) >> 8) == 3;
        item.mode = external >> 16;
        item.dos_directory = (external & 0x10u) != 0;
        // the zip64 extra holds, in order, those of the three values whose 32-bit field is all ones
        const std::uint8_t* x = c + 46 + name_len;
        for (std::size_t xi = 0; xi + 4 <= extra_len;) {
            const std::uint32_t id = le16(x + xi), len = le16(x + xi + 2);
            if (xi + 4 + len > extra_len) { error = "entry " + item.name + ": a broken extra field"; return false; }
            if (id == 0x0001) {
                std::size_t f = xi + 4;
                const std::size_t fend = f + len;
                for (std::uint64_t* field : {&item.size, &item.compressed, &item.offset}) {
                    if (*field != 0xFFFFFFFFu) continue;
                    if (fend - f < 8) { error = "entry " + item.name + ": a broken zip64 field"; return false; }
                    *field = le64(x + f);
                    f += 8;
                }
            }
            xi += 4 + len;
        }
        if ((item.flags & 1u) != 0) { error = "entry " + item.name + " is encrypted"; return false; }
        if (item.method != 0 && item.method != 8) { error = "entry " + item.name + ": compression method " + std::to_string(item.method) + " is neither stored nor deflate"; return false; }
        if (item.size > limits.max_bytes - std::min(limits.max_bytes, total)) { error = "unpacks to more than " + std::to_string(limits.max_bytes) + " bytes"; return false; }
        total += item.size;
        items.push_back(std::move(item));
        at += 46 + name_len + extra_len + comment_len;
    }
    if (at != end) { error = "the central directory holds more than its " + std::to_string(count) + " entries"; return false; }
    return true;
}

bool unpack_zip(const std::string& archive, Unpacker& u, const UnpackLimits& limits, std::string& error) {
    platform::MappedFile mapped;
    if (!mapped.open(archive)) { error = "cannot read the archive"; return false; }
    const std::span<const std::uint8_t> z = mapped.bytes();
    std::vector<ZipItem> items;
    if (!read_zip_directory(z, limits, items, error)) return false;
    for (const ZipItem& item : items) {
        if (!u.count_entry()) return false;
        if (item.offset > z.size() || z.size() - item.offset < 30 || le32(z.data() + item.offset) != 0x04034b50u) { error = "entry " + item.name + ": no local header at its offset"; return false; }
        const std::uint8_t* lh = z.data() + item.offset;
        const std::uint64_t start = item.offset + 30 + le16(lh + 26) + le16(lh + 28);
        if (start > z.size() || item.compressed > z.size() - start) { error = "entry " + item.name + ": its data runs past the end of the archive"; return false; }
        // another reader may believe the local header: it has to tell the same entry
        const std::string_view local_name(reinterpret_cast<const char*>(lh + 30), le16(lh + 26));
        if (local_name != item.name) { error = "entry " + item.name + ": its local header names " + std::string(local_name); return false; }
        if (le16(lh + 8) != item.method || (le16(lh + 6) & 1u) != 0) { error = "entry " + item.name + ": its local header differs from the central directory"; return false; }
        const std::uint32_t type = item.unix_mode ? item.mode & kTypeMask : 0;
        const bool directory = item.name.ends_with('/') || type == kTypeDirectory || (!item.unix_mode && item.dos_directory);
        const bool link = type == kTypeLink;
        if (item.unix_mode && type != 0 && type != kTypeLink && type != kTypeDirectory && type != 0100000) { error = "entry " + item.name + ": a special file (mode " + std::to_string(item.mode) + ")"; return false; }
        std::string rel;
        bool skip = false;
        if (!u.entry_path(item.name, rel, skip)) return false;
        if (skip) continue;
        if (directory) { if (!u.add_directory(rel)) return false; continue; }
        if (link && item.size > kMaxLinkTarget) { error = "link " + rel + ": a target of " + std::to_string(item.size) + " bytes"; return false; }
        if (item.method == 0 && item.compressed != item.size) { error = "entry " + item.name + ": a stored entry whose sizes differ"; return false; }
        std::string target;
        std::uint32_t crc = 0;
        std::uint64_t produced = 0;
        const assets::InflateWrite sink = [&](std::span<const std::uint8_t> bytes, std::string& why) {
            crc = assets::crc32(bytes, crc);
            produced += bytes.size();
            if (link) { target.append(reinterpret_cast<const char*>(bytes.data()), bytes.size()); return true; }
            if (!u.write(bytes)) { why = u.error; return false; }
            return true;
        };
        if (!link && !u.begin_file(rel, item.unix_mode && (item.mode & 0111u) != 0)) return false;
        std::size_t next = static_cast<std::size_t>(start), given = 0;
        const std::size_t data_end = static_cast<std::size_t>(start + item.compressed);
        const assets::InflateRead source = [&](std::span<const std::uint8_t>& piece, std::string&) {
            if (given != 0) mapped.unload(next - given, given);
            given = std::min(kPiece, data_end - next);
            piece = z.subspan(next, given);
            next += given;
            return true;
        };
        std::string why;
        bool ok;
        if (item.method == 8) {
            ok = assets::inflate_stream(source, sink, item.size, why);
        } else {
            ok = true;
            for (std::span<const std::uint8_t> piece; ok;) {
                ok = source(piece, why);
                if (!ok || piece.empty()) break;
                ok = sink(piece, why);
            }
        }
        if (!ok) { error = u.error.empty() ? "entry " + item.name + ": " + why : u.error; return false; }
        if (produced != item.size) { error = "entry " + item.name + ": " + std::to_string(produced) + " bytes where its header says " + std::to_string(item.size); return false; }
        if (crc != item.crc) { error = "entry " + item.name + ": CRC-32 mismatch"; return false; }
        if (link ? !u.add_link(rel, std::move(target)) : !u.end_file()) return false;
    }
    return true;
}

// ---- tar.gz: ustar, pax and the GNU long names, fed block by block from the inflater ----

std::uint64_t octal(const std::uint8_t* p, std::size_t n, bool& ok) {
    if ((p[0] & 0x80) != 0) {
        // base-256: a big size of GNU tar
        std::uint64_t v = p[0] & 0x7Fu;
        for (std::size_t i = 1; i < n; ++i) {
            if (v > (std::uint64_t{1} << 55)) { ok = false; return 0; }
            v = v << 8 | p[i];
        }
        return v;
    }
    std::uint64_t v = 0;
    std::size_t i = 0;
    while (i < n && p[i] == ' ') ++i;
    for (; i < n && p[i] >= '0' && p[i] <= '7'; ++i) v = v * 8 + static_cast<std::uint64_t>(p[i] - '0');
    for (; i < n; ++i) if (p[i] != ' ' && p[i] != 0) { ok = false; return 0; }
    return v;
}

std::string field(const std::uint8_t* p, std::size_t n) {
    std::size_t len = 0;
    while (len < n && p[len] != 0) ++len;
    return std::string(reinterpret_cast<const char*>(p), len);
}

std::string_view type_name(char t) noexcept {
    switch (t) {
        case '3': return "character device";
        case '4': return "block device";
        case '6': return "FIFO";
        case '7': return "contiguous file";
        case 'V': return "volume label";
        case 'S': return "sparse file";
        case 'M': return "multi-volume continuation";
        default: return "unknown type";
    }
}

class TarReader {
public:
    TarReader(Unpacker& u, const UnpackLimits& limits) : u_(u), max_headers_(limits.max_entries * 3 + 16) {}
    std::string error;
    [[nodiscard]] bool ended() const noexcept { return phase_ == Phase::End; }

    bool feed(std::span<const std::uint8_t> bytes) {
        while (!bytes.empty()) {
            switch (phase_) {
                case Phase::Header: {
                    const std::size_t take = std::min(bytes.size(), block_.size() - have_);
                    std::memcpy(block_.data() + have_, bytes.data(), take);
                    have_ += take;
                    bytes = bytes.subspan(take);
                    if (have_ == block_.size()) { have_ = 0; if (!header()) return false; }
                    break;
                }
                case Phase::Data:
                case Phase::Meta:
                case Phase::Skip:
                case Phase::Padding: {
                    const std::size_t take = static_cast<std::size_t>(std::min<std::uint64_t>(bytes.size(), left_));
                    if (phase_ == Phase::Data && !u_.write(bytes.first(take))) return fail(u_.error);
                    if (phase_ == Phase::Meta) meta_.append(reinterpret_cast<const char*>(bytes.data()), take);
                    left_ -= take;
                    bytes = bytes.subspan(take);
                    if (left_ == 0 && !entry_done()) return false;
                    break;
                }
                case Phase::End: {
                    trailing_ += bytes.size();
                    if (trailing_ > kMaxMeta) return fail("data after the end of the archive");
                    bytes = {};
                    break;
                }
            }
        }
        return true;
    }

private:
    enum class Phase : std::uint8_t { Header, Data, Meta, Skip, Padding, End };
    bool fail(std::string why) {
        if (error.empty()) error = std::move(why);
        return false;
    }
    void body(Phase phase, std::uint64_t size) {
        size_ = size;
        left_ = size;
        phase_ = phase;
    }
    bool entry_done() {
        if (phase_ == Phase::Padding) { phase_ = Phase::Header; return true; }
        if (phase_ == Phase::Data && !u_.end_file()) return fail(u_.error);
        if (phase_ == Phase::Meta && !apply_meta()) return false;
        const std::uint64_t pad = (512 - size_ % 512) % 512;
        if (pad == 0) { phase_ = Phase::Header; return true; }
        left_ = pad;
        phase_ = Phase::Padding;
        return true;
    }
    // pax records "<length> <key>=<value>\n"; the GNU long names are the whole data
    bool apply_meta() {
        if (meta_type_ == 'L') { long_path_ = field(reinterpret_cast<const std::uint8_t*>(meta_.data()), meta_.size()); return true; }
        if (meta_type_ == 'K') { long_link_ = field(reinterpret_cast<const std::uint8_t*>(meta_.data()), meta_.size()); return true; }
        std::string_view rest(meta_);
        while (!rest.empty()) {
            const std::size_t space = rest.find(' ');
            if (space == std::string_view::npos || space == 0 || space > 20) return fail("a broken pax header");
            std::uint64_t len = 0;
            for (const char c : rest.substr(0, space)) { if (c < '0' || c > '9') return fail("a broken pax header"); len = len * 10 + static_cast<std::uint64_t>(c - '0'); }
            if (len <= space + 1 || len > rest.size() || rest[static_cast<std::size_t>(len) - 1] != '\n') return fail("a broken pax header");
            const std::string_view record = rest.substr(space + 1, static_cast<std::size_t>(len) - space - 2);
            const std::size_t eq = record.find('=');
            if (eq == std::string_view::npos) return fail("a broken pax header");
            const std::string_view key = record.substr(0, eq), value = record.substr(eq + 1);
            if (key.starts_with("GNU.sparse.")) return fail("a sparse file (the pax record " + std::string(key) + "), which is not unpacked");
            if (meta_type_ == 'x') {
                if (key == "path") pax_path_ = std::string(value);
                else if (key == "linkpath") pax_link_ = std::string(value);
                else if (key == "size") {
                    std::uint64_t v = 0;
                    if (value.empty() || value.size() > 19) return fail("a broken pax size");
                    for (const char c : value) { if (c < '0' || c > '9') return fail("a broken pax size"); v = v * 10 + static_cast<std::uint64_t>(c - '0'); }
                    pax_size_ = v;
                    has_pax_size_ = true;
                }
            }
            rest.remove_prefix(static_cast<std::size_t>(len));
        }
        return true;
    }
    bool header() {
        const std::uint8_t* h = block_.data();
        if (std::all_of(block_.begin(), block_.end(), [](std::uint8_t b) { return b == 0; })) {
            if (++zero_blocks_ == 2) phase_ = Phase::End;
            return true;
        }
        zero_blocks_ = 0;
        if (++headers_ > max_headers_) return fail("more than " + std::to_string(max_headers_) + " headers");
        bool ok = true;
        const std::uint64_t stored_sum = octal(h + 148, 8, ok);
        std::uint64_t sum = 0;
        for (std::size_t i = 0; i < 512; ++i) sum += (i >= 148 && i < 156) ? 32u : h[i];
        if (!ok || stored_sum != sum) return fail("a tar header whose checksum does not match");
        std::uint64_t size = octal(h + 124, 12, ok);
        const std::uint64_t mode = octal(h + 100, 8, ok);
        if (!ok) return fail("a tar header with a broken number");
        const char type = static_cast<char>(h[156]);
        if (type == 'x' || type == 'g' || type == 'L' || type == 'K') {
            if (size > kMaxMeta) return fail("a tar extended header of " + std::to_string(size) + " bytes");
            meta_type_ = type;
            meta_.clear();
            body(Phase::Meta, size);
            return size != 0 || entry_done();
        }
        const bool posix = std::memcmp(h + 257, "ustar\0", 6) == 0;
        std::string name = field(h, 100);
        if (posix && h[345] != 0) name = field(h + 345, 155) + "/" + name;
        if (!long_path_.empty()) name = long_path_;
        if (!pax_path_.empty()) name = pax_path_;
        std::string link_name = field(h + 157, 100);
        if (!long_link_.empty()) link_name = long_link_;
        if (!pax_link_.empty()) link_name = pax_link_;
        if (has_pax_size_) size = pax_size_;
        long_path_.clear();
        long_link_.clear();
        pax_path_.clear();
        pax_link_.clear();
        has_pax_size_ = false;
        if (type != '0' && type != '\0' && type != '1' && type != '2' && type != '5') {
            const std::string_view kind = type_name(type);
            return fail("entry " + name + ": " + (kind == "unknown type" ? "the type '" + std::string(1, type) + "'" : "a " + std::string(kind)) + ", which is not unpacked");
        }
        if (type == '1' || type == '2') size = 0;
        const bool folder = type == '5' || (type == '\0' && name.ends_with('/'));
        if (!u_.count_entry()) return fail(u_.error);
        std::string rel;
        bool skip = false;
        if (!u_.entry_path(name, rel, skip)) return fail(u_.error);
        if (skip) {
            body(Phase::Skip, size);
            return size != 0 || entry_done();
        }
        const bool executable = (mode & 0111u) != 0;
        if (folder) {
            if (!u_.add_directory(rel)) return fail(u_.error);
            body(Phase::Skip, size);
            return size != 0 || entry_done();
        }
        if (type == '2') {
            if (!u_.add_link(rel, link_name)) return fail(u_.error);
            body(Phase::Skip, 0);
            return entry_done();
        }
        if (type == '1') {
            if (!u_.add_hard_link(rel, link_name, executable)) return fail(u_.error);
            body(Phase::Skip, 0);
            return entry_done();
        }
        if (!u_.begin_file(rel, executable)) return fail(u_.error);
        body(Phase::Data, size);
        return size != 0 || entry_done();
    }

    Unpacker& u_;
    std::uint64_t max_headers_;
    std::uint64_t headers_ = 0;
    std::array<std::uint8_t, 512> block_{};
    std::size_t have_ = 0;
    Phase phase_ = Phase::Header;
    std::uint64_t left_ = 0, size_ = 0, trailing_ = 0;
    int zero_blocks_ = 0;
    char meta_type_ = 0;
    std::string meta_, long_path_, long_link_, pax_path_, pax_link_;
    std::uint64_t pax_size_ = 0;
    bool has_pax_size_ = false;
};

bool unpack_tar_gz(const std::string& archive, Unpacker& u, const UnpackLimits& limits, std::string& error) {
    platform::MappedFile mapped;
    if (!mapped.open(archive)) { error = "cannot read the archive"; return false; }
    const std::span<const std::uint8_t> bytes = mapped.bytes();
    std::size_t next = 0, given = 0;
    const assets::InflateRead source = [&](std::span<const std::uint8_t>& piece, std::string&) {
        if (given != 0) mapped.unload(next - given, given);
        given = std::min(kPiece, bytes.size() - next);
        piece = bytes.subspan(next, given);
        next += given;
        return true;
    };
    TarReader tar(u, limits);
    const assets::InflateWrite sink = [&](std::span<const std::uint8_t> out, std::string& why) {
        if (tar.feed(out)) return true;
        why = tar.error;
        return false;
    };
    // the tar stream holds the files, their headers and the padding of each
    const std::uint64_t cap = limits.max_bytes + (limits.max_entries * 3 + 16) * 1024 + kMaxMeta * 2;
    std::string why;
    if (!assets::gunzip_stream(source, sink, cap, why)) { error = tar.error.empty() ? why : tar.error; return false; }
    if (!tar.ended()) { error = "the tar stream ends before its end-of-archive blocks: the archive is cut"; return false; }
    return true;
}

// The partial folders of earlier unpacks to `dest` whose process has ended.
void remove_dead_partials(const std::string& dest) {
    const std::string_view parent = platform::parent_path(dest);
    const std::string folder = parent.empty() ? std::string(".") : std::string(parent);
    const std::string prefix = std::string(platform::file_name(dest)) + ".partial-";
    std::vector<platform::FileInfo> entries;
    if (!platform::list_directory(folder, entries)) return;
    for (const platform::FileInfo& e : entries) {
        if (!e.directory || e.link || !e.name.starts_with(prefix) || e.name.size() == prefix.size() || e.name.size() > prefix.size() + 10) continue;
        const std::string_view digits = std::string_view(e.name).substr(prefix.size());
        if (!std::all_of(digits.begin(), digits.end(), [](char c) { return c >= '0' && c <= '9'; })) continue;
        std::uint64_t pid = 0;
        for (const char c : digits) pid = pid * 10 + static_cast<std::uint64_t>(c - '0');
        if (pid > 0xFFFFFFFFu || pid == platform::current_process_id() || platform::process_alive(static_cast<std::uint32_t>(pid))) continue;
        if (platform::remove_directory(platform::join(folder, e.name))) core::emit(core::Severity::Info, "build", "unpack: removed " + e.name + ", left by a process that ended");
    }
}

}  // namespace

bool parse_archive_format(std::string_view name, ArchiveFormat& out) noexcept {
    if (name == "zip") { out = ArchiveFormat::Zip; return true; }
    if (name == "tar.gz") { out = ArchiveFormat::TarGz; return true; }
    return false;
}

std::string_view archive_format_name(ArchiveFormat format) noexcept { return format == ArchiveFormat::Zip ? "zip" : "tar.gz"; }

bool unpack_archive(std::string_view archive, ArchiveFormat format, int strip_components, std::string_view destination, const UnpackLimits& limits, std::string& error) {
    const std::string source(archive), dest(destination);
    if (strip_components < 0) { error = "strip_components is negative"; return false; }
    if (platform::exists(dest) || platform::is_link(dest)) { error = dest + " exists: an archive unpacks into a new folder"; return false; }
    const std::string partial = dest + ".partial-" + std::to_string(platform::current_process_id());
    remove_dead_partials(dest);
    if (platform::exists(partial) && !platform::remove_directory(partial)) { error = "cannot remove " + partial; return false; }
    if (!platform::create_directories(partial)) { error = "cannot create " + partial; return false; }
    Unpacker u(partial, strip_components, limits);
    std::string why;
    bool ok = format == ArchiveFormat::Zip ? unpack_zip(source, u, limits, why) : unpack_tar_gz(source, u, limits, why);
    ok = ok && u.finish();
    if (ok) {
        std::string rename_error;
        ok = platform::rename(partial, dest, &rename_error);
        if (!ok) why = "cannot rename " + partial + " to " + dest + ": " + rename_error;
    }
    if (!ok) {
        u.abandon();
        (void)platform::remove_directory(partial);
        error = source + ": " + (why.empty() ? u.error : why);
        return false;
    }
    return true;
}

}  // namespace jage::build
