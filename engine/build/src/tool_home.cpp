// The tool home of the platform modules: install, licences, verify, remove, prune (manual 28, "Platform modules").
#include "jage/build/tool_home.hpp"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "modules/host_checks.hpp"
#include "tool_fields.hpp"
#include "jage/assets/http.hpp"
#include "jage/build/archive.hpp"
#include "jage/build/export_package.hpp"
#include "jage/build/run_tool.hpp"
#include "jage/core/json.hpp"
#include "jage/core/sha256.hpp"
#include "jage/core/version.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"

namespace jage::build {

namespace {

using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;
using detail::hex_text;
using detail::text_member;
using Severity = Finding::Severity;

std::string home_or_default(std::string_view home) { return home.empty() ? export_home() : std::string(home); }

// A file of the tool home: its format and version read; Newer leaves it as it is.
enum class HomeFile : std::uint8_t { Missing, Current, Newer, Broken };
HomeFile read_home_file(const std::string& file, std::string_view format, Value& out, std::string& error) {
    std::string text;
    if (!platform::exists(file)) return HomeFile::Missing;
    core::json::ParseError perr;
    if (!platform::read_text(file, text) || !core::json::parse(text, out, perr) || out.type() != Type::Object) { error = file + " is no JSON object"; return HomeFile::Broken; }
    const Value* version = out.find("version");
    if (text_member(out, "format") != format || version == nullptr || version->type() != Type::Int) { error = file + " is no " + std::string(format) + " file"; return HomeFile::Broken; }
    if (version->as_int() > kToolFormatVersion) { error = file + " was written by a newer engine"; return HomeFile::Newer; }
    return HomeFile::Current;
}

// Owner-only from its creation, then renamed over the old file (replace_file would widen it).
bool write_private(const std::string& file, std::string_view text, std::string& error) {
    const std::string temp = platform::temp_sibling(file);
    const std::span<const std::uint8_t> bytes(reinterpret_cast<const std::uint8_t*>(text.data()), text.size());
    if (!platform::create_private(temp, bytes) || !platform::rename(temp, file)) { (void)platform::remove_file(temp); error = "cannot write " + file; return false; }
    return true;
}

struct TreeSize {
    std::uint64_t files = 0, bytes = 0;
};
// Every entry that is not a folder below `root`; a link counts as a file of no bytes, never followed; the part record at the root is left out.
TreeSize tree_size(const std::string& root) {
    TreeSize t;
    std::vector<std::string> stack{root};
    while (!stack.empty()) {
        const std::string dir = std::move(stack.back());
        stack.pop_back();
        std::vector<platform::FileInfo> entries;
        if (!platform::list_directory(dir, entries)) continue;
        for (const platform::FileInfo& e : entries) {
            if (dir == root && e.name == kToolPartFile) continue;
            if (e.directory && !e.link) { stack.push_back(platform::join(dir, e.name)); continue; }
            ++t.files;
            if (!e.link) t.bytes += e.size;
        }
    }
    return t;
}

class ModuleLock {
public:
    bool acquire(const std::string& home, const std::string& what, std::string& error) {
        const std::string locks = platform::join(home, "locks"), file = platform::join(locks, "module.lock");
        bool busy = false;
        if (!platform::create_directories(locks) || !lock_.acquire(file, &busy)) {
            std::string note;
            (void)platform::FileLock::read_note(file, note);
            error = busy ? "another JAGE " + (note.empty() ? std::string("changes the tool home") : note) : "cannot lock " + file;
            return false;
        }
        (void)lock_.write_note(what + " (process " + std::to_string(platform::current_process_id()) + ")");
        return true;
    }
private:
    platform::FileLock lock_;
};

std::string needs_folder(const std::string& tools) { return platform::join(tools, "needs"); }

std::string commit_name() {
    std::string c = core::engine_key();
    return c.empty() ? std::string("unknown") : c;
}

// needs/<commit>.json: every part this engine pins for the table's platform, the other platforms' rows kept.
bool write_needs(const ModuleTable& table, const std::string& tools, std::string& error) {
    const std::string folder = needs_folder(tools), file = platform::join(folder, commit_name() + ".json");
    if (!platform::create_directories(folder)) { error = "cannot create " + folder; return false; }
    Value old;
    Array rows;
    switch (read_home_file(file, kToolNeedsFormat, old, error)) {
    case HomeFile::Newer: return true;
    case HomeFile::Broken: return false;
    case HomeFile::Current:
        if (const Value* parts = old.find("parts"); parts != nullptr && parts->type() == Type::Array)
            for (const Value& r : parts->as_array()) {
                if (r.type() != Type::Object) continue;
                if (text_member(r, "platform") != table.platform) { rows.push_back(r); continue; }
                if (!table.platform.starts_with("package.")) continue;
                const std::string pinned = text_member(r, "folder");
                if (std::ranges::none_of(table.parts, [&](const ToolPart& p) { return p.folder == pinned; })) rows.push_back(r);
            }
        break;
    case HomeFile::Missing: break;
    }
    for (const ToolPart& p : table.parts)
        rows.emplace_back(Object{{"platform", Value(table.platform)}, {"id", Value(p.id)}, {"version", Value(p.version)}, {"folder", Value(p.folder)}});
    const Value doc(Object{{"format", Value(kToolNeedsFormat)}, {"version", Value(kToolFormatVersion)}, {"commit", Value(commit_name())}, {"parts", Value(std::move(rows))}});
    if (!platform::write_text(file, core::json::write(doc))) { error = "cannot write " + file; return false; }
    return true;
}

void append_utf8(std::string& out, std::uint32_t cp) {
    if (cp < 0x80) out += static_cast<char>(cp);
    else if (cp < 0x800) { out += static_cast<char>(0xC0 | (cp >> 6)); out += static_cast<char>(0x80 | (cp & 0x3F)); }
    else if (cp < 0x10000) { out += static_cast<char>(0xE0 | (cp >> 12)); out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F)); out += static_cast<char>(0x80 | (cp & 0x3F)); }
    else { out += static_cast<char>(0xF0 | (cp >> 18)); out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F)); out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F)); out += static_cast<char>(0x80 | (cp & 0x3F)); }
}

bool resolve_entities(std::string_view raw, std::string& out, std::string& error) {
    out.clear();
    for (std::size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] == '<') { error = "the licence text holds markup"; return false; }
        if (raw[i] != '&') { out += raw[i]; continue; }
        const std::size_t end = raw.find(';', i);
        if (end == std::string_view::npos || end - i > 12) { error = "the licence text has an entity without its end"; return false; }
        const std::string_view name = raw.substr(i + 1, end - i - 1);
        if (name == "amp") out += '&';
        else if (name == "lt") out += '<';
        else if (name == "gt") out += '>';
        else if (name == "quot") out += '"';
        else if (name == "apos") out += '\'';
        else if (name.size() > 1 && name[0] == '#') {
            const bool hex = name[1] == 'x' || name[1] == 'X';
            const std::string_view digits = name.substr(hex ? 2 : 1);
            std::uint32_t cp = 0;
            const auto [p, ec] = std::from_chars(digits.data(), digits.data() + digits.size(), cp, hex ? 16 : 10);
            if (digits.empty() || ec != std::errc() || p != digits.data() + digits.size() || cp == 0 || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
                error = "the licence text has the character reference &" + std::string(name) + ";, which names no character";
                return false;
            }
            append_utf8(out, cp);
        } else {
            error = "the licence text has the entity &" + std::string(name) + ";, which XML does not define";
            return false;
        }
        i = end;
    }
    return true;
}

// The value of attribute `name` in a start tag's attribute text.
bool attribute(std::string_view attrs, std::string_view name, std::string& value) {
    std::size_t i = 0;
    while (i < attrs.size()) {
        while (i < attrs.size() && (attrs[i] == ' ' || attrs[i] == '\t' || attrs[i] == '\n' || attrs[i] == '\r')) ++i;
        const std::size_t eq = attrs.find('=', i);
        if (eq == std::string_view::npos) return false;
        std::string_view key = attrs.substr(i, eq - i);
        while (!key.empty() && (key.back() == ' ' || key.back() == '\t')) key.remove_suffix(1);
        std::size_t q = eq + 1;
        while (q < attrs.size() && (attrs[q] == ' ' || attrs[q] == '\t')) ++q;
        if (q >= attrs.size() || (attrs[q] != '"' && attrs[q] != '\'')) return false;
        const std::size_t close = attrs.find(attrs[q], q + 1);
        if (close == std::string_view::npos) return false;
        if (key == name) { value = std::string(attrs.substr(q + 1, close - q - 1)); return true; }
        i = close + 1;
    }
    return false;
}

std::string source_file_name(std::string_view source) {
    const std::size_t slash = source.find_last_of('/');
    return std::string(slash == std::string_view::npos ? source : source.substr(slash + 1));
}

// The way without a download: --archives reads each file by its pinned name.
std::string archives_way(const ModuleTable& table, std::string_view url, std::string_view file) {
    std::string way = "download " + std::string(url) + " with a browser, save it as " + std::string(file) + " in a folder and pass that folder with --archives";
    if (find_platform_module(table.platform) != nullptr) way += " (jage engine module plan " + table.platform + " lists every file)";
    return way;
}

// The licence source's text: <archives>/<its file name>, or downloaded into <home>/downloads and removed after the read.
bool read_licence_source(const ModuleTable& table, const std::string& home, std::string_view archives, std::string& text, std::string& where, std::string& error) {
    const std::string name = source_file_name(table.licence_source);
    std::string file;
    bool downloaded = false;
    if (!archives.empty()) {
        file = platform::join(std::string(archives), name);
        where = file;
    } else {
        const std::string downloads = platform::join(home, "downloads");
        if (!platform::create_private_directories(downloads)) { error = "cannot create " + downloads; return false; }
        file = platform::join(downloads, name);
        assets::http::DownloadOptions o;
        o.max_bytes = kLicenceSourceMaxBytes;
        o.by_hand = archives_way(table, table.licence_source, name);
        assets::http::DownloadResult r;
        (void)platform::remove_file(file);
        if (!assets::http::download(table.licence_source, file, o, r)) { error = "the licence source " + table.licence_source + " does not download: " + r.error; return false; }
        where = table.licence_source;
        downloaded = true;
    }
    std::vector<std::uint8_t> bytes;
    const bool read = platform::read_file_bounded(file, kLicenceSourceMaxBytes, bytes);
    if (downloaded) (void)platform::remove_file(file);
    if (!read) { error = platform::exists(file) || downloaded ? file + " is over " + std::to_string(kLicenceSourceMaxBytes) + " bytes or does not read" : "no " + file + ": the licence source of the " + table.platform + " module, " + table.licence_source; return false; }
    text.assign(bytes.begin(), bytes.end());
    return true;
}

struct LicenceRecord {
    HomeFile state = HomeFile::Missing;
    Value doc;
};
LicenceRecord read_licence_record(const std::string& tools, std::string& error) {
    LicenceRecord r;
    r.state = read_home_file(platform::join(tools, "licences.json"), kToolLicencesFormat, r.doc, error);
    return r;
}
bool recorded(const LicenceRecord& r, std::string_view id, std::string_view sha256) {
    if (r.state != HomeFile::Current) return false;
    const Value* list = r.doc.find("licences");
    if (list == nullptr || list->type() != Type::Array) return false;
    return std::any_of(list->as_array().begin(), list->as_array().end(), [&](const Value& e) { return e.type() == Type::Object && text_member(e, "id") == id && text_member(e, "sha256") == sha256; });
}

std::vector<std::string_view> licences_asked(const ModuleTable& table, const std::vector<const ToolPart*>& parts) {
    std::vector<std::string_view> asked;
    for (const ToolPart* p : parts) {
        const ToolLicence* l = table.licence(p->licence);
        if (l != nullptr && l->accept && std::find(asked.begin(), asked.end(), l->id) == asked.end()) asked.push_back(l->id);
    }
    return asked;
}

// The licences of the parts to install, and every acceptance given for a chosen part, checked against their texts and the record.
bool settle_licences(const ModuleTable& table, const std::string& home, const std::string& tools, const ModuleInstallOptions& o, const std::vector<const ToolPart*>& chosen,
                     const std::vector<const ToolPart*>& to_install, std::string& error) {
    const std::string licence_command = "jage engine module licence " + table.platform + (table.platform.starts_with("package.") ? " --project <dir>" : "");
    const std::vector<std::string_view> offered = licences_asked(table, chosen);
    std::vector<std::string_view> asked = licences_asked(table, to_install);
    for (const auto& given : o.accept) {
        if (std::find(offered.begin(), offered.end(), given.first) == offered.end()) { error = "no part of the " + table.platform + " module this install takes asks for the licence " + given.first; return false; }
        if (std::find(asked.begin(), asked.end(), given.first) == asked.end()) asked.emplace_back(given.first);
    }
    if (asked.empty()) return true;
    std::vector<LicenceText> texts;
    if (!module_licences(table, home, o.archives, texts, error)) return false;
    LicenceRecord record = read_licence_record(tools, error);
    if (record.state == HomeFile::Broken) { error += ": remove it and accept the licences again"; return false; }
    std::vector<const LicenceText*> accepted_now;
    for (const std::string_view id : asked) {
        const auto t = std::find_if(texts.begin(), texts.end(), [&](const LicenceText& x) { return x.id == id; });
        if (t == texts.end()) { error = "the licence source of the " + table.platform + " module holds no text of " + std::string(id); return false; }
        const auto given = std::find_if(o.accept.begin(), o.accept.end(), [&](const auto& a) { return a.first == id; });
        if (given != o.accept.end()) {
            const std::string& prefix = given->second;
            if (prefix.size() < kLicencePrefixDigits || prefix.size() > 64 || !hex_text(prefix)) {
                error = "--accept-licence " + given->first + "=" + prefix + " names no hash: give at least the first " + std::to_string(kLicencePrefixDigits) + " lowercase hex digits of the text's SHA-256";
                return false;
            }
            if (!t->sha256.starts_with(prefix)) {
                error = "--accept-licence " + given->first + "=" + prefix + " is not the text " + t->source + " holds now, whose SHA-256 is " + t->sha256 + ": read it again with " + licence_command;
                return false;
            }
            accepted_now.push_back(&*t);
            continue;
        }
        if (t->accepted) continue;
        error = "the " + table.platform + " module needs the licence " + t->id + " (SHA-256 " + t->sha256 + ") accepted: read it with " + licence_command +
                ", then pass --accept-licence " + t->id + "=<the first " + std::to_string(kLicencePrefixDigits) + " hex digits of that hash>";
        return false;
    }
    // a record of a newer engine stays as it is: the acceptance holds for this install alone
    if (accepted_now.empty() || record.state == HomeFile::Newer) return true;
    Array rows;
    if (record.state == HomeFile::Current)
        if (const Value* list = record.doc.find("licences"); list != nullptr && list->type() == Type::Array)
            for (const Value& e : list->as_array())
                if (e.type() == Type::Object && std::none_of(accepted_now.begin(), accepted_now.end(), [&](const LicenceText* t) { return text_member(e, "id") == t->id; })) rows.push_back(e);
    char when[21];
    platform::format_utc(platform::wall_ns(), when);
    for (const LicenceText* t : accepted_now)
        rows.emplace_back(Object{{"id", Value(t->id)}, {"sha256", Value(t->sha256)}, {"source", Value(t->source)}, {"time", Value(std::string(when))}, {"commit", Value(commit_name())}});
    const Value doc(Object{{"format", Value(kToolLicencesFormat)}, {"version", Value(kToolFormatVersion)}, {"licences", Value(std::move(rows))}});
    return write_private(platform::join(tools, "licences.json"), core::json::write(doc), error);
}

bool hash_file(const std::string& file, std::string_view step, ProgressSink* progress, std::string& sha256, std::string& error) {
    platform::MappedFile m;
    if (!m.open(file)) { error = "cannot read " + file; return false; }
    const std::span<const std::uint8_t> all = m.bytes();
    core::Sha256Stream h;
    constexpr std::size_t kPiece = std::size_t{16} << 20;
    for (std::size_t at = 0; at < all.size(); at += kPiece) {
        const std::size_t n = std::min(kPiece, all.size() - at);
        h.update(all.subspan(at, n));
        m.unload(at, n);
        if (!report_progress(progress, step, at + n, all.size(), error)) return false;
    }
    sha256 = h.finish().hex();
    return true;
}

// The installed part as the host's archive left it: version keys and tool files below `root`.
bool check_unpacked(const ToolPart& part, const ToolArchive& a, const std::string& root, std::string& error) {
    if (!check_version_keys(root, part, error)) return false;
    for (const std::string_view t : a.tools) {
        platform::FileInfo info;
        const std::string file = platform::join(root, std::string(t));
        if (!platform::stat(file, info) || info.directory || info.size == 0) { error = "the " + std::string(part.id) + " archive holds no " + std::string(t); return false; }
    }
    return true;
}

}  // namespace

bool module_table(const PlatformModule& module, ModuleTable& out, std::string& error) {
    out.platform = std::string(module.platform());
    out.licence_source = std::string(module.licence_source());
    out.parts.assign(module.parts().begin(), module.parts().end());
    out.licences.assign(module.licences().begin(), module.licences().end());
    std::string text;
    // the tests' archives, only in a test build
    const std::string pins = test_tool_pins();
    if (pins.empty()) return true;
    if (!platform::read_text(pins, text)) { error = "no " + pins + ", the file JAGE_TOOL_PINS names"; return false; }
    return out.read_pins(text, error);
}

bool read_licence_text(std::string_view manifest, std::string_view id, std::string& text, std::string& error) {
    std::size_t found = 0;
    std::string_view raw;
    for (std::size_t at = 0; at < manifest.size();) {
        const std::size_t lt = manifest.find('<', at);
        if (lt == std::string_view::npos) break;
        if (manifest.substr(lt, 4) == "<!--") {
            const std::size_t end = manifest.find("-->", lt + 4);
            if (end == std::string_view::npos) break;
            at = end + 3;
            continue;
        }
        at = lt + 1;
        std::string_view name = manifest.substr(lt + 1);
        const std::size_t name_end = name.find_first_of(" \t\r\n/>");
        if (name_end == std::string_view::npos) break;
        name = name.substr(0, name_end);
        // "license" with or without a namespace prefix
        if (name != "license" && !name.ends_with(":license")) continue;
        const std::size_t gt = manifest.find('>', lt);
        if (gt == std::string_view::npos) break;
        std::string_view attrs = manifest.substr(lt + 1 + name.size(), gt - lt - 1 - name.size());
        const bool empty_element = !attrs.empty() && attrs.back() == '/';
        if (empty_element) attrs.remove_suffix(1);
        std::string value;
        if (!attribute(attrs, "id", value) || value != id) continue;
        ++found;
        const std::string close = "</" + std::string(name) + ">";
        const std::size_t end = empty_element ? gt + 1 : manifest.find(close, gt + 1);
        if (end == std::string_view::npos) { error = "the licence " + std::string(id) + " has no end tag"; return false; }
        raw = empty_element ? std::string_view() : manifest.substr(gt + 1, end - gt - 1);
        at = end;
    }
    if (found != 1) { error = found == 0 ? "the licence source holds no licence " + std::string(id) : "the licence source holds " + std::to_string(found) + " licences " + std::string(id) + ", not one"; return false; }
    if (raw.size() > kLicenceTextMaxBytes) { error = "the licence " + std::string(id) + " is over " + std::to_string(kLicenceTextMaxBytes) + " bytes"; return false; }
    if (!resolve_entities(raw, text, error)) return false;
    if (text.find_first_not_of(" \t\r\n") == std::string::npos) { error = "the licence " + std::string(id) + " has no text"; return false; }
    return true;
}

bool module_licences(const ModuleTable& table, std::string_view home, std::string_view archives, std::vector<LicenceText>& out, std::string& error) {
    out.clear();
    std::vector<const ToolLicence*> asked;
    for (const ToolPart& p : table.parts)
        if (const ToolLicence* l = table.licence(p.licence); l != nullptr && l->accept && std::find(asked.begin(), asked.end(), l) == asked.end()) asked.push_back(l);
    if (asked.empty()) return true;
    if (table.licence_source.empty()) { error = "the " + table.platform + " module names no licence source"; return false; }
    const std::string h = home_or_default(home);
    std::string manifest, where;
    if (!read_licence_source(table, h, archives, manifest, where, error)) return false;
    std::string record_error;
    const LicenceRecord record = read_licence_record(tool_home(h), record_error);
    for (const ToolLicence* l : asked) {
        LicenceText t;
        t.id = std::string(l->id);
        t.title = std::string(l->title);
        t.terms_url = std::string(l->terms_url);
        t.source = where;
        if (!read_licence_text(manifest, l->id, t.text, error)) { error = where + ": " + error; return false; }
        t.sha256 = core::sha256(t.text).hex();
        t.accepted = recorded(record, t.id, t.sha256);
        out.push_back(std::move(t));
    }
    return true;
}

namespace {

// Stops a long-lived server running from this part folder (adb for platform-tools) and waits for its process to exit.
bool stop_part_server(std::string_view part_id, const std::string& folder) {
    if (part_id != "platform-tools") return false;
    const std::string adb = platform::join(folder, tool_host().starts_with("windows-") ? "adb.exe" : "adb");
    if (!platform::exists(adb) || platform::is_directory(adb)) return false;
    const std::vector<std::uint32_t> pids = platform::processes_for_executable(adb);
    if (pids.empty()) return false;
    ToolRun run;
    std::string ignored;
    ToolOptions opts;
    opts.client = true;
    const std::string args[] = {"kill-server"};
    (void)run_tool(platform::ProgramClass::Toolchain, adb, args, 10, run, ignored, opts);
    const std::int64_t deadline = platform::monotonic_ns() + 5'000'000'000ll;
    std::int64_t pause_ns = 25'000'000ll;
    while (platform::monotonic_ns() < deadline) {
        bool any_alive = false;
        for (const std::uint32_t pid : pids)
            if (platform::process_alive(pid)) { any_alive = true; break; }
        if (!any_alive) break;
        platform::sleep_ns(pause_ns);
        pause_ns = std::min<std::int64_t>(pause_ns * 2, 100'000'000ll);
    }
    return true;
}

bool rename_part_folder(const std::string& from, const std::string& to, bool wait_release, std::string* why) {
    if (platform::rename(from, to, why)) return true;
    if (!wait_release) return false;
    const std::int64_t deadline = platform::monotonic_ns() + 5'000'000'000ll;
    std::int64_t pause_ns = 25'000'000ll;
    while (platform::monotonic_ns() < deadline) {
        platform::sleep_ns(pause_ns);
        if (platform::rename(from, to, why)) return true;
        pause_ns = std::min<std::int64_t>(pause_ns * 2, 100'000'000ll);
    }
    return false;
}

bool remove_part_folder(const std::string& folder, bool wait_release) {
    if (platform::remove_directory(folder)) return true;
    if (!wait_release) return false;
    const std::int64_t deadline = platform::monotonic_ns() + 5'000'000'000ll;
    std::int64_t pause_ns = 25'000'000ll;
    while (platform::monotonic_ns() < deadline) {
        platform::sleep_ns(pause_ns);
        if (platform::remove_directory(folder)) return true;
        pause_ns = std::min<std::int64_t>(pause_ns * 2, 100'000'000ll);
    }
    return false;
}

}  // namespace

bool install_module(const ModuleTable& table, const ModuleInstallOptions& o, std::vector<ModulePartReport>& out, std::string& error) {
    out.clear();
    const std::string home = home_or_default(o.home), tools = tool_home(home), host = tool_host();
    std::vector<const ToolPart*> chosen;
    for (const std::string& id : o.parts) {
        const ToolPart* p = table.part(id);
        if (p == nullptr) {
            std::string names;
            for (const ToolPart& q : table.parts) names += (names.empty() ? "" : ", ") + std::string(q.id);
            error = "the " + table.platform + " module has no part " + id + (names.empty() ? std::string(": it downloads nothing") : "; its parts: " + names);
            return false;
        }
        if (std::find(chosen.begin(), chosen.end(), p) == chosen.end()) chosen.push_back(p);
    }
    if (o.parts.empty())
        for (const ToolPart& p : table.parts)
            if (!table.platform.starts_with("package.") || archive_for_host(p, host) != nullptr) chosen.push_back(&p);
    if (chosen.empty()) { error = "the " + table.platform + " module downloads nothing: its tools come from this machine"; return false; }
    for (const ToolPart* p : chosen)
        if (archive_for_host(*p, host) == nullptr) { error = "no " + std::string(p->id) + " archive of the " + table.platform + " module is pinned for " + host; return false; }
    if (!o.archives.empty() && !platform::is_directory(o.archives)) { error = "no folder " + o.archives; return false; }
    if (!platform::create_private_directories(tools)) { error = "cannot create the tool home " + tools; return false; }
    ModuleLock lock;
    if (!lock.acquire(home, "installs the " + table.platform + " module", error)) return false;
    // what stands in place already: present, or kept when a newer revision or a newer engine's part is there
    std::vector<ModulePartReport> reports;
    std::vector<const ToolPart*> to_install;
    for (const ToolPart* p : chosen) {
        ModulePartReport report{std::string(p->id), std::string(p->title), std::string(p->version), tool_part_folder(tools, *p), {}, 0, 0};
        ToolPartRecord have;
        std::string ignored;
        const ToolPartState have_state = read_tool_part(report.folder, have, ignored);
        if (have_state == ToolPartState::Newer) report.state = "kept";
        if (have_state == ToolPartState::Installed && have.id == p->id) {
            if (have.version == p->version && quick_check_part(tools, *p, ignored)) report.state = "present";
            else if (!table.platform.starts_with("package.") && have.version != p->version && modules::version_at_least(have.version, p->version)) report.state = "kept";
            if (!report.state.empty()) {
                if (report.state == "kept") report.version = have.version;
                report.files = have.files;
                report.bytes = have.bytes;
            }
        }
        if (report.state.empty()) to_install.push_back(p);
        reports.push_back(std::move(report));
    }
    if (!settle_licences(table, home, tools, o, chosen, to_install, error)) return false;
    if (!write_needs(table, tools, error)) return false;
    std::uint64_t needed = 0, free_bytes = 0;
    for (const ToolPart* p : to_install) {
        const ToolArchive& a = *archive_for_host(*p, host);
        needed += a.unpacked + (o.archives.empty() ? a.size : 0);
    }
    if (needed > 0 && platform::free_disk_bytes(tools, free_bytes) && free_bytes < needed) {
        error = "the tool home " + tools + " needs " + std::to_string(needed) + " bytes free for the " + std::to_string(to_install.size()) + " parts to install, its volume has " + std::to_string(free_bytes);
        return false;
    }
    const std::string staging_root = platform::join(tools, ".staging");
    if (platform::exists(staging_root) && !platform::remove_directory(staging_root)) { error = "cannot clear " + staging_root; return false; }
    const std::string downloads = platform::join(home, "downloads");
    for (std::size_t i = 0; i < chosen.size(); ++i) {
        const ToolPart* p = chosen[i];
        ModulePartReport& report = reports[i];
        if (!report.state.empty()) {
            out.push_back(std::move(report));
            continue;
        }
        const ToolArchive& a = *archive_for_host(*p, host);
        std::string file;
        bool downloaded = false;
        if (!o.archives.empty()) {
            file = platform::join(o.archives, std::string(a.file));
            platform::FileInfo info;
            if (!platform::stat(file, info) || info.directory) { error = "no " + file + ": the " + std::string(p->id) + " archive, " + std::string(a.url); return false; }
            if (info.size != a.size) { error = file + " has " + std::to_string(info.size) + " bytes, the pin " + std::to_string(a.size); return false; }
            std::string sha;
            if (!hash_file(file, "check " + std::string(p->id), o.progress, sha, error)) return false;
            if (sha != a.sha256) { error = file + " has the SHA-256 " + sha + ", the pin " + std::string(a.sha256); return false; }
        } else {
            if (!platform::create_private_directories(downloads)) { error = "cannot create " + downloads; return false; }
            file = platform::join(downloads, std::string(a.file));
            std::atomic<bool> cancel{false};
            std::string stopped;
            const std::string step = "download " + std::string(p->id);
            assets::http::DownloadOptions d;
            d.expected_size = a.size;
            d.expected_sha256 = std::string(a.sha256);
            d.by_hand = archives_way(table, a.url, a.file);
            d.cancel = &cancel;
            d.progress = [&](std::uint64_t done, std::uint64_t total) {
                if (!cancel.load() && !report_progress(o.progress, step, done, total, stopped)) cancel.store(true);
            };
            assets::http::DownloadResult r;
            if (!assets::http::download(a.url, file, d, r)) { error = r.cancelled && !stopped.empty() ? stopped : "the " + std::string(p->id) + " archive does not download: " + r.error; return false; }
            downloaded = true;
        }
        // a part of one file (a jar) is placed as it was checked, an archive unpacked
        const bool single = a.format == kSingleFileFormat;
        ArchiveFormat format{};
        if (!single && !parse_archive_format(a.format, format)) { error = "the " + std::string(p->id) + " archive has the format " + std::string(a.format) + ", which JAGE does not unpack"; return false; }
        if (!report_progress(o.progress, "unpack " + std::string(p->id), 0, 0, error)) return false;
        const std::string staging = platform::join(staging_root, std::string(p->id) + "-" + std::to_string(platform::current_process_id()));
        if (!platform::create_directories(staging_root)) { error = "cannot create " + staging_root; return false; }
        std::string why;
        if (single) {
            std::vector<std::uint8_t> bytes;
            if (!platform::create_directories(staging) || !platform::read_file(file, bytes) || !platform::write_file(platform::join(staging, std::string(a.file)), bytes)) {
                (void)platform::remove_directory(staging);
                error = "the " + std::string(p->id) + " file does not copy into " + staging;
                return false;
            }
        } else if (!unpack_archive(file, format, a.strip, staging, UnpackLimits{}, why)) {
            error = "the " + std::string(p->id) + " archive does not unpack: " + why;
            return false;
        }
        const std::string root = a.home_subpath.empty() ? staging : platform::join(staging, std::string(a.home_subpath));
        if (!check_unpacked(*p, a, root, why)) {
            (void)platform::remove_directory(staging);
            error = "the " + std::string(p->id) + " archive is refused: " + why;
            return false;
        }
        const TreeSize size = tree_size(staging);
        const Value record(Object{{"format", Value(kToolPartFormat)}, {"version", Value(kToolFormatVersion)}, {"id", Value(p->id)}, {"part_version", Value(p->version)}, {"host", Value(a.host.empty() ? std::string_view(host) : a.host)},
                                  {"archive", Value(a.file)}, {"archive_sha256", Value(a.sha256)}, {"files", Value(size.files)}, {"bytes", Value(size.bytes)}});
        if (!platform::write_text(platform::join(staging, std::string(kToolPartFile)), core::json::write(record))) { error = "cannot write the record of " + std::string(p->id); return false; }
        const std::string aside = staging + ".old";
        if (!platform::create_directories(platform::parent_path(report.folder))) { error = "cannot create " + std::string(platform::parent_path(report.folder)); return false; }
        const bool stopped = platform::exists(report.folder) && stop_part_server(p->id, report.folder);
        if (platform::exists(report.folder) && !rename_part_folder(report.folder, aside, stopped, &why)) { error = "cannot move " + report.folder + " aside: " + why; return false; }
        if (!platform::rename(staging, report.folder, &why)) {
            if (platform::exists(aside)) (void)platform::rename(aside, report.folder);
            error = "cannot move the " + std::string(p->id) + " part into " + report.folder + ": " + why;
            return false;
        }
        if (platform::exists(aside)) (void)remove_part_folder(aside, stopped);
        if (downloaded) (void)platform::remove_file(file);
        report.state = "installed";
        report.files = size.files;
        report.bytes = size.bytes;
        out.push_back(std::move(report));
        if (!report_progress(o.progress, "installed " + std::string(p->id), 1, 1, error)) return false;
    }
    (void)platform::remove_directory(staging_root);
    return true;
}

namespace {

// The newest record of the same part in a folder beside its pinned one: an older or another engine's version of it.
bool version_beside(const std::string& tools, const ToolPart& part, ToolPartRecord& found) {
    const std::string folder = tool_part_folder(tools, part);
    const std::string parent(platform::parent_path(folder));
    std::vector<platform::FileInfo> entries;
    if (!platform::list_directory(parent, entries)) return false;
    bool any = false;
    for (const platform::FileInfo& e : entries) {
        if (!e.directory || e.link || platform::join(parent, e.name) == folder) continue;
        ToolPartRecord r;
        std::string ignored;
        if (read_tool_part(platform::join(parent, e.name), r, ignored) != ToolPartState::Installed || r.id != part.id) continue;
        if (!any || modules::version_at_least(r.version, found.version)) found = r;
        any = true;
    }
    return any;
}

}  // namespace

std::vector<PartState> part_states(const ModuleTable& table, std::string_view home, bool csharp) {
    std::vector<PartState> out;
    const std::string tools = tool_home(home_or_default(home));
    for (const ToolPart& p : table.parts) {
        PartState s{std::string(p.id), std::string(p.title), std::string(p.version), {}, {}, tool_part_folder(tools, p), std::string(p.licence), 0, !p.on_request && (!p.csharp_only || csharp), p.on_request};
        ToolPartRecord r;
        std::string error;
        if (table.platform.starts_with("package.") && archive_for_host(p, tool_host()) == nullptr) continue;
        switch (read_tool_part(s.folder, r, error)) {
        case ToolPartState::Missing:
            s.state = "missing";
            if (ToolPartRecord beside; version_beside(tools, p, beside)) {
                s.state = "update";
                s.installed_version = beside.version;
                s.bytes = beside.bytes;
            }
            break;
        case ToolPartState::Newer: s.state = "external"; break;
        case ToolPartState::Broken: s.state = "broken"; break;
        case ToolPartState::Installed:
            s.installed_version = r.version;
            s.bytes = r.bytes;
            if (r.id != p.id) s.state = "broken";
            else if (table.platform.starts_with("package.")) s.state = quick_check_part(tools, p, error) ? "installed" : "update";
            else if (r.version == p.version || (p.shared_folder && modules::version_at_least(r.version, p.version))) s.state = !quick_check_part(tools, p, error) ? "broken" : r.version == p.version ? "installed" : "external";
            else s.state = modules::version_at_least(r.version, p.version) ? "external" : "update";
            break;
        }
        out.push_back(std::move(s));
    }
    return out;
}

std::vector<std::string> parts_without_asking(const ModuleTable& table, std::string_view home, bool csharp) {
    std::vector<std::string> ids;
    std::string error;
    const LicenceRecord record = read_licence_record(tool_home(home_or_default(home)), error);
    const Value* rows = record.state == HomeFile::Current ? record.doc.find("licences") : nullptr;
    const auto on_record = [&](std::string_view id) {
        return rows != nullptr && rows->type() == Type::Array &&
               std::any_of(rows->as_array().begin(), rows->as_array().end(), [&](const Value& e) { return e.type() == Type::Object && text_member(e, "id") == id; });
    };
    for (const PartState& s : part_states(table, home, csharp)) {
        if (!s.needed || (s.state != "missing" && s.state != "broken" && s.state != "update")) continue;
        const ToolLicence* l = table.licence(s.licence);
        if (l != nullptr && l->accept && !on_record(l->id)) return {};
        ids.push_back(s.id);
    }
    return ids;
}

bool verify_module(const ModuleTable& table, std::string_view home_in, std::vector<Finding>& findings, std::string& error) {
    findings.clear();
    const std::string home = home_or_default(home_in), tools = tool_home(home);
    ModuleLock lock;
    if (!lock.acquire(home, "verifies the " + table.platform + " module", error)) return false;
    for (const ToolPart& p : table.parts) {
        Finding f;
        f.id = "platform." + table.platform + ".part." + std::string(p.id);
        const std::string target = table.platform + (table.platform.starts_with("package.") ? " --project <dir>" : "");
        const std::string folder = tool_part_folder(tools, p), reinstall = "jage engine module remove " + target + " --part " + std::string(p.id) + ", then jage engine module install " + target + " --part " + std::string(p.id);
        ToolPartRecord r;
        std::string why;
        const ToolPartState state = read_tool_part(folder, r, why);
        if (state == ToolPartState::Missing) {
            f.severity = Severity::Warning;
            f.summary = std::string(p.id) + " " + std::string(p.version) + " is not installed";
            f.detail = folder;
            f.fix = "jage engine module install " + target + " --part " + std::string(p.id);
        } else if (state == ToolPartState::Newer) {
            f.severity = Severity::Ok;
            f.summary = std::string(p.id) + ": a newer engine's part, left as it is";
            f.detail = why;
        } else if (state == ToolPartState::Broken || r.id != p.id) {
            f.severity = Severity::Error;
            f.summary = std::string(p.id) + " does not verify";
            f.detail = state == ToolPartState::Broken ? why : folder + " holds " + r.id;
            f.fix = reinstall;
        } else if (r.version != p.version) {
            const bool newer = modules::version_at_least(r.version, p.version);
            f.severity = newer ? Severity::Ok : Severity::Warning;
            f.summary = std::string(p.id) + " " + r.version + " is installed, this engine pins " + std::string(p.version);
            f.detail = folder;
            if (!newer) f.fix = "jage engine module install " + target + " --part " + std::string(p.id);
        } else if (!quick_check_part(tools, p, why)) {
            f.severity = Severity::Error;
            f.summary = std::string(p.id) + " " + std::string(p.version) + " does not verify";
            f.detail = why;
            f.fix = reinstall;
        } else {
            const TreeSize size = tree_size(folder);
            if (size.files > r.files) {
                f.severity = Severity::Warning;
                f.summary = std::string(p.id) + " " + std::string(p.version) + " verifies with " + std::to_string(size.files - r.files) + " files more than its record";
                f.detail = folder + " holds " + std::to_string(size.files) + " files of " + std::to_string(size.bytes) + " bytes, its record " + std::to_string(r.files) + " of " + std::to_string(r.bytes) +
                           ": files added after the install, which a build does not read";
                f.fix = reinstall;
            } else if (size.files != r.files || size.bytes != r.bytes) {
                f.severity = Severity::Error;
                f.summary = std::string(p.id) + " " + std::string(p.version) + " does not verify";
                f.detail = folder + " holds " + std::to_string(size.files) + " files of " + std::to_string(size.bytes) + " bytes, its record " + std::to_string(r.files) + " of " + std::to_string(r.bytes);
                f.fix = reinstall;
            } else {
                f.severity = Severity::Ok;
                f.summary = std::string(p.id) + " " + std::string(p.version) + " verifies";
                f.detail = folder + ", " + std::to_string(size.files) + " files, " + std::to_string(size.bytes) + " bytes";
            }
        }
        findings.push_back(std::move(f));
    }
    return write_needs(table, tools, error);
}

bool remove_module(const ModuleTable& table, std::string_view home_in, const std::vector<std::string>& parts, std::vector<std::string>& removed, std::string& error) {
    removed.clear();
    const std::string home = home_or_default(home_in), tools = tool_home(home);
    std::vector<const ToolPart*> chosen;
    for (const std::string& id : parts) {
        const ToolPart* p = table.part(id);
        if (p == nullptr) { error = "the " + table.platform + " module has no part " + id; return false; }
        chosen.push_back(p);
    }
    if (parts.empty())
        for (const ToolPart& p : table.parts) chosen.push_back(&p);
    ModuleLock lock;
    if (!lock.acquire(home, "removes the " + table.platform + " module", error)) return false;
    for (const ToolPart* p : chosen) {
        const std::string folder = tool_part_folder(tools, *p);
        if (!platform::exists(folder)) continue;
        const bool stopped = stop_part_server(p->id, folder);
        if (!remove_part_folder(folder, stopped)) { error = "cannot remove " + folder; return false; }
        removed.emplace_back(p->id);
    }
    return true;
}

bool running_engine_needs(std::vector<ToolNeed>& out, std::string& error) {
    out.clear();
    for (const PlatformModuleEntry& e : platform_module_registry.all()) {
        ModuleTable table;
        if (!module_table(*e.module, table, error)) { error = "the " + std::string(e.platform) + " module's pins do not read: " + error; return false; }
        for (const ToolPart& p : table.parts) out.push_back(ToolNeed{table.platform, std::string(p.id), std::string(p.version), std::string(p.folder)});
    }
    return true;
}

bool prune_modules(std::string_view home_in, bool dry_run, std::vector<std::string>& removed, std::uint64_t& bytes, std::string& error) {
    removed.clear();
    bytes = 0;
    const std::string home = home_or_default(home_in), tools = tool_home(home);
    if (!platform::is_directory(tools)) return true;
    ModuleLock lock;
    if (!lock.acquire(home, "prunes the tool home", error)) return false;
    std::vector<InstalledEngine> engines;
    std::vector<std::string> problems;
    if (!list_engines(home, engines, problems, error)) return false;
    if (!problems.empty()) { error = "an installed engine does not read (" + problems.front() + "): prune leaves the tool home as it is"; return false; }
    std::vector<std::string> kept;
    const auto keep_rows = [&](const std::vector<ToolNeed>& rows) {
        for (const ToolNeed& n : rows)
            if (tool_home_relative(n.folder)) kept.push_back(platform::join(tools, n.folder));
    };
    const auto read_rows = [&](const Value& doc) {
        std::vector<ToolNeed> rows;
        if (const Value* parts = doc.find("parts"); parts != nullptr && parts->type() == Type::Array)
            for (const Value& r : parts->as_array()) rows.push_back(ToolNeed{text_member(r, "platform"), text_member(r, "id"), text_member(r, "version"), text_member(r, "folder")});
        return rows;
    };
    // the running engine: its own pins and what its needs file names
    std::vector<ToolNeed> own;
    if (!running_engine_needs(own, error)) return false;
    keep_rows(own);
    const std::string running = commit_name(), needs = needs_folder(tools);
    std::vector<std::string> commits{running};
    for (const InstalledEngine& e : engines) commits.push_back(e.manifest.engine_commit);
    for (const std::string& commit : commits) {
        const std::string file = platform::join(needs, commit + ".json");
        Value doc;
        const HomeFile state = read_home_file(file, kToolNeedsFormat, doc, error);
        if (state == HomeFile::Newer || state == HomeFile::Broken) { error += ": prune leaves the tool home as it is"; return false; }
        if (state == HomeFile::Current) { keep_rows(read_rows(doc)); continue; }
        if (commit == running) continue;
        // an installed engine without a needs file: asked, and its answer written
        const auto e = std::find_if(engines.begin(), engines.end(), [&](const InstalledEngine& x) { return x.manifest.engine_commit == commit; });
        std::vector<ToolNeed> asked;
        std::string why;
        if (!ask_engine_needs(home, *e, nullptr, asked, why)) {
            error = "the needs of engine " + commit + " are not known: it has no " + file + " and " + why + "; remove it with jage engine remove " + commit + ", then prune again";
            return false;
        }
        if (!dry_run && !write_tool_needs(home, commit, asked, error)) return false;
        keep_rows(asked);
    }
    // the needs files of engines no longer installed go; one a newer engine wrote stays as it is
    std::vector<std::string> stale;
    std::vector<platform::FileInfo> entries;
    (void)platform::list_directory(needs, entries);
    for (const platform::FileInfo& e : entries) {
        if (e.directory || !e.name.ends_with(".json")) continue;
        const std::string commit = e.name.substr(0, e.name.size() - 5), file = platform::join(needs, e.name);
        if (std::find(commits.begin(), commits.end(), commit) != commits.end()) continue;
        Value doc;
        std::string ignored;
        if (read_home_file(file, kToolNeedsFormat, doc, ignored) != HomeFile::Newer) stale.push_back(file);
    }
    // every part folder below the tool home, found by its record
    std::vector<std::pair<std::string, int>> stack{{tools, 0}};
    std::vector<std::pair<std::string, std::string>> unused;
    while (!stack.empty()) {
        const auto [dir, depth] = stack.back();
        stack.pop_back();
        std::vector<platform::FileInfo> list;
        if (!platform::list_directory(dir, list)) continue;
        for (const platform::FileInfo& e : list) {
            if (!e.directory || e.link || (depth == 0 && (e.name == "needs" || e.name == ".staging"))) continue;
            const std::string folder = platform::join(dir, e.name);
            ToolPartRecord r;
            std::string why;
            const ToolPartState state = read_tool_part(folder, r, why);
            if (state == ToolPartState::Missing) {
                if (depth < 4) stack.emplace_back(folder, depth + 1);
                continue;
            }
            if (state == ToolPartState::Newer || std::find(kept.begin(), kept.end(), folder) != kept.end()) continue;
            unused.emplace_back(folder, r.id);
        }
    }
    std::sort(unused.begin(), unused.end());
    for (const auto& [folder, part_id] : unused) {
        bytes += tree_size(folder).bytes;
        removed.push_back(folder);
        if (!dry_run) {
            const bool stopped = stop_part_server(part_id, folder);
            if (!remove_part_folder(folder, stopped)) { error = "cannot remove " + folder; return false; }
        }
    }
    if (!dry_run)
        for (const std::string& file : stale) (void)platform::remove_file(file);
    return true;
}

}  // namespace jage::build
