// Paths below a root (manual 04, "Paths below a root"): the lexical fold, rule W of the Windows form and the walk over links.
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/core/platform_descriptor.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/file.hpp"
#include "file_internal.hpp"

namespace jage::platform {
namespace {

std::string shown(std::string_view s) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out = "\"";
    for (const char ch : s) {
        const auto b = static_cast<unsigned char>(ch);
        if (b < 0x20u || b == 0x7Fu) {
            out += "\\x";
            out += kHex[b >> 4];
            out += kHex[b & 0xFu];
        } else {
            out += ch;
        }
    }
    out += '"';
    return out;
}

bool utf8_valid(std::string_view s) noexcept {
    std::size_t i = 0;
    while (i < s.size()) {
        const auto b = static_cast<unsigned char>(s[i]);
        if (b < 0x80u) { ++i; continue; }
        std::size_t n = 0;
        std::uint32_t cp = 0;
        if ((b & 0xE0u) == 0xC0u) { n = 1; cp = b & 0x1Fu; }
        else if ((b & 0xF0u) == 0xE0u) { n = 2; cp = b & 0x0Fu; }
        else if ((b & 0xF8u) == 0xF0u) { n = 3; cp = b & 0x07u; }
        else return false;
        for (std::size_t k = 1; k <= n; ++k) {
            if (i + k >= s.size()) return false;
            const auto c = static_cast<unsigned char>(s[i + k]);
            if ((c & 0xC0u) != 0x80u) return false;
            cp = (cp << 6) | (c & 0x3Fu);
        }
        static constexpr std::array<std::uint32_t, 4> kMin{0, 0x80u, 0x800u, 0x10000u};
        if (cp < kMin[n] || cp > 0x10FFFFu || (cp >= 0xD800u && cp <= 0xDFFFu)) return false;
        i += n + 1;
    }
    return true;
}

char lower(char c) noexcept { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c; }

bool iequals(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i)
        if (lower(a[i]) != lower(b[i])) return false;
    return true;
}

// The part up to its first dot, trailing spaces dropped, against the names Windows opens as a device in any folder.
bool windows_device_name(std::string_view part) noexcept {
    std::string_view stem = part.substr(0, part.find('.'));
    while (!stem.empty() && stem.back() == ' ') stem.remove_suffix(1);
    for (const std::string_view name : {"CON", "PRN", "AUX", "NUL", "CONIN$", "CONOUT$"})
        if (iequals(stem, name)) return true;
    if (stem.size() < 4 || (!iequals(stem.substr(0, 3), "COM") && !iequals(stem.substr(0, 3), "LPT"))) return false;
    const std::string_view tail = stem.substr(3);
    if (tail.size() == 1 && tail[0] >= '0' && tail[0] <= '9') return true;
    return tail == "\xC2\xB9" || tail == "\xC2\xB2" || tail == "\xC2\xB3";
}

bool drive_letter(std::string_view p) noexcept {
    return p.size() >= 2 && p[1] == ':' && ((p[0] >= 'A' && p[0] <= 'Z') || (p[0] >= 'a' && p[0] <= 'z'));
}

std::size_t named_volume_prefix(std::string_view p) noexcept {
    if (p.size() < 3) return 0;
    const auto alpha = [](char c) noexcept { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'); };
    const auto name_char = [&](char c) noexcept { return alpha(c) || (c >= '0' && c <= '9') || c == '_' || c == '-'; };
    if (!alpha(p[0])) return 0;
    std::size_t i = 1;
    while (i < p.size() && name_char(p[i])) ++i;
    return i + 1 < p.size() && p[i] == ':' && p[i + 1] == '/' ? i + 2 : 0;
}

std::atomic<bool> g_named_volumes{core::platform_descriptor::kNamedVolumes};

// Equal to `root` or below it after a "/", the drive letter compared in any case.
bool inside(std::string_view resolved, std::string_view root) noexcept {
    if (resolved.size() < root.size()) return false;
    for (std::size_t i = 0; i < root.size(); ++i) {
        const bool drive = i == 0 && drive_letter(root);
        if (drive ? lower(resolved[i]) != lower(root[i]) : resolved[i] != root[i]) return false;
    }
    return resolved.size() == root.size() || root.back() == '/' || resolved[root.size()] == '/';
}

std::string resolved_form(std::string_view root) {
    std::string r(root);
#if defined(_WIN32)
    for (char& c : r) if (c == '\\') c = '/';
#endif
    const std::size_t vol = volume_prefix_length(r);
    while (r.size() > 1 && r.back() == '/' && !(r.size() == 3 && drive_letter(r)) && (vol == 0 || r.size() > vol)) r.pop_back();
    return r;
}

}  // namespace

PathForm host_path_form() noexcept {
#if defined(_WIN32)
    return PathForm::Windows;
#else
    return PathForm::Posix;
#endif
}

bool named_volumes_available() noexcept { return g_named_volumes.load(std::memory_order_acquire); }

std::size_t volume_prefix_length(std::string_view path) noexcept {
    return named_volumes_available() ? named_volume_prefix(path) : 0;
}

ScopedNamedVolumes::ScopedNamedVolumes(bool enabled) noexcept : previous_(g_named_volumes.exchange(enabled, std::memory_order_acq_rel)) {}
ScopedNamedVolumes::~ScopedNamedVolumes() { g_named_volumes.store(previous_, std::memory_order_release); }

bool is_absolute(std::string_view path) noexcept {
    if (path.empty()) return false;
    if (path.front() == '/') return true;
    if (volume_prefix_length(path) > 0) return true;
    return host_path_form() == PathForm::Windows && (path.front() == '\\' || drive_letter(path));
}

bool is_absolute(std::string_view path, PathForm form) noexcept {
    if (path.empty()) return false;
    if (path.front() == '/') return true;
    if (form == PathForm::NamedVolumes) return named_volume_prefix(path) > 0;
    return form == PathForm::Windows && (path.front() == '\\' || drive_letter(path));
}

namespace {

bool fold(std::string_view relative, std::string& folded, std::string& error, FolderItself itself, PathForm form, bool named_volumes, PathRefusal& why) {
    folded.clear();
    error.clear();
    why = PathRefusal::None;
    const bool windows = form == PathForm::Windows;
    const std::string name = "path " + shown(relative);
    const auto refuse = [&](PathRefusal cls, std::string text) { why = cls; error = std::move(text); return false; };
    if (relative.find('\0') != std::string_view::npos) return refuse(PathRefusal::Nul, name + " holds a NUL byte");
    if (windows && !utf8_valid(relative)) return refuse(PathRefusal::WindowsName, name + " is not UTF-8, a name that cannot exist on Windows");
    if (is_absolute(relative, form) || (named_volumes && named_volume_prefix(relative) > 0))
        return refuse(PathRefusal::Climbs, name + " is absolute; a path below a root is relative to it");
    std::vector<std::string_view> parts;
    std::size_t i = 0;
    while (i <= relative.size()) {
        std::size_t j = i;
        while (j < relative.size() && relative[j] != '/' && !(windows && relative[j] == '\\')) ++j;
        const std::string_view part = relative.substr(i, j - i);
        i = j + 1;
        if (part.empty() || part == ".") continue;
        if (part == "..") {
            if (parts.empty()) return refuse(PathRefusal::Climbs, name + " climbs out of its root with \"..\"");
            parts.pop_back();
            continue;
        }
        if (windows) {
            const std::string what = name + " has the part " + shown(part);
            if (part.find(':') != std::string_view::npos) return refuse(PathRefusal::WindowsName, what + " with \":\", which Windows reads as a drive or a stream");
            if (part.back() == '.' || part.back() == ' ') return refuse(PathRefusal::WindowsName, what + " ending in a dot or a space, which Windows drops");
            if (windows_device_name(part)) return refuse(PathRefusal::WindowsName, what + ", which Windows opens as a device");
            for (const char ch : part) {
                const auto b = static_cast<unsigned char>(ch);
                if (b < 0x20u || ch == '*' || ch == '?' || ch == '"' || ch == '<' || ch == '>' || ch == '|')
                    return refuse(PathRefusal::WindowsName, what + " with the character " + (b < 0x20u ? shown(std::string_view(&ch, 1)) : "'" + std::string(1, ch) + "'") + ", a name that cannot exist on Windows");
            }
        }
        parts.push_back(part);
    }
    for (std::size_t k = 0; k < parts.size(); ++k) {
        if (k > 0) folded += '/';
        folded += parts[k];
    }
    if (folded.empty() && itself == FolderItself::Refused) return refuse(PathRefusal::FolderItself, name + " names the root folder itself");
    return true;
}

}  // namespace

bool fold_relative(std::string_view relative, std::string& folded, std::string& error, FolderItself itself) {
    PathRefusal why = PathRefusal::None;
    return fold(relative, folded, error, itself, host_path_form(), named_volumes_available(), why);
}

bool fold_relative(std::string_view relative, std::string& folded, std::string& error, FolderItself itself, PathForm form) {
    PathRefusal why = PathRefusal::None;
    return fold(relative, folded, error, itself, form, form == PathForm::NamedVolumes, why);
}

bool fold_relative(std::string_view relative, std::string& folded, std::string& error, FolderItself itself, PathRefusal& why) {
    return fold(relative, folded, error, itself, host_path_form(), named_volumes_available(), why);
}

bool fold_relative(std::string_view relative, std::string& folded, std::string& error, FolderItself itself, PathForm form, PathRefusal& why) {
    return fold(relative, folded, error, itself, form, form == PathForm::NamedVolumes, why);
}

std::string detail::quoted(std::string_view value) { return shown(value); }
bool detail::root_contains(std::string_view resolved, std::string_view root) noexcept { return inside(resolved, root); }

namespace {
std::atomic<void (*)(void*)> g_write_below_pause{nullptr};
std::atomic<void*> g_write_below_user{nullptr};
}  // namespace
void detail::set_write_below_pause(void (*pause)(void*), void* user) noexcept {
    g_write_below_user.store(user, std::memory_order_relaxed);
    g_write_below_pause.store(pause, std::memory_order_release);
}
void detail::write_below_pause() noexcept {
    if (void (*pause)(void*) = g_write_below_pause.load(std::memory_order_acquire)) pause(g_write_below_user.load(std::memory_order_relaxed));
}
namespace {
std::atomic<void (*)(void*, std::string_view)> g_remove_pause{nullptr};
std::atomic<void*> g_remove_user{nullptr};
}  // namespace
void detail::set_remove_pause(void (*pause)(void*, std::string_view), void* user) noexcept {
    g_remove_user.store(user, std::memory_order_relaxed);
    g_remove_pause.store(pause, std::memory_order_release);
}
void detail::remove_pause(std::string_view path) noexcept {
    if (void (*pause)(void*, std::string_view) = g_remove_pause.load(std::memory_order_acquire)) pause(g_remove_user.load(std::memory_order_relaxed), path);
}
namespace {
std::atomic<void (*)(void*, std::string_view)> g_write_pause{nullptr};
std::atomic<void*> g_write_user{nullptr};
std::atomic<void (*)(void*, std::string_view)> g_flush_pause{nullptr};
std::atomic<void*> g_flush_user{nullptr};
std::atomic<void (*)(void*, std::string_view)> g_append_pause{nullptr};
std::atomic<void*> g_append_user{nullptr};
}  // namespace
bool detail::split_below(std::string_view relative, std::string_view& folder, std::string& leaf) {
    const std::size_t slash = relative.rfind('/');
    folder = slash == std::string_view::npos ? std::string_view() : relative.substr(0, slash);
    leaf = std::string(slash == std::string_view::npos ? relative : relative.substr(slash + 1));
    return !leaf.empty() && leaf != "." && leaf != "..";
}
void detail::set_flush_pause(void (*pause)(void*, std::string_view), void* user) noexcept {
    g_flush_user.store(user, std::memory_order_relaxed);
    g_flush_pause.store(pause, std::memory_order_release);
}
void detail::flush_pause(std::string_view path) noexcept {
    if (const auto pause = g_flush_pause.load(std::memory_order_acquire); pause != nullptr) pause(g_flush_user.load(std::memory_order_relaxed), path);
}
void detail::set_append_pause(void (*pause)(void*, std::string_view), void* user) noexcept {
    g_append_user.store(user, std::memory_order_relaxed);
    g_append_pause.store(pause, std::memory_order_release);
}
void detail::append_pause(std::string_view path) noexcept {
    if (const auto pause = g_append_pause.load(std::memory_order_acquire); pause != nullptr) pause(g_append_user.load(std::memory_order_relaxed), path);
}
namespace {
std::atomic<bool (*)(std::string_view)> g_listing_fault{nullptr}, g_look_fault{nullptr};
}  // namespace
void detail::set_look_fault(bool (*fault)(std::string_view)) noexcept { g_look_fault.store(fault, std::memory_order_release); }
bool detail::look_fails(std::string_view path) noexcept {
    const auto fault = g_look_fault.load(std::memory_order_acquire);
    return fault != nullptr && fault(path);
}
void detail::set_listing_fault(bool (*fault)(std::string_view)) noexcept { g_listing_fault.store(fault, std::memory_order_release); }
bool detail::listing_breaks(std::string_view folder) noexcept {
    const auto fault = g_listing_fault.load(std::memory_order_acquire);
    return fault != nullptr && fault(folder);
}
bool list_if_there(std::string_view path, std::vector<FileInfo>& out) {
    if (list_directory(path, out)) return true;
    if (detail::refused_path(path, detail::FileUse::Read)) return false;
    if (detail::mounted(path) ? exists(path) : detail::entry_kind(path) != detail::EntryKind::Missing) return false;
    out.clear();
    return true;
}
namespace {
std::atomic<std::int64_t> g_free_disk{-1};
}  // namespace
void detail::set_free_disk_bytes(std::int64_t bytes) noexcept { g_free_disk.store(bytes, std::memory_order_relaxed); }
bool detail::free_disk_seen(std::string_view folder, std::uint64_t& out) {
    const std::int64_t set = g_free_disk.load(std::memory_order_relaxed);
    if (set < 0) return free_disk_bytes(folder, out);
    out = static_cast<std::uint64_t>(set);
    return true;
}
std::string detail::full_disk(std::string_view path, std::uint64_t bytes) {
    std::uint64_t free = 0;
    if (!free_disk_seen(parent_path(path), free)) return {};
    // the names and the journal take room besides the bytes
    if (free >= bytes + (std::uint64_t{1} << 20)) return {};
    const std::uint64_t tenths = free / 100'000;
    return ": its disk is full, " + std::to_string(tenths / 10) + "." + std::to_string(tenths % 10) + " MB free";
}
namespace {
constinit thread_local std::string* t_told_full = nullptr;  // where the running write tells a full disk in place of an Error
}  // namespace
bool detail::refuse_full_disk(std::string_view path, std::uint64_t bytes) {
    const KeepSystemError keep;
    std::string why = full_disk(path, bytes);
    if (why.empty()) return false;
    if (t_told_full != nullptr) *t_told_full = std::move(why);
    else core::emit(core::Severity::Error, "platform", "cannot write " + std::string(path) + why);
    return false;
}
bool write_file(std::string_view path, std::span<const std::uint8_t> data, std::string& full) {
    full.clear();
    t_told_full = &full;
    const bool written = write_file(path, data);
    t_told_full = nullptr;
    return written;
}
void detail::set_write_pause(void (*pause)(void*, std::string_view), void* user) noexcept {
    g_write_user.store(user, std::memory_order_relaxed);
    g_write_pause.store(pause, std::memory_order_release);
}
void detail::write_pause(std::string_view path) noexcept {
    if (void (*pause)(void*, std::string_view) = g_write_pause.load(std::memory_order_acquire)) pause(g_write_user.load(std::memory_order_relaxed), path);
}

detail::RootResolve detail::resolve_root(std::string_view root, std::string& resolved) {
    resolved.clear();
    const std::string r = resolved_form(root);
    if (r.empty()) return RootResolve::Missing;
    if (detail::mounted(r)) { resolved = r; return RootResolve::Resolved; }
    const std::string spelled = resolved_path(r);
    if (!spelled.empty()) { resolved = resolved_form(spelled); return RootResolve::Resolved; }
    return detail::entry_kind(r) == detail::EntryKind::Missing ? RootResolve::Missing : RootResolve::Unresolvable;
}

bool path_inside(std::string_view root, std::string_view relative, std::string& full, std::string& error, FolderItself itself) {
    PathRefusal why = PathRefusal::None;
    return path_inside(root, relative, full, error, itself, why);
}

bool path_inside(std::string_view root, std::string_view relative, std::string& full, std::string& error, FolderItself itself, PathRefusal& why) {
    full.clear();
    std::string folded;
    if (!fold(relative, folded, error, itself, host_path_form(), named_volumes_available(), why)) return false;
    const std::string name = "path " + shown(relative);
    const std::string r = resolved_form(root);
    const auto refuse = [&](PathRefusal cls, std::string text) { why = cls; error = std::move(text); return false; };
    // a refusal on disk is the root's when the root no longer resolves to the spelling given
    const auto on_disk = [&](PathRefusal cls, std::string text) {
        std::string now;
        if (detail::resolve_root(r, now) != detail::RootResolve::Resolved || !(inside(now, r) && inside(r, now))) cls = PathRefusal::RootUnresolved;
        return refuse(cls, std::move(text));
    };
    if (r.empty()) return refuse(PathRefusal::RootMissing, name + " has no root to lie below");
    if (detail::mounted(r)) { full = join(r, folded); return true; }
    switch (detail::entry_kind(r)) {
        case detail::EntryKind::Missing: return refuse(PathRefusal::RootMissing, name + ": its root " + shown(r) + " does not exist");
        case detail::EntryKind::Unknown:
        case detail::EntryKind::Invalid: return refuse(PathRefusal::RootUnresolved, name + ": its root " + shown(r) + " cannot be examined");
        case detail::EntryKind::Plain:
        case detail::EntryKind::Reparse:
        case detail::EntryKind::Link: break;
    }
    std::string cur = r, resolved;
    detail::EntryKind last = detail::EntryKind::Plain;
    std::size_t i = 0;
    while (i < folded.size()) {
        const std::size_t j = std::min(folded.find('/', i), folded.size());
        const std::string probe = join(cur, std::string_view(folded).substr(i, j - i));
        i = j + 1;
        if (detail::mounted(probe)) break;
        const detail::EntryKind kind = detail::entry_kind(probe);
        if (kind == detail::EntryKind::Missing) break;
        if (kind == detail::EntryKind::Invalid) return refuse(PathRefusal::WindowsName, name + ": " + shown(probe) + " is a name that cannot exist on Windows");
        if (kind == detail::EntryKind::Unknown) return on_disk(PathRefusal::Unexaminable, name + ": " + shown(probe) + " cannot be examined");
        resolved.clear();
        last = kind;
        if (kind == detail::EntryKind::Link) {
            resolved = resolved_path(probe);
            if (resolved.empty()) return on_disk(PathRefusal::Leaves, name + " goes through the link " + shown(probe) + ", which points nowhere");
            if (!inside(resolved, r)) return on_disk(PathRefusal::Leaves, name + " goes through the link " + shown(probe) + " to " + shown(resolved) + ", outside its root " + shown(r));
        }
        cur = probe;
    }
    if (resolved.empty()) {
        // a plain file resolves through its folder
        const bool file = cur != r && last == detail::EntryKind::Plain && !is_directory(cur);
        resolved = resolved_path(file ? std::string(parent_path(cur)) : cur);
        if (!resolved.empty() && file) resolved = join(resolved, file_name(cur));
        if (resolved.empty()) return on_disk(PathRefusal::Unexaminable, name + ": " + shown(cur) + " exists but cannot be resolved");
        if (cur == r && !inside(resolved, r)) return refuse(PathRefusal::RootUnresolved, name + ": its root " + shown(r) + " resolves to " + shown(resolved) + "; pass the resolved root");
        if (!inside(resolved, r)) return on_disk(PathRefusal::Leaves, name + " resolves to " + shown(resolved) + ", outside its root " + shown(r));
    }
    full = join(r, folded);
    why = PathRefusal::None;
    return true;
}

}  // namespace jage::platform
