// The signed manifest, the keys of the access classes, the package home and the verification of an installed package (manual 28, "Export packages"):
// what a program reads of an installed package, with no pack, install or feed code beside it.
#include "jage/build/export_package.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <set>
#include <map>
#include <charconv>

#include "json_members.hpp"
#include "package_internal.hpp"
#include "jage/core/json.hpp"
#include "jage/core/semver.hpp"
#include "jage/core/sha256.hpp"
#include "jage/core/version.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/engine_pin.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"

#ifndef JAGE_EXPORT_PUBLIC_KEY
#define JAGE_EXPORT_PUBLIC_KEY ""
#endif
#ifndef JAGE_EXPORT_LICENSED_KEY
#define JAGE_EXPORT_LICENSED_KEY ""
#endif
#ifndef JAGE_PACKAGE_PUBLIC_KEY
#define JAGE_PACKAGE_PUBLIC_KEY ""
#endif
#ifndef JAGE_PACKAGE_LICENSED_KEY
#define JAGE_PACKAGE_LICENSED_KEY ""
#endif
#ifndef JAGE_ENGINE_BUILD_KEY
#define JAGE_ENGINE_BUILD_KEY ""
#endif

namespace jage::build {
namespace {

using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;
using detail::hex64;
using detail::key_path;
using detail::parse;
using detail::plain_name;
using detail::trimmed;
using detail::vendor_class;

constexpr std::string_view kManifestFormat = kArchiveNames.format;
constexpr std::string_view kKeyFormat = "jage-export-key";
constexpr std::string_view kKeysFolder = "keys";
constexpr std::uint64_t kMaxManifestBytes = std::uint64_t{32} << 20;
constexpr std::uint64_t kMaxSignatureBytes = 512;
constexpr std::uint64_t kMaxReadBytes = std::uint64_t{16} << 20;

// a path below the package: runtime/<path> or exporter/<host>/<file> of an export package, engine/<path> of an engine package; no empty, `.` or `..` part, no backslash, a name Windows can hold
bool package_path(std::string_view kind, std::string_view path) {
    if (kind == kKindEditor) return path == "tools.dll";
    const bool engine = kind == kKindEngine;
    const bool runtime = !engine && path.starts_with(std::string(kExportRuntimeFolder) + "/"), plugin = !engine && path.starts_with(std::string(kExportPluginFolder) + "/");
    const bool files = engine && path.starts_with(std::string(kEngineFolder) + "/");
    if ((!runtime && !plugin && !files) || path.find('\\') != std::string_view::npos || path.find('\0') != std::string_view::npos) return false;
    std::size_t start = 0, parts = 0;
    while (start <= path.size()) {
        const std::size_t end = std::min(path.find('/', start), path.size());
        const std::string_view part = path.substr(start, end - start);
        if (part.empty() || part == "." || part == "..") return false;
        start = end + 1;
        ++parts;
    }
    if (std::string folded, error; !platform::fold_relative(path, folded, error, platform::FolderItself::Refused, platform::PathForm::Windows)) return false;
    return !plugin || parts == 3;
}

using core::SemVer;
bool parse_version(std::string_view s, SemVer& out) { return core::parse_semver(s, out); }
int compare_versions(const SemVer& a, const SemVer& b) { return core::compare_semver(a, b); }
bool version_below(std::string_view a, std::string_view b) { return core::semver_below(a, b); }

bool in_range(const std::string& from, const std::string& below) { return engine_version_in_range(core::version_name(), from, below); }

std::string vendor_of(std::string_view access) { return std::string(access.substr(4)); }

bool walk(const std::string& dir, const std::string& rel, bool dot_files, std::vector<std::string>& out, std::string& error) {
    std::vector<platform::FileInfo> entries;
    const std::string here = rel.empty() ? dir : platform::join(dir, rel);
    if (!platform::list_directory(here, entries)) { error = "cannot list " + here; return false; }
    for (const platform::FileInfo& e : entries) {
        if (e.name == ".DS_Store" || (!dot_files && e.name.starts_with("."))) continue;
        const std::string r = rel.empty() ? e.name : rel + "/" + e.name;
        if (e.directory) { if (!walk(dir, r, dot_files, out, error)) return false; }
        else out.push_back(r);
    }
    return true;
}

Value tools_json(const std::vector<HostTool>& tools) {
    Array a;
    for (const HostTool& t : tools) a.emplace_back(Object{{"name", Value(t.name)}, {"version", Value(t.version)}, {"purpose", Value(t.purpose)}});
    return Value(std::move(a));
}

}  // namespace

namespace detail {

// the class's key for a manifest's signature: the engine's, a key file's, or the vendor key kept at an earlier install
bool class_key(std::string_view access, std::string_view key_file, std::string_view home, ExportKey& key, std::string& error, std::string_view kind) {
    if (!valid_access_class(access, error)) return false;
    if (!vendor_class(access)) {
        if (key_file.empty()) return engine_export_key(kind, access, key);
        error = "the package is of class " + std::string(access) + ", which this engine's own key verifies: --key-file carries a vendor class's key";
        return false;
    }
    if (!key_file.empty()) {
        if (!read_export_key_file(key_file, key, error)) return false;
        if (key.access != access) { error = "the key file " + std::string(key_file) + " is the key of " + key.access + ", the package is of " + std::string(access); return false; }
        return true;
    }
    const std::string kept = key_path(home, access);
    if (platform::exists(kept)) return read_export_key_file(kept, key, error);
    error = "the package is of class " + std::string(access) + ", whose key this engine does not hold: install it with --key-file and the key file that came with its entitlement";
    return false;
}

SignatureLine signature_line(std::string_view text) {
    const std::string t = trimmed(text);
    const std::size_t space = t.find(' ');
    if (space == t.npos) return {t, {}};
    const auto tag = t.find(" editor:", space + 1);
    if (tag == t.npos) return {t.substr(0, space), t.substr(space + 1)};
    return {t.substr(0, space), t.substr(space + 1, tag - space - 1), t.substr(tag + 8)};
}

bool editor_signature(const SignatureLine& line, std::span<const std::uint8_t> bytes, ExportKey& key) {
    if (!hex64(line.editor_key) || (line.access != "public" && line.access != "licensed")) return false;
    for (const auto* access : {"public", "licensed"})
        if (line.editor_key == export_development_key(kKindExport, access).public_hex()) return false;
    if (!verify_signature(line.editor_key, bytes, line.hex)) return false;
    key = {line.access, line.editor_key, false};
    return true;
}

// the keys this user holds: the key file's, the engine's two, the vendor keys kept by installs
std::vector<ExportKey> held_keys(std::string_view key_file, std::string_view home, std::string_view kind) {
    std::vector<ExportKey> out;
    ExportKey k;
    std::string ignored;
    if (!key_file.empty() && read_export_key_file(key_file, k, ignored)) out.push_back(k);
    for (const std::string_view c : {std::string_view("public"), std::string_view("licensed")})
        if (engine_export_key(kind, c, k)) out.push_back(k);
    std::vector<platform::FileInfo> kept;
    const std::string folder = platform::join(std::string(home), std::string(kKeysFolder));
    if (platform::is_directory(folder) && platform::list_directory(folder, kept))
        for (const platform::FileInfo& f : kept)
            if (!f.directory && f.name.ends_with(".json") && read_export_key_file(platform::join(folder, f.name), k, ignored)) out.push_back(k);
    return out;
}



bool parse(std::string_view text, Value& v, std::string_view what, std::string& error) {
    core::json::ParseError perr;
    if (core::json::parse(text, v, perr)) return true;
    error = std::string(what) + " is no JSON: " + perr.message;
    return false;
}

bool name_char(char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_'; }
bool plain_name(std::string_view s) { return !s.empty() && s.size() <= 64 && std::all_of(s.begin(), s.end(), name_char); }

std::vector<std::string> identity_modules(const Value& identity) {
    std::vector<std::string> out;
    if (const Value* list = identity.find("modules"); list != nullptr && list->type() == Type::Array)
        for (const Value& m : list->as_array()) out.push_back(string_or_empty(m, "name"));
    std::sort(out.begin(), out.end());
    return out;
}

bool module_names(const Value& v, const std::string& where, std::vector<std::string>& out, std::string& error) {
    out.clear();
    const Value* list = v.find("modules");
    if (list == nullptr) return true;
    if (list->type() != Type::Array) { error = where + " modules are no list"; return false; }
    // the characters cmake/JageModules.cmake gives a module's name
    const auto module_name = [](std::string_view s) { return !s.empty() && s.size() <= 64 && std::all_of(s.begin(), s.end(), [](char c) { return name_char(c) || (c >= 'A' && c <= 'Z') || c == '.'; }); };
    for (const Value& m : list->as_array()) {
        if (m.type() != Type::String || !module_name(m.as_string()) || (!out.empty() && !(out.back() < m.as_string()))) { error = where + " modules are no sorted list of names"; return false; }
        out.push_back(m.as_string());
    }
    return true;
}

bool hex64(std::string_view s) { return s.size() == 64 && std::all_of(s.begin(), s.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); }); }

std::string trimmed(std::string_view s) {
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ')) s.remove_suffix(1);
    return std::string(s);
}

bool vendor_class(std::string_view access) { return access.starts_with("nda:"); }

std::string key_path(std::string_view home, std::string_view access) { return platform::join(platform::join(std::string(home), std::string(kKeysFolder)), vendor_of(access) + ".json"); }

bool verifying_key(std::span<const std::uint8_t> bytes, const std::vector<std::string>& signatures, std::string_view key_file, std::string_view home, std::string_view what, ExportKey& key,
                   std::string& error, std::string_view kind) {
    std::string refused;
    for (const std::string& s : signatures) {
        const SignatureLine line = signature_line(s);
        if (line.access.empty()) continue;
        ExportKey k;
        std::string why;
        if (!class_key(line.access, key_file, home, k, why, kind)) { if (refused.empty()) refused = why; continue; }
        if (verify_signature(k.public_key, bytes, line.hex)) { key = k; return true; }
        refused = std::string(what) + " does not verify with the key of class " + k.access + " (" + k.public_key.substr(0, 16) + "...): it was changed after signing or signed with another key";
    }
    for (const std::string& s : signatures) {
        const SignatureLine line = signature_line(s);
        if (!line.access.empty()) continue;
        if (kind == kKindPackage) {
            if (refused.empty()) refused = std::string(what) + " carries a signature without the class whose key made it, which every project package's signature names";
            continue;
        }
        for (const ExportKey& k : held_keys(key_file, home, kind))
            if (verify_signature(k.public_key, bytes, line.hex)) { key = k; return true; }
        if (refused.empty())
            refused = std::string(what) + " verifies with no key this user holds (the engine's public and licensed keys, the key file given, the vendor keys kept): it was changed after signing, or it is of a vendor class whose key file was not given";
    }
    error = refused.empty() ? std::string(what) + " carries no signature" : refused;
    return false;
}

std::string commit_folder(std::string_view home) { return platform::join(std::string(home), engine_commit_name()); }

// a text file read whole only when it is no larger than `max`
bool read_text_bounded(const std::string& path, std::uint64_t max, std::string& text) {
    std::vector<std::uint8_t> bytes;
    if (!platform::read_file_bounded(path, max, bytes)) return false;
    text.assign(bytes.begin(), bytes.end());
    return true;
}

bool read_json_file(const std::string& path, Value& v, std::string& error) {
    std::string text;
    if (!read_text_bounded(path, kMaxReadBytes, text)) { error = platform::exists(path) ? path + " is larger than such a file can be" : "cannot read " + path; return false; }
    return parse(text, v, path, error);
}

bool plain_package_name(std::string_view s) { return plain_name(s); }

bool private_home(std::string_view home, std::string& error) {
    const std::string h = package_home(home);
    if (platform::create_private_directories(h)) return true;
    error = platform::refused_by_confinement() ? not_allowed(h) : "cannot make " + h + " a folder of this user's own";
    return false;
}

std::string hash_hex(std::span<const std::uint8_t> bytes) { return core::sha256(bytes).hex(); }

std::string package_home(std::string_view home) { return home.empty() ? export_home() : platform::normalize(home); }

std::string summary(const std::vector<std::string>& mismatches) {
    std::string s = mismatches.front();
    if (mismatches.size() > 1) s += " (and " + std::to_string(mismatches.size() - 1) + " more)";
    return s;
}

bool walk_files(const std::string& dir, bool dot_files, std::vector<std::string>& out, std::string& error) {
    out.clear();
    return walk(dir, {}, dot_files, out, error);
}

bool verify_manifest_signature(std::string_view kind, std::string_view text, std::string_view signature, std::string_view key_file, std::string_view home, ExportKey& key, std::string& error) {
    if (text.size() > kMaxManifestBytes || signature.size() > kMaxSignatureBytes) { error = "the package's manifest or its signature is larger than any package's: refused unread"; return false; }
    const std::span<const std::uint8_t> bytes(reinterpret_cast<const std::uint8_t*>(text.data()), text.size());
    return verifying_key(bytes, {std::string(signature)}, key_file, home, "the package's manifest", key, error, kind);
}

bool verify_index_signature(std::string_view kind, std::string_view text, std::span<const std::string> signatures, std::span<const std::string> key_files, std::string_view home,
                            std::string_view what, ExportKey& key, std::string& error) {
    if (text.size() > kMaxReadBytes) { error = std::string(what) + " is larger than an index can be: refused unread"; return false; }
    const std::span<const std::uint8_t> bytes(reinterpret_cast<const std::uint8_t*>(text.data()), text.size());
    const std::vector<std::string> sigs(signatures.begin(), signatures.end());
    if (verifying_key(bytes, sigs, {}, home, what, key, error, kind)) return true;
    // a vendor class's index verifies with its key file
    for (const std::string& file : key_files) {
        std::string why;
        if (verifying_key(bytes, sigs, file, home, what, key, why, kind)) return true;
    }
    return false;
}

bool archive_file_name(std::string_view name) {
    const bool chars = std::all_of(name.begin(), name.end(), [](char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '+' || c == '-' || c == '_'; });
    return chars && name.size() <= 200 && name.size() > kArchiveNames.export_ending.size() && export_archive_name(name) && !name.starts_with(".") && name.find("..") == std::string_view::npos;
}

std::string signing_of(const ExportKey& key) { return vendor_class(key.access) ? "vendor" : key.development ? "development" : "release"; }

bool read_signed_manifest(std::string_view text, std::string_view signature, std::string_view key_file, std::string_view home, ExportManifest& m, std::string& signing, std::string& error, bool editor) {
    // the signature first: no byte of the manifest is parsed before it verifies
    ExportKey key;
    const bool author = editor && text.size() <= kMaxManifestBytes && signature.size() <= kMaxSignatureBytes &&
        editor_signature(signature_line(signature), {reinterpret_cast<const std::uint8_t*>(text.data()), text.size()}, key);
    if (!author && !verify_manifest_signature(kKindExport, text, signature, key_file, home, key, error)) return false;
    if (!read_export_manifest(text, m, error)) return false;
    if (m.access != key.access) {
        error = "the package's manifest of class " + m.access + " does not verify with the key of class " + m.access + ": it is signed with the key of class " + key.access;
        return false;
    }
    if (m.kind == kKindEditor && key.development &&
        (!std::string_view(JAGE_EXPORT_PUBLIC_KEY).empty() || !std::string_view(JAGE_EXPORT_LICENSED_KEY).empty())) {
        error = "This engine requires an editor package signed with a release or author key.";
        return false;
    }
    if (author) {
        if (m.kind != kKindEditor || m.editor_author.empty()) { error = "expected a named editor package author"; return false; }
        m.editor_key = key.public_key;
    }
    signing = author ? "author" : signing_of(key);
    return true;
}

bool read_own_manifest(std::string_view build_key, std::string_view commit, std::string_view text, std::string_view signature, ExportManifest& m, std::string& signing) {
    m = ExportManifest{};
    if (build_key.empty() || text.size() > kMaxManifestBytes || signature.size() > kMaxSignatureBytes) return false;
    const SignatureLine line = signature_line(signature);
    if (line.access != "public" || !verify_signature(build_key, std::span(reinterpret_cast<const std::uint8_t*>(text.data()), text.size()), line.hex)) return false;
    std::string ignored;
    if (!read_export_manifest(text, m, ignored) || m.kind != kKindEngine || m.access != "public" || m.engine_commit != commit) { m = ExportManifest{}; return false; }
    signing = "build";
    return true;
}

bool check_folder_files(const ExportManifest& m, const std::string& folder, std::string_view prefix, bool dot_files, std::vector<std::string>& installed_components,
                        std::vector<std::string>& mismatches, std::string& error) {
    std::vector<std::string> rels;
    if (!walk_files(folder, dot_files, rels, error)) return false;
    std::vector<std::string> present;
    for (const std::string& r : rels)
        if (!kArchiveNames.meta(r)) present.push_back(std::string(prefix) + r);
    std::sort(present.begin(), present.end());
    installed_components.clear();
    for (const std::string& c : m.components) {
        const bool any = c == kKindEngine || std::any_of(m.files.begin(), m.files.end(), [&](const ExportFile& f) { return f.component == c && std::binary_search(present.begin(), present.end(), f.path); });
        if (any) installed_components.push_back(c);
    }
    check_files(m, present, installed_components, [&](const std::string& path, std::uint64_t size, std::vector<std::uint8_t>& bytes) {
        return platform::read_file_bounded(platform::join(folder, path.substr(prefix.size())), size, bytes);
    }, mismatches);
    return true;
}

namespace {

constexpr std::string_view kVerifiedFormat = "jage-engine-verified";
constexpr std::uint64_t kMaxVerifiedBytes = std::uint64_t{64} << 20;

struct VerifiedRow {
    platform::FileIdentity id;
    std::string sha256;
};

std::string decimal(std::uint64_t v) { return std::to_string(v); }
bool undecimal(const Value* v, std::uint64_t& out) {
    if (v == nullptr || v->type() != core::json::Type::String) return false;
    const std::string& s = v->as_string();
    const auto r = std::from_chars(s.data(), s.data() + s.size(), out);
    return r.ec == std::errc() && r.ptr == s.data() + s.size();
}

// the rows of the cache for `folder`; none when it is missing, not the user's alone, of another folder or does not read
std::map<std::string, VerifiedRow> read_verified(const std::string& cache, const std::string& folder) {
    const platform::EngineRootAccess own_folder(platform::EngineRoot::Verified, platform::parent_path(cache), platform::EngineFolderOnly{});
    std::map<std::string, VerifiedRow> rows;
    std::vector<std::uint8_t> bytes;
    if (cache.empty() || !platform::is_owner_only(std::string(platform::parent_path(cache))) || !platform::read_owner_only_bounded(cache, kMaxVerifiedBytes, bytes)) return rows;
    Value v;
    core::json::ParseError perr;
    if (!core::json::parse(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()), v, perr) || v.type() != core::json::Type::Object) return rows;
    const Value* format = v.find("format");
    const Value* in = v.find("folder");
    const Value* files = v.find("files");
    if (format == nullptr || format->type() != core::json::Type::String || format->as_string() != kVerifiedFormat || in == nullptr || in->type() != core::json::Type::String ||
        in->as_string() != folder || files == nullptr || files->type() != core::json::Type::Object)
        return rows;
    for (const auto& [path, row] : files->as_object()) {
        VerifiedRow r;
        std::uint64_t modified = 0;
        const Value* hash = row.type() == core::json::Type::Object ? row.find("sha256") : nullptr;
        std::uint64_t changed = 0;
        if (hash == nullptr || hash->type() != core::json::Type::String || !undecimal(row.find("size"), r.id.size) || !undecimal(row.find("modified_ns"), modified) ||
            !undecimal(row.find("changed_ns"), changed) || !undecimal(row.find("volume"), r.id.volume) || !undecimal(row.find("file"), r.id.file))
            continue;
        r.id.modified_ns = static_cast<std::int64_t>(modified);
        r.id.changed_ns = static_cast<std::int64_t>(changed);
        r.sha256 = hash->as_string();
        rows.emplace(path, std::move(r));
    }
    return rows;
}

// the rows written whole beside the cache, then renamed over it, in a folder of the user's alone; a cache that cannot be written is only lost time
bool write_verified(const std::string& cache, const std::string& folder, const std::map<std::string, VerifiedRow>& rows) {
    const platform::EngineRootAccess own_folder(platform::EngineRoot::Verified, platform::parent_path(cache), platform::EngineFolderOnly{});
    if (cache.empty() || !platform::create_private_directories(std::string(platform::parent_path(cache)))) return false;
    Object files;
    for (const auto& [path, r] : rows)
        files.emplace_back(path, Value(Object{{"size", Value(decimal(r.id.size))}, {"modified_ns", Value(decimal(static_cast<std::uint64_t>(r.id.modified_ns)))},
                                              {"changed_ns", Value(decimal(static_cast<std::uint64_t>(r.id.changed_ns)))},
                                              {"volume", Value(decimal(r.id.volume))}, {"file", Value(decimal(r.id.file))}, {"sha256", Value(r.sha256)}}));
    const std::string text = core::json::write(Value(Object{{"format", Value(std::string(kVerifiedFormat))}, {"version", Value(std::int64_t{2})}, {"folder", Value(folder)},
                                                            {"files", Value(std::move(files))}}));
    const std::string temp = platform::temp_sibling(cache);
    if (!platform::create_private(temp, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(text.data()), text.size()))) return false;
    // rename keeps the private file's owner-only mode, which replace_file would widen
    if (platform::rename(temp, cache)) return true;
    (void)platform::remove_file(temp);
    return false;
}

bool same_identity(const platform::FileIdentity& a, const platform::FileIdentity& b) noexcept { return a == b; }

std::atomic<VerifyReadHook> g_read_hook{nullptr};

}  // namespace

void set_verify_read_hook(VerifyReadHook hook) { g_read_hook.store(hook); }

std::string verified_cache_file(std::string_view commit) {
    if (!plain_name(commit)) return {};
    return platform::join(platform::join(platform::engine_cache_directory(), "engine-verified"), std::string(commit) + ".json");
}

bool check_folder_cached(const ExportManifest& m, const std::string& folder, std::string_view prefix, bool dot_files, const std::string& cache, bool trust_cache,
                         std::vector<std::string>& installed_components, std::vector<std::string>& mismatches, VerifyCount& count, std::string& error) {
    count = VerifyCount{};
    std::vector<std::string> rels;
    if (!walk_files(folder, dot_files, rels, error)) return false;
    std::vector<std::string> present;
    for (const std::string& r : rels)
        if (!kArchiveNames.meta(r)) present.push_back(std::string(prefix) + r);
    std::sort(present.begin(), present.end());
    check_present_cached(m, folder, prefix, present, cache, trust_cache, installed_components, mismatches, count);
    return true;
}

void check_present_cached(const ExportManifest& m, const std::string& folder, std::string_view prefix, const std::vector<std::string>& present, const std::string& cache,
                          bool trust_cache, std::vector<std::string>& installed_components, std::vector<std::string>& mismatches, VerifyCount& count) {
    count = VerifyCount{};
    installed_components.clear();
    for (const std::string& c : m.components) {
        const bool any = c == kKindEngine || std::any_of(m.files.begin(), m.files.end(), [&](const ExportFile& f) { return f.component == c && std::binary_search(present.begin(), present.end(), f.path); });
        if (any) installed_components.push_back(c);
    }
    const std::map<std::string, VerifiedRow> cached = trust_cache ? read_verified(cache, folder) : std::map<std::string, VerifiedRow>{};
    std::map<std::string, VerifiedRow> rows;
    std::set<std::string> listed;
    for (const ExportFile& f : m.files) {
        listed.insert(f.path);
        if (!f.component.empty() && std::find(installed_components.begin(), installed_components.end(), f.component) == installed_components.end()) continue;
        ++count.files;
        const std::string path = platform::join(folder, f.path.substr(prefix.size()));
        platform::FileIdentity before;
        if (!std::binary_search(present.begin(), present.end(), f.path) || !platform::file_identity(path, before)) { mismatches.push_back(f.path + " is missing"); continue; }
        // a row is trusted only when it names the manifest's hash and the file is what it was when that hash was read
        const auto row = cached.find(f.path);
        if (row != cached.end() && row->second.sha256 == f.sha256 && before.size == f.size && same_identity(row->second.id, before)) {
            rows.emplace(f.path, row->second);
            ++count.skipped;
            continue;
        }
        ++count.hashed;
        std::vector<std::uint8_t> bytes;
        platform::FileIdentity read;
        const VerifyReadHook hook = g_read_hook.load();
        if (hook != nullptr) hook(path, false);
        const bool got = platform::read_file_identity(path, f.size, bytes, read);
        if (hook != nullptr) hook(path, true);
        if (!got || bytes.size() != f.size || hash_hex(bytes) != f.sha256) { mismatches.push_back(f.path + " does not match the manifest"); continue; }
        // the row is the identity of the handle that was hashed, and only while the name still holds that file
        platform::FileIdentity after;
        if (platform::file_identity(path, after) && after == read) rows.emplace(f.path, VerifiedRow{read, f.sha256});
    }
    for (const std::string& p : present)
        if (listed.count(p) == 0) mismatches.push_back(p + " is not in the manifest");
    if (count.hashed > 0 || rows.size() != cached.size()) (void)write_verified(cache, folder, rows);
}

bool record_verified(const ExportManifest& m, const std::string& folder, std::string_view prefix, const std::vector<std::string>& components, const std::string& cache, bool keep) {
    std::map<std::string, VerifiedRow> rows;
    if (keep) rows = read_verified(cache, folder);
    for (const ExportFile& f : m.files) {
        if (!f.component.empty() && std::find(components.begin(), components.end(), f.component) == components.end()) continue;
        platform::FileIdentity id;
        if (platform::file_identity(platform::join(folder, f.path.substr(prefix.size())), id) && id.size == f.size) rows.insert_or_assign(f.path, VerifiedRow{id, f.sha256});
    }
    return write_verified(cache, folder, rows);
}

}  // namespace detail

bool valid_access_class(std::string_view access, std::string& error) {
    if (access == "public" || access == "licensed") return true;
    if (vendor_class(access) && plain_name(access.substr(4)) && access.find('_') == std::string_view::npos) return true;
    error = "the access class " + std::string(access) + " is unknown: a package is public, licensed or nda:<vendor> (lower-case letters, digits and hyphens)";
    return false;
}

SigningKey export_development_key(std::string_view kind, std::string_view access) {
    SigningKey k;
    const std::string what = kind == kKindPackage ? "project package" : "export package";
    k.seed = core::sha256("JAGE development " + what + " key of the " + std::string(access) + " class; published in the engine source").bytes;
    return k;
}

bool engine_export_key(std::string_view kind, std::string_view access, ExportKey& out) {
    if (access != "public" && access != "licensed") return false;
    const bool package = kind == kKindPackage;
    const std::string_view configured = access == "public" ? std::string_view(package ? JAGE_PACKAGE_PUBLIC_KEY : JAGE_EXPORT_PUBLIC_KEY)
                                                           : std::string_view(package ? JAGE_PACKAGE_LICENSED_KEY : JAGE_EXPORT_LICENSED_KEY);
    out.access = std::string(access);
    out.development = configured.size() != 64;
    out.public_key = out.development ? export_development_key(kind, access).public_hex() : std::string(configured);
    return true;
}

std::string_view engine_build_key() noexcept { return JAGE_ENGINE_BUILD_KEY; }

bool export_key_held(std::string_view home, std::string_view access) {
    std::string error;
    if (!valid_access_class(access, error)) return false;
    return !vendor_class(access) || platform::exists(key_path(detail::package_home(home), access));
}

std::string write_export_key_file(const ExportKey& key) {
    return core::json::write(Value(Object{{"format", Value(kKeyFormat)}, {"class", Value(key.access)}, {"public_key", Value(key.public_key)}}));
}

bool read_export_key_file(std::string_view path, ExportKey& out, std::string& error) {
    Value v;
    if (!detail::read_json_file(std::string(path), v, error)) return false;
    std::string format;
    const std::string where = "the key file " + std::string(path);
    if (!detail::object_at(v, where, error) || !detail::string_member(v, "format", where, format, error) || !detail::string_member(v, "class", where, out.access, error) ||
        !detail::string_member(v, "public_key", where, out.public_key, error))
        return false;
    if (format != kKeyFormat) { error = where + " is no " + std::string(kKeyFormat); return false; }
    if (!vendor_class(out.access) || !valid_access_class(out.access, error)) { error = where + " names " + out.access + ": a key file carries a vendor class's key, nda:<vendor>"; return false; }
    if (!hex64(out.public_key)) { error = where + " has no public key of 64 lower-case hex digits"; return false; }
    out.development = false;
    return true;
}

std::string export_home() {
    std::string home = platform::engines_home();
    // signed engine packages and tools; the user's feeds and devices are open to their readers alone
    if (platform::confined()) platform::admit_engine_reads(home, {"feeds.json", "devices.json"});
    return home;
}

std::string engine_version_name() { return std::string(core::version_name()); }

bool engine_version_in_range(std::string_view version, std::string_view from, std::string_view below) {
    SemVer e, f, b;
    return parse_version(version, e) && parse_version(from, f) && parse_version(below, b) && compare_versions(f, e) <= 0 && compare_versions(e, b) < 0;
}

int compare_engine_versions(std::string_view a, std::string_view b, bool& valid) {
    const auto plain = [](std::string_view s) { return s.substr(0, s.find('+')); };
    SemVer x, y;
    valid = parse_version(plain(a), x) && parse_version(plain(b), y);
    return valid ? compare_versions(x, y) : 0;
}

std::string engine_commit_name() { return core::engine_key(); }
std::string engine_full_name() { return engine_version_name() + "+" + engine_commit_name(); }

bool package_admits_engine(const ExportManifest& m, std::string& error) {
    const std::string own = engine_commit_name();
    const std::string what = m.kind == kKindEngine ? "the engine package of " + m.system : "the export package of " + m.platform;
    if (m.compatible_from.empty()) {
        if (m.engine_commit == own && !engine_commit_unknown(own)) return true;
        error = engine_commit_unknown(own) ? what + " is bound to engine commit " + m.engine_commit + ", and this engine was built outside a checkout: it takes only a package that states a range"
                                 : what + " is bound to engine commit " + m.engine_commit + ", this engine is " + engine_full_name() + ": install the package of commit " + own;
        return false;
    }
    if (engine_modules_part(m.engine_commit) != engine_modules_part(own)) {
        error = what + " was packed from engine " + m.engine_commit + ", this engine is " + own + ": a range holds for engines with the same engine modules only";
        return false;
    }
    if (in_range(m.compatible_from, m.compatible_below)) return true;
    SemVer from, below;
    if (!parse_version(m.compatible_from, from) || !parse_version(m.compatible_below, below)) { error = "the package's compatible range is no pair of versions"; return false; }
    error = what + " is for engine " + m.compatible_from + " up to below " + m.compatible_below + ", this engine is " + engine_full_name() + ": install the package of engine " +
            engine_version_name();
    return false;
}

std::string write_export_manifest(const ExportManifest& m) {
    Array hosts, files, components;
    for (const std::string& h : m.hosts) hosts.emplace_back(h);
    for (const std::string& c : m.components) components.emplace_back(c);
    for (const ExportFile& f : m.files) {
        Object o{{"path", Value(f.path)}, {"size", Value(f.size)}, {"sha256", Value(f.sha256)}};
        if (!f.component.empty()) o.emplace_back("component", Value(f.component));
        if (f.executable) o.emplace_back("executable", Value(true));
        files.emplace_back(std::move(o));
    }
    Object engine{{"version", Value(m.engine_version)}, {"commit", Value(m.engine_commit)}};
    if (!m.compatible_from.empty()) engine.emplace_back("compatible", Value(Object{{"from", Value(m.compatible_from)}, {"below", Value(m.compatible_below)}}));
    Object o{{"format", Value(kArchiveNames.format)}, {"version", Value(kExportFormat)}, {"kind", Value(m.kind)}, {"platform", Value(m.platform)}, {"display_name", Value(m.display_name)},
             {"family", Value(m.family)}, {"graphics", Value(m.graphics)}, {"engine", Value(std::move(engine))}, {"hosts", Value(std::move(hosts))}, {"class", Value(m.access)}, {"tools", tools_json(m.tools)}};
    if (!m.modules.empty()) {
        Array modules;
        for (const std::string& name : m.modules) modules.emplace_back(name);
        o.emplace_back("modules", Value(std::move(modules)));
    }
    if (m.kind == kKindEditor) o.emplace_back("editor_version", Value(m.editor_version));
    if (!m.editor_author.empty()) o.emplace_back("editor_author", Value(m.editor_author));
    if (m.kind == kKindEngine) {
        o.emplace_back("system", Value(m.system));
        o.emplace_back("components", Value(std::move(components)));
        if (!m.parts.empty()) {
            Array parts;
            for (const EngineArchivePart& p : m.parts) parts.emplace_back(Object{{"name", Value(p.name)}, {"file", Value(p.file)}, {"size", Value(p.size)}, {"sha256", Value(p.sha256)}});
            o.emplace_back("parts", Value(std::move(parts)));
        }
        if (!m.derivations.empty()) {
            Object derivs;
            for (const auto& [k, dv] : m.derivations) derivs.emplace_back(k, Value(dv));
            o.emplace_back("derivations", Value(std::move(derivs)));
        }
    }
    if (!m.plugins.empty()) {
        Object modules;
        for (const auto& [host, path] : m.plugins) modules.emplace_back(host, Value(path));
        o.emplace_back("exporter", Value(Object{{"interface", Value(static_cast<std::uint64_t>(m.plugin_interface))}, {"modules", Value(std::move(modules))}}));
    }
    o.emplace_back("files", Value(std::move(files)));
    return core::json::write(Value(std::move(o)));
}

bool read_export_manifest(std::string_view text, ExportManifest& m, std::string& error) {
    m = ExportManifest{};
    Value v;
    const std::string where("the package's manifest");
    if (!parse(text, v, where, error) || !detail::object_at(v, where, error)) return false;
    std::string format;
    std::int64_t version = 0;
    if (!detail::string_member(v, "format", where, format, error) || !detail::int_member(v, "version", where, version, error)) return false;
    if (format != kManifestFormat) { error = where + " is no " + std::string(kManifestFormat); return false; }
    if (!detail::string_member(v, "kind", where, m.kind, error)) return false;
    if (version == kPackageFormat && m.kind == kKindPackage) { error = where + " is a project package (format version 2): jage package reads it, jage export and jage engine do not"; return false; }
    if (version != kExportFormat) { error = where + " is format version " + std::to_string(version) + ", this engine reads version " + std::to_string(kExportFormat); return false; }
    if (m.kind != kKindExport && m.kind != kKindEngine && m.kind != kKindEditor) { error = where + " is of the kind " + m.kind + ", expected editor, export or engine"; return false; }
    if (m.kind == kKindEditor && !detail::string_member(v, "editor_version", where, m.editor_version, error)) return false;
    if (m.kind == kKindEditor) m.editor_author = detail::string_or_empty(v, "editor_author");
    const bool engine_kind = m.kind == kKindEngine;
    const Value* engine = v.find("engine");
    if (!detail::string_member(v, "platform", where, m.platform, error) || !detail::string_member(v, "display_name", where, m.display_name, error) ||
        !detail::string_member(v, "family", where, m.family, error) || !detail::string_member(v, "graphics", where, m.graphics, error) ||
        !detail::string_member(v, "class", where, m.access, error))
        return false;
    if (engine == nullptr || !detail::string_member(*engine, "version", where + " engine", m.engine_version, error) || !detail::string_member(*engine, "commit", where + " engine", m.engine_commit, error)) {
        if (error.empty()) error = where + " has no object member 'engine'";
        return false;
    }
    if (const Value* compatible = engine->find("compatible")) {
        if (!detail::string_member(*compatible, "from", where + " engine compatible", m.compatible_from, error) ||
            !detail::string_member(*compatible, "below", where + " engine compatible", m.compatible_below, error))
            return false;
        if (engine_kind || !version_below(m.compatible_from, m.compatible_below)) {
            error = where + (engine_kind ? " states a range for an engine package, which is its own commit" : " states no range of two versions with the first below the second");
            return false;
        }
    }
    if (!plain_name(m.platform) || (!engine_kind && m.platform == kEngineFolder) || (m.kind == kKindExport && m.platform == "extensions")) { error = where + " names the platform " + m.platform + ", which is no plain name of a platform"; return false; }
    if (!plain_name(m.engine_commit)) { error = where + " names the engine commit " + m.engine_commit + ", which is no plain name"; return false; }
    if (!valid_access_class(m.access, error) || !detail::module_names(v, where, m.modules, error)) return false;
    const Value* list = nullptr;
    if (!detail::array_member(v, "hosts", where, list, error)) return false;
    for (const Value& h : list->as_array()) {
        if (h.type() != Type::String || !plain_name(h.as_string())) { error = where + " hosts holds no plain platform name"; return false; }
        m.hosts.push_back(h.as_string());
    }
    if (!detail::array_member(v, "tools", where, list, error)) return false;
    for (std::size_t i = 0; i < list->as_array().size(); ++i) {
        const Value& t = list->as_array()[i];
        const std::string at = where + " tools " + std::to_string(i);
        HostTool tool;
        if (!detail::object_at(t, at, error) || !detail::string_member(t, "name", at, tool.name, error) || !detail::string_member(t, "version", at, tool.version, error) ||
            !detail::string_member(t, "purpose", at, tool.purpose, error))
            return false;
        m.tools.push_back(std::move(tool));
    }
    if (engine_kind) {
        if (!detail::string_member(v, "system", where, m.system, error) || !detail::array_member(v, "components", where, list, error)) return false;
        if (!m.system.starts_with(m.platform + "-") || !plain_name(m.system)) { error = where + " names the system " + m.system + ", which is no build of " + m.platform; return false; }
        for (const Value& c : list->as_array()) {
            if (c.type() != Type::String || !plain_name(c.as_string()) || (!m.components.empty() && !(m.components.back() < c.as_string()))) { error = where + " components are no sorted list of names"; return false; }
            m.components.push_back(c.as_string());
        }
        if (std::find(m.components.begin(), m.components.end(), std::string(kKindEngine)) == m.components.end()) { error = where + " components do not name engine"; return false; }
        if (const Value* parts = v.find("parts")) {
            if (parts->type() != Type::Array) { error = where + " parts are no list"; return false; }
            for (std::size_t i = 0; i < parts->as_array().size(); ++i) {
                const Value& p = parts->as_array()[i];
                const std::string at = where + " parts " + std::to_string(i);
                EngineArchivePart part;
                if (!detail::object_at(p, at, error) || !detail::string_member(p, "name", at, part.name, error) || !detail::string_member(p, "file", at, part.file, error) ||
                    !detail::size_member(p, "size", at, part.size, error) || !detail::string_member(p, "sha256", at, part.sha256, error))
                    return false;
                if (!plain_name(part.name) || (!m.parts.empty() && !(m.parts.back().name < part.name)) || !hex64(part.sha256) || !detail::archive_file_name(part.file)) {
                    error = at + " is no archive of a part: a plain name in order, a file name of a feed and a SHA-256";
                    return false;
                }
                m.parts.push_back(std::move(part));
            }
        }
        if (const Value* derivs = v.find("derivations")) {
            if (!detail::object_at(*derivs, where + " derivations", error)) return false;
            for (const auto& [k, dv] : derivs->as_object()) {
                if (!dv.is_number() || dv.as_int() < 0) { error = where + " derivations." + k + " must be a non-negative integer"; return false; }
                m.derivations[k] = dv.as_int();
            }
        }
    }
    if (const Value* plugin = v.find("exporter")) {
        std::int64_t interface_version = 0;
        const Value* modules = plugin->find("modules");
        if (engine_kind) { error = where + " of an engine package carries an exporter"; return false; }
        if (!detail::object_at(*plugin, where + " exporter", error) || !detail::int_member(*plugin, "interface", where + " exporter", interface_version, error)) return false;
        if (modules == nullptr || modules->type() != Type::Object || modules->as_object().empty()) { error = where + " exporter has no modules"; return false; }
        if (interface_version < 1 || interface_version > 0xFFFF) { error = where + " exporter has no interface version"; return false; }
        m.plugin_interface = static_cast<std::uint32_t>(interface_version);
        for (const auto& [host, path] : modules->as_object()) {
            const std::string prefix = std::string(kExportPluginFolder) + "/" + host + "/";
            if (!plain_name(host) || path.type() != Type::String || !path.as_string().starts_with(prefix) || !package_path(m.kind, path.as_string())) {
                error = where + " exporter names the module of " + host + " outside " + prefix;
                return false;
            }
            m.plugins.emplace_back(host, path.as_string());
        }
    }
    if (!detail::array_member(v, "files", where, list, error)) return false;
    for (std::size_t i = 0; i < list->as_array().size(); ++i) {
        const Value& f = list->as_array()[i];
        const std::string at = where + " files " + std::to_string(i);
        ExportFile file;
        if (!detail::object_at(f, at, error) || !detail::string_member(f, "path", at, file.path, error) || !detail::size_member(f, "size", at, file.size, error) ||
            !detail::string_member(f, "sha256", at, file.sha256, error))
            return false;
        if (const Value* x = f.find("executable")) {
            if (x->type() != Type::Bool) { error = at + " has an 'executable' that is no boolean"; return false; }
            file.executable = x->as_bool();
        }
        if (engine_kind && (!detail::string_member(f, "component", at, file.component, error) || !std::binary_search(m.components.begin(), m.components.end(), file.component))) {
            error = at + " names no component of the package";
            return false;
        }
        if (!engine_kind && f.find("component") != nullptr) { error = at + " names a component, which only an engine package has"; return false; }
        if (!package_path(m.kind, file.path)) {
            error = at + " is " + file.path + (engine_kind ? ", no path below " + std::string(kEngineFolder) + "/" : ", no path below " + std::string(kExportRuntimeFolder) + "/ or a module in " + std::string(kExportPluginFolder) + "/<host>/");
            return false;
        }
        if (!hex64(file.sha256)) { error = at + " has no SHA-256 of 64 lower-case hex digits"; return false; }
        if (!m.files.empty() && !(m.files.back().path < file.path)) { error = at + " is out of order or listed twice"; return false; }
        m.files.push_back(std::move(file));
    }
    for (const auto& [host, path] : m.plugins)
        if (std::none_of(m.files.begin(), m.files.end(), [&](const ExportFile& f) { return f.path == path; })) { error = where + " exporter names " + path + ", which its files do not list"; return false; }
    return true;
}

std::string engine_root_directory() { return std::string(platform::parent_path(platform::parent_path(platform::executable_path()))); }

std::string_view engine_component(std::string_view path) noexcept {
    if (path.starts_with("dotnet/")) return kPartDotnet;
    // every compile restores this one, also with the machine's own .NET SDK
    if (path.starts_with("share/jage/nuget/microsoft.net.illink.tasks.")) return kKindEngine;
    if (path.starts_with("share/jage/nuget/")) return kPartAot;
    if (path.starts_with("share/jage/character/human.charbase")) return kPartCharacter;
    if (path.starts_with("share/jage/dxc/")) return kPartDxil;
    if (path.starts_with("share/jage/lld/")) return kPartLld;
    for (const std::string_view face : {"share/jage/fonts/NotoSansJP-", "share/jage/fonts/NotoSansKR-", "share/jage/fonts/NotoSansTC-"})
        if (path.starts_with(face)) return kPartFontsCjk;
    if (path.starts_with("player/runtimes/")) return kPartRuntimes;
    if (path.starts_with("player/")) return kPartPlayer;
    return kKindEngine;
}

}  // namespace jage::build
