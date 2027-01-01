// System integration (manual 04, "System integration"): the record, its checks, the file, link and block changes, the freedesktop entry, the shell PATH entry.
#include "jage/platform/integration.hpp"

#include <algorithm>
#include <array>
#include <initializer_list>
#include <iterator>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "integration_internal.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/core/sha256.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"

#if !defined(_WIN32) && !defined(JAGE_INTEGRATION_NO_OS)
#include <cerrno>
#include <pwd.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace jage::platform {
namespace {

namespace json = jage::core::json;

constexpr std::string_view kRecordFormat = "jage-integration";
constexpr std::uint64_t kIconMaxBytes = 16u * 1024u * 1024u;
constexpr std::uint64_t kEntryMaxBytes = 64u * 1024u * 1024u;
constexpr std::uint64_t kStartFileMaxBytes = 1024u * 1024u;
constexpr std::int64_t kRegistryTypeMax = 11;  // REG_QWORD
constexpr std::string_view kBlockBegin = "# >>> jage >>>";
constexpr std::string_view kBlockEnd = "# <<< jage <<<";
constexpr std::array<std::uint32_t, 13> kHicolorSizes = {16, 22, 24, 32, 36, 48, 64, 72, 96, 128, 192, 256, 512};
constexpr std::array<std::string_view, 5> kStartFiles = {".zshenv", ".bash_profile", ".bash_login", ".profile", ".bashrc"};

constexpr std::string_view group_name(IntegrationGroup g) {
    switch (g) {
        case IntegrationGroup::Application: return "application";
        case IntegrationGroup::Uninstall: return "uninstall";
        case IntegrationGroup::Path: return "path";
    }
    return "application";
}

constexpr std::string_view change_name(IntegrationChange c) {
    switch (c) {
        case IntegrationChange::Directory: return "directory";
        case IntegrationChange::File: return "file";
        case IntegrationChange::Link: return "link";
        case IntegrationChange::Block: return "block";
        case IntegrationChange::RegistryKey: return "registry_key";
        case IntegrationChange::RegistryValue: return "registry_value";
        case IntegrationChange::RegistryListItem: return "registry_list_item";
    }
    return "file";
}

bool parse_group(std::string_view s, IntegrationGroup& out) {
    for (const IntegrationGroup g : {IntegrationGroup::Application, IntegrationGroup::Uninstall, IntegrationGroup::Path})
        if (group_name(g) == s) { out = g; return true; }
    return false;
}

bool parse_change(std::string_view s, IntegrationChange& out) {
    for (const IntegrationChange c : {IntegrationChange::Directory, IntegrationChange::File, IntegrationChange::Link, IntegrationChange::Block, IntegrationChange::RegistryKey,
                                      IntegrationChange::RegistryValue, IntegrationChange::RegistryListItem})
        if (change_name(c) == s) { out = c; return true; }
    return false;
}

bool on_disk(IntegrationChange c) {
    return c == IntegrationChange::Directory || c == IntegrationChange::File || c == IntegrationChange::Link || c == IntegrationChange::Block;
}

bool is_hex(std::string_view s) { return s.size() % 2 == 0 && std::all_of(s.begin(), s.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); }); }

void append_error(std::string& error, std::string_view why) {
    if (!error.empty()) error += "; ";
    error += why;
}

bool something_at(std::string_view path) { return detail::entry_kind(path) != detail::EntryKind::Missing; }

// What lies at a path, a link itself not followed.
enum class At : std::uint8_t { Missing, File, Link, Other };
At what_at(std::string_view path) {
    switch (detail::entry_kind(path)) {
        case detail::EntryKind::Missing: return At::Missing;
        case detail::EntryKind::Link: return At::Link;
        case detail::EntryKind::Plain: return is_directory(path) ? At::Other : At::File;
        default: return At::Other;
    }
}

bool file_sha256(std::string_view path, std::string& out) {
    std::vector<std::uint8_t> bytes;
    if (!read_file_bounded(path, kEntryMaxBytes, bytes)) return false;
    out = core::sha256(std::span<const std::uint8_t>(bytes)).hex();
    return true;
}

std::span<const std::uint8_t> as_bytes(std::string_view s) { return {reinterpret_cast<const std::uint8_t*>(s.data()), s.size()}; }

// Every folder above `path` belongs to what this call keeps.
void keep_with_parents(std::string_view path, std::vector<std::string>& kept) {
    std::string p(path);
    for (int depth = 0; !p.empty() && depth < 256; ++depth) {
        kept.push_back(p);
        const std::string parent(parent_path(p));
        if (parent == p) break;
        p = parent;
    }
}

// Creates the missing folders up to `dir`, each recorded before it is made, outermost first so the undo removes the innermost first.
bool make_folders(IntegrationGroup group, std::string_view dir, IntegrationRecord& record, std::string& error) {
    std::vector<std::string> missing;
    std::string p(dir);
    for (int depth = 0; !p.empty() && depth < 256 && !something_at(p); ++depth) {
        missing.push_back(p);
        const std::string parent(parent_path(p));
        if (parent == p) break;
        p = parent;
    }
    for (auto it = missing.rbegin(); it != missing.rend(); ++it) {
        if (detail::find_entry(record, group, IntegrationChange::Directory, *it) < 0) {
            IntegrationEntry e;
            e.group = group;
            e.change = IntegrationChange::Directory;
            e.path = *it;
            record.entries.push_back(std::move(e));
            if (!detail::save_record(record, error)) return false;
        }
        if (!create_directories(*it)) { error = "cannot create the folder " + *it; return false; }
    }
    return true;
}

std::string second_foreign(std::string_view path) {
    return std::string(path) + " is not ours and " + detail::side_path(path) + " already holds an earlier one: move one of them away";
}

// A shell start file: a link at its name is followed, the file it names rewritten.
bool start_file_of(std::string_view path, std::string& file) {
    if (detail::entry_kind(path) != detail::EntryKind::Link) { file = path; return true; }
    file = resolved_path(path);
    return !file.empty();
}

bool read_start_file(std::string_view file, std::string& text, std::string& error) {
    std::vector<std::uint8_t> bytes;
    if (!read_file_bounded(file, kStartFileMaxBytes, bytes)) { error = "cannot read " + std::string(file) + ": unreadable or larger than 1 MiB"; return false; }
    text.assign(bytes.begin(), bytes.end());
    return true;
}

// Rewrites a start file whole with its permission bits kept.
bool write_start_file(std::string_view file, std::string_view text, std::string& error) {
    std::uint32_t mode = 0;
    const bool had_mode = detail::file_mode(file, mode);
    const std::string tmp = temp_sibling(file);
    const bool written = had_mode ? (create_private(tmp, as_bytes(text)) || write_text(tmp, text)) : write_text(tmp, text);
    if (!written || (had_mode && !detail::set_file_mode(tmp, mode)) || !rename(tmp, file)) {
        (void)remove_file(tmp);
        error = "cannot write " + std::string(file);
        return false;
    }
    return true;
}

// The jage block of a start file: [begin, end) with its end line's newline; a damaged block is refused with the line named.
struct BlockSpan {
    bool found = false;
    std::size_t begin = 0, end = 0;
};
bool find_block(std::string_view text, std::string_view file, BlockSpan& out, std::string& error) {
    out = {};
    std::size_t pos = 0, line = 1, open_line = 0;
    bool open = false;
    while (pos < text.size()) {
        const std::size_t eol = text.find('\n', pos);
        const std::size_t stop = eol == std::string_view::npos ? text.size() : eol, next = eol == std::string_view::npos ? text.size() : eol + 1;
        std::string_view l = text.substr(pos, stop - pos);
        if (!l.empty() && l.back() == '\r') l.remove_suffix(1);
        const std::string where = std::string(file) + " line " + std::to_string(line);
        if (l == kBlockBegin) {
            if (open || out.found) { error = where + ": a second jage block begins here; leave one"; return false; }
            open = true;
            open_line = line;
            out.begin = pos;
        } else if (l == kBlockEnd) {
            if (!open) { error = where + ": a jage block ends here without its begin line"; return false; }
            open = false;
            out.found = true;
            out.end = next;
        }
        pos = next;
        ++line;
    }
    if (open) { error = std::string(file) + " line " + std::to_string(open_line) + ": the jage block that begins here has no end line"; return false; }
    return true;
}

bool place_block(std::string_view path, std::string_view block, IntegrationRecord& record, std::vector<std::string>& kept, std::string& error) {
    const std::string p(path);
    kept.push_back(p);
    std::string file;
    if (!start_file_of(p, file)) { error = p + " is a link to nothing"; return false; }
    const At at = what_at(file);
    if (at == At::Other) { error = file + " is no file"; return false; }
    std::string text;
    if (at == At::File && !read_start_file(file, text, error)) return false;
    BlockSpan span;
    if (!find_block(text, file, span, error)) return false;
    std::ptrdiff_t i = detail::find_entry(record, IntegrationGroup::Path, IntegrationChange::Block, p);
    std::string next;
    if (span.found) {
        next = text.substr(0, span.begin) + std::string(block) + text.substr(span.end);
        if (next == text) {
            if (i < 0) {
                IntegrationEntry e;
                e.group = IntegrationGroup::Path;
                e.change = IntegrationChange::Block;
                e.path = p;
                record.entries.push_back(std::move(e));
                return detail::save_record(record, error);
            }
            if (!record.entries[static_cast<std::size_t>(i)].pending) return true;
            record.entries[static_cast<std::size_t>(i)].pending = false;
            return detail::save_record(record, error);
        }
        if (i < 0) {
            IntegrationEntry e;
            e.group = IntegrationGroup::Path;
            e.change = IntegrationChange::Block;
            e.path = p;
            e.pending = true;
            record.entries.push_back(std::move(e));
            i = static_cast<std::ptrdiff_t>(record.entries.size() - 1);
            if (!detail::save_record(record, error)) return false;
        }
    } else {
        const bool newline = !text.empty() && text.back() != '\n';
        next = text + (newline ? "\n" : "") + std::string(block);
        if (i < 0) {
            IntegrationEntry e;
            e.group = IntegrationGroup::Path;
            e.change = IntegrationChange::Block;
            e.path = p;
            record.entries.push_back(std::move(e));
            i = static_cast<std::ptrdiff_t>(record.entries.size() - 1);
        }
        IntegrationEntry& e = record.entries[static_cast<std::size_t>(i)];
        e.created = e.created || at == At::Missing;
        e.newline = newline;
        e.pending = true;
        if (!detail::save_record(record, error)) return false;
    }
    if (!write_start_file(file, next, error)) return false;
    IntegrationEntry& e = record.entries[static_cast<std::size_t>(i)];
    if (!e.pending) return true;
    e.pending = false;
    return detail::save_record(record, error);
}

// Cuts the block out of its file; a file the call made and nothing else holds goes.
bool undo_block(const IntegrationEntry& e, std::string& why) {
    std::string file;
    if (!start_file_of(e.path, file) || what_at(file) == At::Missing) return true;
    std::string text;
    if (!read_start_file(file, text, why)) return false;
    BlockSpan span;
    if (!find_block(text, file, span, why)) return false;
    if (!span.found) return true;
    std::string rest = text.substr(0, span.begin) + text.substr(span.end);
    if (e.newline && span.end == text.size() && !rest.empty() && rest.back() == '\n') rest.pop_back();
    if (e.created && rest.empty() && what_at(e.path) == At::File) {
        if (!remove_file(e.path)) { why = "cannot remove " + e.path; return false; }
        return true;
    }
    return write_start_file(file, rest, why);
}

// Undoes one change on disk while it is still what was written; true when the entry is done with.
bool undo_disk(const IntegrationEntry& e, std::string& why) {
    const At at = what_at(e.path);
    if (e.change == IntegrationChange::Directory) {
        if (at != At::Other || !is_directory(e.path)) return true;
        bool not_empty = false;
        if (detail::remove_empty_directory(e.path, not_empty) || not_empty) return true;  // a folder that holds what others put there stays
        why = "cannot remove the folder " + e.path;
        return false;
    }
    if (e.change == IntegrationChange::Block) return undo_block(e, why);
    bool free = at == At::Missing;
    if (!free) {
        bool ours = false;
        if (e.change == IntegrationChange::File && at == At::File) {
            std::string have;
            ours = file_sha256(e.path, have) && have == e.sha256;
        } else if (e.change == IntegrationChange::Link && at == At::Link) {
            const std::string now = resolved_path(e.path);
            ours = now.empty() || now == resolved_path(e.target);
        }
        if (ours) {
            if (!(e.change == IntegrationChange::Link ? remove_link(e.path) : remove_file(e.path))) { why = "cannot remove " + e.path; return false; }
            free = true;
        } else if (!e.pending) {
            detail::warn(e.path + " is left in place: it is no longer what integration wrote there");
        }
    }
    const std::string side = detail::side_path(e.path);
    if (e.displaced && something_at(side)) {
        if (!free) {
            detail::warn(side + " keeps the entry that was there before; " + e.path + " holds another one now");
        } else {
            std::string reason;
            if (!rename(side, e.path, &reason)) { why = "cannot put " + side + " back: " + reason; return false; }
        }
    }
    return true;
}

bool desktop_id_valid(std::string_view id) {
    if (id.empty() || id.front() == '.' || id.back() == '.' || id.find("..") != std::string_view::npos || id.find('.') == std::string_view::npos) return false;
    return std::all_of(id.begin(), id.end(), [](char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-'; });
}

// Control characters other than tab, newline and return have no escape in a desktop entry.
bool desktop_text_valid(std::string_view s) {
    return std::none_of(s.begin(), s.end(), [](char c) { return (static_cast<unsigned char>(c) < 0x20 && c != '\n' && c != '\t' && c != '\r') || c == 0x7F; });
}

// A string value: backslash and control characters escaped, a leading space kept as \s.
std::string desktop_string(std::string_view s) {
    std::string out;
    for (std::size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        if (c == '\\') out += "\\\\";
        else if (c == '\n') out += "\\n";
        else if (c == '\t') out += "\\t";
        else if (c == '\r') out += "\\r";
        else if (c == ' ' && i == 0) out += "\\s";
        else out += c;
    }
    return out;
}

// A text for printf's %b, whose \0ddd is a byte in octal digits; empty for one that is ASCII already.
std::string printf_escaped(std::string_view s) {
    if (std::ranges::all_of(s, [](char c) { return static_cast<unsigned char>(c) < 0x80; })) return {};
    std::string out;
    for (const char c : s) {
        const unsigned byte = static_cast<unsigned char>(c);
        if (c == '\\') out += "\\\\";
        else if (byte < 0x80) out += c;
        else {
            out += "\\0";
            for (const unsigned shift : {6U, 3U, 0U}) out += static_cast<char>('0' + ((byte >> shift) & 7U));
        }
    }
    return out;
}

// One argument of Exec: % doubled, quoted when it holds a reserved character, the quote's own escapes added.
std::string exec_argument(std::string_view a) {
    std::string plain;
    for (const char c : a) {
        if (c == '%') plain += "%%";
        else plain += c;
    }
    constexpr std::string_view reserved = " \t\n\"'\\><~|&;$*?#()`";
    if (!plain.empty() && plain.find_first_of(reserved) == std::string::npos) return plain;
    std::string out = "\"";
    for (const char c : plain) {
        if (c == '"' || c == '`' || c == '$' || c == '\\') out += '\\';
        out += c;
    }
    out += '"';
    return out;
}

bool list_value_valid(std::string_view v) {
    return !v.empty() && std::none_of(v.begin(), v.end(), [](char c) { return c == ';' || c == '\n' || c == '\r' || c == '\\' || static_cast<unsigned char>(c) < 0x20; });
}

bool png_size_of(std::span<const std::uint8_t> b, std::uint32_t& width, std::uint32_t& height) {
    static constexpr std::uint8_t sig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    if (b.size() < 24 || !std::equal(sig, sig + 8, b.begin()) || b[12] != 'I' || b[13] != 'H' || b[14] != 'D' || b[15] != 'R') return false;
    const auto be32 = [&](std::size_t o) { return (std::uint32_t{b[o]} << 24) | (std::uint32_t{b[o + 1]} << 16) | (std::uint32_t{b[o + 2]} << 8) | std::uint32_t{b[o + 3]}; };
    width = be32(16);
    height = be32(20);
    return width > 0 && height > 0;
}

std::string hicolor_size_list() {
    std::string s;
    for (const std::uint32_t n : kHicolorSizes) s += (s.empty() ? "" : ", ") + std::to_string(n);
    return s;
}

std::string sh_quoted(std::string_view s) {
    std::string out = "'";
    for (const char c : s) {
        if (c == '\'') out += "'\\''";
        else out += c;
    }
    return out + "'";
}

std::string fish_quoted(std::string_view s) {
    std::string out = "'";
    for (const char c : s) {
        if (c == '\\' || c == '\'') out += '\\';
        out += c;
    }
    return out + "'";
}

std::string fish_text(std::string_view dir) {
    const std::string q = fish_quoted(dir);
    return "# Written by JAGE Engine; removed with it.\nif not contains -- " + q + " $PATH\n    set -gx PATH $PATH " + q + "\nend\n";
}

// An element of a colon-separated search path names `dir` itself or resolves to it.
bool on_search_path(std::string_view search_path, std::string_view dir) {
    const std::string want = normalize(dir), resolved = resolved_path(dir);
    std::size_t pos = 0;
    while (pos <= search_path.size()) {
        const std::size_t colon = search_path.find(':', pos);
        const std::string_view element = search_path.substr(pos, colon == std::string_view::npos ? std::string_view::npos : colon - pos);
        if (!element.empty() && (normalize(element) == want || (!resolved.empty() && resolved_path(element) == resolved))) return true;
        if (colon == std::string_view::npos) break;
        pos = colon + 1;
    }
    return false;
}

std::string find_program(std::string_view search_path, std::string_view name) {
    std::size_t pos = 0;
    while (pos <= search_path.size()) {
        const std::size_t colon = search_path.find(':', pos);
        const std::string_view element = search_path.substr(pos, colon == std::string_view::npos ? std::string_view::npos : colon - pos);
        if (!element.empty() && element.front() == '/') {
            const std::string candidate = join(element, name);
            if (is_executable(candidate)) return candidate;
        }
        if (colon == std::string_view::npos) break;
        pos = colon + 1;
    }
    return {};
}

std::string root_form(std::string_view root) { return root.empty() ? std::string() : normalize(root); }

// `path` is `root` or lies below it, by the system's rule for spellings.
bool within(std::string_view path, std::string_view root) {
    if (root.empty() || path.empty()) return false;
    if (detail::same_path_text(path, root)) return true;
    const std::size_t n = root.back() == '/' ? root.size() - 1 : root.size();
    return path.size() > n + 1 && path[n] == '/' && detail::same_path_text(path.substr(0, n), root.substr(0, n));
}

bool below(std::string_view path, std::string_view root) { return within(path, root) && !detail::same_path_text(path, root); }

[[maybe_unused]] bool env_lookup(std::string_view name, std::string& value, void*) { return get_env(name, value); }

}  // namespace

namespace detail {

bool save_record(IntegrationRecord& record, std::string& error) {
    if (record.save == nullptr || record.save(record, record.save_user)) return true;
    error = "the integration record could not be saved; nothing more was changed";
    return false;
}

void warn(std::string_view message) { core::emit(core::Severity::Warning, "platform", message); }

bool same_path_text(std::string_view a, std::string_view b) noexcept {
#if defined(_WIN32) || defined(__APPLE__)
    const auto lower = [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; };
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [&](char x, char y) { return lower(x) == lower(y); });
#else
    return a == b;
#endif
}

bool same_place(std::string_view a, std::string_view b) {
    if (same_path_text(a, b)) return true;
    if (!same_path_text(file_name(a), file_name(b))) return false;
    const std::string pa = resolved_path(parent_path(a));
    return !pa.empty() && same_path_text(pa, resolved_path(parent_path(b)));
}

std::ptrdiff_t find_entry(const IntegrationRecord& record, IntegrationGroup group, IntegrationChange change, std::string_view path, std::string_view name) {
    for (std::size_t i = 0; i < record.entries.size(); ++i) {
        const IntegrationEntry& e = record.entries[i];
        if (e.group == group && e.change == change && same_path_text(e.path, path) && same_path_text(e.name, name)) return static_cast<std::ptrdiff_t>(i);
    }
    return -1;
}

std::string hex(std::string_view bytes) {
    static constexpr char digits[] = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 2);
    for (const char c : bytes) {
        const auto b = static_cast<unsigned char>(c);
        out += digits[b >> 4];
        out += digits[b & 0x0F];
    }
    return out;
}

std::string side_path(std::string_view path) { return std::string(path) + ".jage-previous"; }

bool unhex(std::string_view text, std::string& out) {
    if (!is_hex(text)) return false;
    const auto nibble = [](char c) { return c <= '9' ? c - '0' : c - 'a' + 10; };
    out.clear();
    for (std::size_t i = 0; i < text.size(); i += 2) out += static_cast<char>(nibble(text[i]) * 16 + nibble(text[i + 1]));
    return true;
}

bool place_file(IntegrationGroup group, std::string_view path, std::string_view bytes, IntegrationRecord& record, std::vector<std::string>& kept, std::string& error,
                bool ours_at_path) {
    keep_with_parents(path, kept);
    const std::string p(path), side = side_path(p), want = core::sha256(bytes).hex();
    const At at = what_at(p);
    if (at == At::Other) { error = p + " is a folder or nothing the system can name; an entry is never written over it"; return false; }
    std::string have;
    if (at == At::File && !file_sha256(p, have)) have.clear();
    std::ptrdiff_t i = find_entry(record, group, IntegrationChange::File, p);
    const bool current = at == At::File && have == want;
    const bool own = at == At::Missing || current || ours_at_path || (i >= 0 && !have.empty() && have == record.entries[static_cast<std::size_t>(i)].sha256);
    if (current) {
        if (i < 0) {
            IntegrationEntry e;
            e.group = group;
            e.path = p;
            e.sha256 = want;
            e.displaced = something_at(side);
            record.entries.push_back(std::move(e));
            return save_record(record, error);
        }
        IntegrationEntry& e = record.entries[static_cast<std::size_t>(i)];
        if (e.sha256 == want && !e.pending) return true;
        e.sha256 = want;
        e.pending = false;
        return save_record(record, error);
    }
    if (!own && something_at(side)) { error = second_foreign(p); return false; }
    if (i < 0) {
        if (!make_folders(group, parent_path(p), record, error)) return false;
        IntegrationEntry e;
        e.group = group;
        e.path = p;
        e.sha256 = want;
        e.displaced = !own || something_at(side);
        e.pending = true;
        record.entries.push_back(std::move(e));
        i = static_cast<std::ptrdiff_t>(record.entries.size() - 1);
        if (!save_record(record, error)) return false;
    } else if (!own) {
        IntegrationEntry& e = record.entries[static_cast<std::size_t>(i)];
        e.displaced = true;
        e.pending = true;
        e.sha256 = want;
        if (!save_record(record, error)) return false;
    }
    if (!own) {
        std::string why;
        if (!rename(p, side, &why)) { error = "cannot move " + p + " aside: " + why; return false; }
        if (!save_record(record, error)) return false;
    }
    if (!write_file(p, as_bytes(bytes))) { error = "cannot write " + p; return false; }
    IntegrationEntry& e = record.entries[static_cast<std::size_t>(i)];
    if (!e.pending && e.sha256 == want) return true;
    e.pending = false;
    e.sha256 = want;
    return save_record(record, error);
}

bool place_link(IntegrationGroup group, std::string_view path, std::string_view target, IntegrationRecord& record, std::vector<std::string>& kept, std::string& error) {
    keep_with_parents(path, kept);
    const std::string p(path), side = side_path(p), t(target);
    const std::string want = resolved_path(t);
    if (want.empty()) { error = t + " does not exist"; return false; }
    const At at = what_at(p);
    if (at == At::Other) { error = p + " is a folder or nothing the system can name; an entry is never written over it"; return false; }
    const std::string now = at == At::Link ? resolved_path(p) : std::string();
    std::ptrdiff_t i = find_entry(record, group, IntegrationChange::Link, p);
    const bool current = at == At::Link && now == want;
    const bool own = at == At::Missing || current || (i >= 0 && at == At::Link && (now.empty() || now == resolved_path(record.entries[static_cast<std::size_t>(i)].target)));
    if (current) {
        if (i < 0) {
            IntegrationEntry e;
            e.group = group;
            e.change = IntegrationChange::Link;
            e.path = p;
            e.target = t;
            e.displaced = something_at(side);
            record.entries.push_back(std::move(e));
            return save_record(record, error);
        }
        IntegrationEntry& e = record.entries[static_cast<std::size_t>(i)];
        if (e.target == t && !e.pending) return true;
        e.target = t;
        e.pending = false;
        return save_record(record, error);
    }
    if (!own && something_at(side)) { error = second_foreign(p); return false; }
    if (i < 0) {
        if (!make_folders(group, parent_path(p), record, error)) return false;
        IntegrationEntry e;
        e.group = group;
        e.change = IntegrationChange::Link;
        e.path = p;
        e.target = t;
        e.displaced = !own || something_at(side);
        e.pending = true;
        record.entries.push_back(std::move(e));
        i = static_cast<std::ptrdiff_t>(record.entries.size() - 1);
        if (!save_record(record, error)) return false;
    } else if (!own) {
        IntegrationEntry& e = record.entries[static_cast<std::size_t>(i)];
        e.displaced = true;
        e.pending = true;
        e.target = t;
        if (!save_record(record, error)) return false;
    }
    if (!own) {
        std::string why;
        if (!rename(p, side, &why)) { error = "cannot move " + p + " aside: " + why; return false; }
        if (!save_record(record, error)) return false;
    } else if (at == At::Link && !remove_link(p)) {
        error = "cannot remove the link " + p;
        return false;
    }
    if (!create_directory_link(t, p)) { error = "cannot create the link " + p; return false; }
    IntegrationEntry& e = record.entries[static_cast<std::size_t>(i)];
    if (!e.pending && e.target == t) return true;
    e.pending = false;
    e.target = t;
    return save_record(record, error);
}

bool entry_allowed(const IntegrationRoots& roots, const IntegrationEntry& e, std::string& why) {
    const auto refuse = [&](std::string_view reason) {
        why = "the record's " + std::string(group_name(e.group)) + " " + std::string(change_name(e.change)) + " entry " + quoted(e.path) + " " + std::string(reason) +
              "; it stays in the record and nothing was touched";
        return false;
    };
    if (!on_disk(e.change)) {
        if (e.change == IntegrationChange::RegistryListItem) {
            if (e.group == IntegrationGroup::Path && e.path == kEnvironmentKey && e.name == kPathValue && !e.item.empty()) return true;
            return refuse("is not an element of the user's Path value");
        }
        const std::string_view id = std::string_view(e.path).substr(std::min(e.path.size(), kUninstallKey.size()));
        if (e.group != IntegrationGroup::Uninstall || !e.path.starts_with(kUninstallKey) || id.empty() || id.size() > 200 || id.find('\\') != std::string_view::npos)
            return refuse("is no key of its own below Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall");
        if (e.change == IntegrationChange::RegistryValue && std::find(std::begin(kUninstallValues), std::end(kUninstallValues), e.name) == std::end(kUninstallValues))
            return refuse("names the value " + quoted(e.name) + ", which the uninstall entry does not write");
        return true;
    }
    if (!is_absolute(e.path) || normalize(e.path) != e.path) return refuse("is no absolute normalized path");
    const std::string apps = root_form(roots.applications), icons = root_form(roots.icons), home = root_form(roots.home), bin = root_form(roots.user_bin);
    const std::string fish = roots.config.empty() ? std::string() : join(root_form(roots.config), "fish/conf.d");
    bool ok = false;
    switch (e.group) {
        case IntegrationGroup::Application:
            if (e.change == IntegrationChange::File || e.change == IntegrationChange::Link) ok = below(e.path, apps) || below(e.path, icons);
            if (e.change == IntegrationChange::Directory) ok = within(e.path, apps) || within(e.path, icons) || within(apps, e.path) || within(icons, e.path);
            break;
        case IntegrationGroup::Path:
            if (e.change == IntegrationChange::File) ok = !fish.empty() && same_path_text(e.path, join(fish, "jage.fish"));
            if (e.change == IntegrationChange::Link) ok = !bin.empty() && same_path_text(parent_path(e.path), bin);
            if (e.change == IntegrationChange::Block)
                ok = !home.empty() && std::any_of(kStartFiles.begin(), kStartFiles.end(), [&](std::string_view f) { return same_path_text(e.path, join(home, f)); });
            if (e.change == IntegrationChange::Directory) ok = within(e.path, bin) || within(bin, e.path) || within(e.path, fish) || within(fish, e.path);
            break;
        case IntegrationGroup::Uninstall: break;
    }
    return ok || refuse("lies outside the folders this call was given");
}

bool undo_group(const IntegrationRoots& roots, IntegrationGroup group, const std::vector<std::string>& kept, IntegrationRecord& record, std::string& error) {
    bool ok = true, registry = false;
    for (std::size_t i = record.entries.size(); i-- > 0;) {
        const IntegrationEntry& e = record.entries[i];
        if (e.group != group) continue;
        if (!on_disk(e.change)) { registry = true; continue; }
        if (std::any_of(kept.begin(), kept.end(), [&](const std::string& k) { return same_place(e.path, k); })) continue;
        std::string why;
        if (!entry_allowed(roots, e, why) || !undo_disk(e, why)) {
            append_error(error, why);
            ok = false;
            continue;
        }
        record.entries.erase(record.entries.begin() + static_cast<std::ptrdiff_t>(i));
        if (!save_record(record, error)) return false;
    }
    if (registry && !undo_registry_entries(roots, group, kept, record, error)) ok = false;
    return ok;
}

void xdg_refresh(const IntegrationRoots& roots, bool types) {
    if (!roots.register_with_system) return;
    if (!roots.icons.empty() && is_directory(join(roots.icons, "hicolor"))) (void)touch_modified_time(join(roots.icons, "hicolor"));
    if (roots.applications.empty() || !is_directory(roots.applications)) return;
    if (!types && !exists(join(roots.applications, "mimeinfo.cache"))) return;
    const std::string tool = find_program(roots.search_path, "update-desktop-database");
    if (tool.empty()) return;
    const std::string_view args[] = {"-q", roots.applications};
    ProcessResult result;
    if (!run_process(ProgramClass::Toolchain, tool, args, result) || result.exit_code != 0) warn("update-desktop-database did not update " + roots.applications + ": " + result.stderr_text);
}

std::string path_block_text(std::string_view directory) {
    const std::string q = sh_quoted(directory);
    return std::string(kBlockBegin) + "\n# Written by JAGE Engine; removed with it. Changes inside this block are lost.\ncase \":${PATH}:\" in\n  *:" + q +
           ":*) ;;\n  *) PATH=\"${PATH:+${PATH}:}\"" + q + "; export PATH ;;\nesac\n" + std::string(kBlockEnd) + "\n";
}

bool shell_add_user_path(const IntegrationRoots& roots, const UserPath& path, ShellStyle style, IntegrationRecord& record, std::string& error) {
    const std::string& dir = path.directory;
    if (dir.empty() || dir.front() != '/' || dir.find_first_of(std::string_view("\n\r\0", 3)) != std::string::npos) {
        error = "the PATH folder " + quoted(dir) + " is no absolute path free of line breaks and NUL";
        return false;
    }
    if (roots.home.empty()) { error = "no home folder: HOME is not set"; return false; }
    const std::string home = root_form(roots.home);
    std::string block_dir = normalize(dir);
    std::vector<std::string> kept;
    bool block = true;
    if (style == ShellStyle::Linux) {
        if (roots.user_bin.empty()) { error = "no folder for the user's programs: HOME is not set"; return false; }
        const std::string bin = root_form(roots.user_bin);
        for (const std::string& program : path.programs) {
            if (program.empty() || program == "." || program == ".." || program.find_first_of(std::string_view("/\n\r\0", 4)) != std::string::npos) {
                error = quoted(program) + " is no program name";
                return false;
            }
            const std::string target = join(block_dir, program);
            if (!exists(target)) { error = "the program " + target + " does not exist"; return false; }
            if (!place_link(IntegrationGroup::Path, join(bin, program), target, record, kept, error)) return false;
        }
        block_dir = bin;
        block = !on_search_path(roots.search_path, bin);
    }
    if (block) {
        const auto there = [&](std::string_view name) { return something_at(join(home, name)); };
        std::string bash = ".profile";
        for (const std::string_view name : {".bash_profile", ".bash_login", ".profile"})
            if (there(name)) { bash = name; break; }
        std::vector<std::string> files;
        if (style == ShellStyle::MacOS) files = {".zshenv", bash};
        else {
            files = {bash};
            if (there(".bashrc")) files.emplace_back(".bashrc");
            if (there(".zshenv") || file_name(roots.login_shell) == "zsh") files.emplace_back(".zshenv");
        }
        const std::string text = path_block_text(block_dir);
        for (const std::string& f : files)
            if (!place_block(join(home, f), text, record, kept, error)) return false;
    }
    if (!roots.config.empty() && is_directory(join(root_form(roots.config), "fish")) &&
        !place_file(IntegrationGroup::Path, join(root_form(roots.config), "fish/conf.d/jage.fish"), fish_text(block_dir), record, kept, error))
        return false;
    return undo_group(roots, IntegrationGroup::Path, kept, record, error);
}

bool png_size(std::string_view path, std::uint32_t& width, std::uint32_t& height) {
    std::vector<std::uint8_t> bytes;
    return read_file_bounded(path, kIconMaxBytes, bytes) && png_size_of(bytes, width, height);
}

bool desktop_entry_text(const ApplicationEntry& entry, std::string_view icon_name, std::string& out, std::string& error) {
    if (!desktop_id_valid(entry.id)) { error = "the id \"" + entry.id + "\" is no reverse-DNS name of letters, digits, '.', '_' and '-'"; return false; }
    if (entry.name.empty()) { error = "an application entry needs a name"; return false; }
    if (entry.beside.find('/') != std::string::npos) { error = "the program \"" + entry.beside + "\" is no file name"; return false; }
    if (entry.beside.empty() && (entry.target.empty() || entry.target.front() != '/')) { error = "the program \"" + entry.target + "\" is no absolute path"; return false; }
    if (entry.target.find('=') != std::string::npos) { error = "the program's path \"" + entry.target + "\" holds '=', which Exec cannot name"; return false; }
    for (const std::string* s : {&entry.name, &entry.comment, &entry.target, &entry.beside, &entry.window_class})
        if (!desktop_text_valid(*s)) { error = quoted(*s) + " holds a control character a desktop entry cannot write"; return false; }
    for (const std::string& a : entry.arguments)
        if (!desktop_text_valid(a)) { error = quoted(a) + " holds a control character a desktop entry cannot write"; return false; }
    for (const std::string& t : entry.opened_types)
        if (!list_value_valid(t) || t.find('/') == std::string::npos) { error = "\"" + t + "\" is no MIME type"; return false; }
    for (const std::string& c : entry.categories)
        if (!list_value_valid(c)) { error = "\"" + c + "\" is no category"; return false; }
    std::string exec = exec_argument(entry.target);
    // %k is where the entry lies, or a link to it; Exec is ASCII, so printf makes the other characters of a name
    if (!entry.beside.empty()) {
        const std::string escaped = printf_escaped(entry.beside);
        const std::string program = escaped.empty() ? "$0" : "$(printf %b \"$0\")";
        exec = "sh -c " + exec_argument("here=$(dirname \"$(readlink -f \"$1\")\") && shift && exec \"$here/" + program + "\" \"$@\"") + " " + exec_argument(escaped.empty() ? entry.beside : escaped) + " %k";
    }
    for (const std::string& a : entry.arguments) exec += " " + exec_argument(a);
    if (!entry.opened_types.empty()) exec += " %F";
    out = "[Desktop Entry]\nType=Application\nVersion=1.5\nName=" + desktop_string(entry.name) + "\n";
    if (!entry.comment.empty()) out += "Comment=" + desktop_string(entry.comment) + "\n";
    out += "Exec=" + desktop_string(exec) + "\n";
    if (!icon_name.empty()) out += "Icon=" + std::string(icon_name) + "\n";
    out += "Terminal=false\n";
    if (!entry.categories.empty()) {
        out += "Categories=";
        for (const std::string& c : entry.categories) out += c + ";";
        out += "\n";
    }
    if (!entry.opened_types.empty()) {
        out += "MimeType=";
        for (const std::string& t : entry.opened_types) out += t + ";";
        out += "\n";
    }
    if (!entry.window_class.empty()) out += "StartupWMClass=" + desktop_string(entry.window_class) + "\n";
    return true;
}

bool xdg_add_application_entry(const IntegrationRoots& roots, const ApplicationEntry& entry, IntegrationRecord& record, std::string& error) {
    if (roots.applications.empty()) { error = "no applications folder: neither XDG_DATA_HOME nor HOME is set"; return false; }
    std::string icon_bytes, icon_path, text;
    if (!entry.icon.empty()) {
        std::vector<std::uint8_t> bytes;
        std::uint32_t w = 0, h = 0;
        if (!read_file_bounded(entry.icon, kIconMaxBytes, bytes)) { error = "cannot read the icon " + entry.icon; return false; }
        if (!png_size_of(bytes, w, h) || w != h) { error = "the icon " + entry.icon + " is no square PNG"; return false; }
        if (std::find(kHicolorSizes.begin(), kHicolorSizes.end(), w) == kHicolorSizes.end()) {
            error = "the icon " + entry.icon + " is " + std::to_string(w) + "x" + std::to_string(h) + "; the hicolor theme lists the sizes " + hicolor_size_list();
            return false;
        }
        if (roots.icons.empty()) { error = "no icons folder for the icon"; return false; }
        const std::string size = std::to_string(w) + "x" + std::to_string(h);
        icon_path = join(join(join(join(root_form(roots.icons), "hicolor"), size), "apps"), entry.id + ".png");
        icon_bytes.assign(bytes.begin(), bytes.end());
    }
    if (!desktop_entry_text(entry, entry.icon.empty() ? std::string_view() : std::string_view(entry.id), text, error)) return false;
    std::vector<std::string> kept;
    if (!icon_path.empty() && !place_file(IntegrationGroup::Application, icon_path, icon_bytes, record, kept, error)) return false;
    if (!place_file(IntegrationGroup::Application, join(root_form(roots.applications), entry.id + ".desktop"), text, record, kept, error)) return false;
    const bool ok = undo_group(roots, IntegrationGroup::Application, kept, record, error);
    xdg_refresh(roots, !entry.opened_types.empty());
    return ok;
}

#if !defined(_WIN32)
IntegrationRoots integration_roots_from([[maybe_unused]] bool (*lookup)(std::string_view, std::string&, void*), [[maybe_unused]] void* user) {
    IntegrationRoots r;
#if defined(JAGE_INTEGRATION_XDG) || defined(JAGE_INTEGRATION_MACOS)
    const auto absolute = [&](std::string_view name) {
        std::string v;
        return lookup(name, v, user) && !v.empty() && v.front() == '/' ? normalize(v) : std::string();
    };
    std::string db_home;
    user_database(db_home, r.login_shell);
    r.home = absolute("HOME");
    if (r.home.empty() && !db_home.empty() && db_home.front() == '/') r.home = normalize(db_home);
    if (!lookup("PATH", r.search_path, user)) r.search_path.clear();
    r.config = absolute("XDG_CONFIG_HOME");
    if (r.config.empty() && !r.home.empty()) r.config = join(r.home, ".config");
#if defined(JAGE_INTEGRATION_XDG)
    std::string data = absolute("XDG_DATA_HOME");
    if (data.empty() && !r.home.empty()) data = join(r.home, ".local/share");
    if (!data.empty()) {
        r.applications = join(data, "applications");
        r.icons = join(data, "icons");
    }
    if (!r.home.empty()) r.user_bin = join(r.home, ".local/bin");
#endif
#endif
    return r;
}

bool undo_registry_entries(const IntegrationRoots&, IntegrationGroup group, const std::vector<std::string>& kept, IntegrationRecord& record, std::string& error) {
    bool ok = true;
    for (const IntegrationEntry& e : record.entries) {
        if (e.group != group || on_disk(e.change)) continue;
        const std::string id = e.path + "\n" + e.name + (e.change == IntegrationChange::RegistryListItem ? "\n" + e.item : std::string());
        if (std::find(kept.begin(), kept.end(), id) != kept.end()) continue;
        append_error(error, "the record's registry entry " + quoted(e.path) + " stays: this system has no registry");
        ok = false;
    }
    return ok;
}
#endif

#if !defined(_WIN32) && !defined(JAGE_INTEGRATION_NO_OS)
bool remove_empty_directory(std::string_view path, bool& not_empty) {
    not_empty = false;
    if (::rmdir(std::string(path).c_str()) == 0) return true;
    not_empty = errno == ENOTEMPTY || errno == EEXIST;
    return false;
}

bool file_mode(std::string_view path, std::uint32_t& mode) {
    struct ::stat st{};
    if (::stat(std::string(path).c_str(), &st) != 0) return false;
    mode = static_cast<std::uint32_t>(st.st_mode) & 07777u;
    return true;
}

bool set_file_mode(std::string_view path, std::uint32_t mode) { return ::chmod(std::string(path).c_str(), static_cast<mode_t>(mode)) == 0; }

void user_database(std::string& home, std::string& shell) {
    home.clear();
    shell.clear();
    const long hint = ::sysconf(_SC_GETPW_R_SIZE_MAX);
    std::vector<char> buffer(static_cast<std::size_t>(hint > 0 ? hint : 16384));
    struct ::passwd pw{};
    struct ::passwd* found = nullptr;
    if (::getpwuid_r(::getuid(), &pw, buffer.data(), buffer.size(), &found) != 0 || found == nullptr) return;
    if (pw.pw_dir != nullptr) home = pw.pw_dir;
    if (pw.pw_shell != nullptr) shell = pw.pw_shell;
}
#elif !defined(_WIN32)
bool remove_empty_directory(std::string_view, bool& not_empty) {
    not_empty = false;
    return false;
}
bool file_mode(std::string_view, std::uint32_t&) { return false; }
bool set_file_mode(std::string_view, std::uint32_t) { return false; }
void user_database(std::string& home, std::string& shell) {
    home.clear();
    shell.clear();
}
#endif

}  // namespace detail

std::string window_class_name(std::string_view program) {
    constexpr std::string_view digits = "0123456789ABCDEF";
    std::string out;
    for (const char c : program) {
        const unsigned byte = static_cast<unsigned char>(c);
        if (byte >= 0x20 && byte < 0x7F) out += c;
        else out.append({'%', digits[byte >> 4], digits[byte & 15U]});
    }
    return out.empty() ? std::string("jage") : out;
}

std::string integration_record_json(const IntegrationRecord& record) {
    json::Array entries;
    for (const IntegrationEntry& e : record.entries) {
        json::Object o{{"group", json::Value(group_name(e.group))}, {"change", json::Value(change_name(e.change))}, {"path", json::Value(e.path)}};
        if (e.pending) o.emplace_back("pending", json::Value(true));
        switch (e.change) {
            case IntegrationChange::Directory: break;
            case IntegrationChange::File:
                o.emplace_back("sha256", json::Value(e.sha256));
                o.emplace_back("displaced", json::Value(e.displaced));
                break;
            case IntegrationChange::Link:
                o.emplace_back("target", json::Value(e.target));
                o.emplace_back("displaced", json::Value(e.displaced));
                break;
            case IntegrationChange::Block:
                o.emplace_back("created", json::Value(e.created));
                o.emplace_back("newline", json::Value(e.newline));
                break;
            case IntegrationChange::RegistryKey: o.emplace_back("created", json::Value(e.created)); break;
            case IntegrationChange::RegistryValue:
                o.emplace_back("name", json::Value(e.name));
                o.emplace_back("type", json::Value(e.type));
                o.emplace_back("data", json::Value(e.data));
                if (e.previous_type >= 0) {
                    o.emplace_back("previous_type", json::Value(e.previous_type));
                    o.emplace_back("previous_data", json::Value(e.previous_data));
                }
                break;
            case IntegrationChange::RegistryListItem:
                o.emplace_back("name", json::Value(e.name));
                o.emplace_back("item", json::Value(e.item));
                o.emplace_back("created", json::Value(e.created));
                break;
        }
        entries.emplace_back(std::move(o));
    }
    return json::write(json::Value(json::Object{{"format", json::Value(kRecordFormat)}, {"version", json::Value(1)}, {"entries", json::Value(std::move(entries))}}));
}

bool parse_integration_record(std::string_view text, IntegrationRecord& out, std::string& error) {
    json::Value v;
    json::ParseError pe;
    if (!json::parse(text, v, pe)) { error = "integration record: " + pe.message; return false; }
    const json::Value* format = v.find("format");
    const json::Value* version = v.find("version");
    const json::Value* entries = v.find("entries");
    if (format == nullptr || format->type() != json::Type::String || format->as_string() != kRecordFormat) { error = "integration record: no " + std::string(kRecordFormat); return false; }
    if (version == nullptr || version->type() != json::Type::Int || version->as_int() != 1) { error = "integration record: a version other than 1"; return false; }
    if (entries == nullptr || entries->type() != json::Type::Array) { error = "integration record: no entries"; return false; }
    std::vector<IntegrationEntry> parsed;
    const auto text_of = [](const json::Value& o, std::string_view key) -> const std::string* {
        const json::Value* m = o.find(key);
        return m != nullptr && m->type() == json::Type::String ? &m->as_string() : nullptr;
    };
    for (const json::Value& e : entries->as_array()) {
        const std::string n = "integration record: entry " + std::to_string(parsed.size());
        const auto refuse = [&](std::string_view why) {
            error = n + " " + std::string(why);
            return false;
        };
        const std::string* group = e.type() == json::Type::Object ? text_of(e, "group") : nullptr;
        const std::string* change = group != nullptr ? text_of(e, "change") : nullptr;
        const std::string* path = change != nullptr ? text_of(e, "path") : nullptr;
        IntegrationEntry entry;
        if (path == nullptr || path->empty() || !parse_change(*change, entry.change) || !parse_group(*group, entry.group)) return refuse("is no known group, change and path");
        entry.path = *path;
        const std::pair<std::string_view, bool*> flags[] = {{"pending", &entry.pending}, {"displaced", &entry.displaced}, {"created", &entry.created}, {"newline", &entry.newline}};
        for (const auto& [key, member] : flags) {
            const json::Value* m = e.find(key);
            if (m == nullptr) continue;
            if (m->type() != json::Type::Bool) return refuse("has a member " + std::string(key) + " that is no boolean");
            *member = m->as_bool();
        }
        const auto need_text = [&](std::string_view key, std::string& into) {
            const std::string* s = text_of(e, key);
            if (s == nullptr || s->empty()) return false;
            into = *s;
            return true;
        };
        const auto need_type = [&](std::string_view key, std::int64_t& into) {
            const json::Value* t = e.find(key);
            if (t == nullptr || t->type() != json::Type::Int || t->as_int() < 0 || t->as_int() > kRegistryTypeMax) return false;
            into = t->as_int();
            return true;
        };
        switch (entry.change) {
            case IntegrationChange::File:
                if (!need_text("sha256", entry.sha256) || entry.sha256.size() != 64 || !is_hex(entry.sha256)) return refuse("is a file without the sha256 of what was written");
                break;
            case IntegrationChange::Link:
                if (!need_text("target", entry.target)) return refuse("is a link without its target");
                break;
            case IntegrationChange::RegistryValue: {
                if (!need_text("name", entry.name)) return refuse("is a registry value without its name");
                if (!need_type("type", entry.type)) return refuse("is a registry value without a registry type");
                const std::string* data = text_of(e, "data");
                if (data == nullptr || !is_hex(*data)) return refuse("is a registry value without the hex of what was written");
                entry.data = *data;
                if (e.find("previous_type") != nullptr) {
                    const std::string* previous = text_of(e, "previous_data");
                    if (!need_type("previous_type", entry.previous_type)) return refuse("has a previous_type outside the registry's types");
                    if (previous == nullptr || !is_hex(*previous)) return refuse("has a previous_type without the hex of the earlier value");
                    entry.previous_data = *previous;
                }
                break;
            }
            case IntegrationChange::RegistryListItem:
                if (!need_text("name", entry.name) || !need_text("item", entry.item)) return refuse("is a list item without its value name and item");
                break;
            case IntegrationChange::Directory:
            case IntegrationChange::Block:
            case IntegrationChange::RegistryKey: break;
        }
        parsed.push_back(std::move(entry));
    }
    out.entries = std::move(parsed);
    return true;
}

bool remove_application_entry(const IntegrationRoots& roots, IntegrationRecord& record, std::string& error) {
    const bool ok = detail::undo_group(roots, IntegrationGroup::Application, {}, record, error);
    detail::xdg_refresh(roots, false);
    return ok;
}

bool remove_uninstall_entry(const IntegrationRoots& roots, IntegrationRecord& record, std::string& error) {
    return detail::undo_group(roots, IntegrationGroup::Uninstall, {}, record, error);
}

bool remove_user_path(const IntegrationRoots& roots, IntegrationRecord& record, std::string& error) {
    return detail::undo_group(roots, IntegrationGroup::Path, {}, record, error);
}

#if defined(JAGE_INTEGRATION_XDG)
bool add_application_entry(const IntegrationRoots& roots, const ApplicationEntry& entry, IntegrationRecord& record, std::string& error) {
    return detail::xdg_add_application_entry(roots, entry, record, error);
}
bool add_user_path(const IntegrationRoots& roots, const UserPath& path, IntegrationRecord& record, std::string& error) {
    return detail::shell_add_user_path(roots, path, detail::ShellStyle::Linux, record, error);
}
#elif defined(JAGE_INTEGRATION_MACOS)
bool add_user_path(const IntegrationRoots& roots, const UserPath& path, IntegrationRecord& record, std::string& error) {
    return detail::shell_add_user_path(roots, path, detail::ShellStyle::MacOS, record, error);
}
#elif defined(JAGE_INTEGRATION_NONE)
bool add_application_entry(const IntegrationRoots&, const ApplicationEntry&, IntegrationRecord&, std::string& error) {
    error = "this system has no per-user application entries";
    return false;
}
bool add_user_path(const IntegrationRoots&, const UserPath&, IntegrationRecord&, std::string& error) {
    error = "this system has no per-user command search path";
    return false;
}
#endif

#if defined(JAGE_INTEGRATION_XDG) || defined(JAGE_INTEGRATION_MACOS) || defined(JAGE_INTEGRATION_NONE)
IntegrationRoots default_integration_roots() { return detail::integration_roots_from(env_lookup, nullptr); }
bool add_uninstall_entry(const IntegrationRoots&, const UninstallEntry&, IntegrationRecord&, std::string&) { return true; }
#endif

}  // namespace jage::platform
