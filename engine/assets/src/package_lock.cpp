#include "jage/assets/packages.hpp"
#include "jage/core/file_format.hpp"
#include "jage/core/semver.hpp"
#include "jage/core/sha256.hpp"
#include "jage/core/version.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/scripting/abi_layout.hpp"

#include <algorithm>
#include <atomic>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <set>
#include <span>

namespace jage::assets {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;

constexpr std::size_t kMaxNameLength = kMaxPackageNameLength;
constexpr std::size_t kMaxPathLength = kMaxPackagePathLength;
constexpr std::int64_t kLockFormatVersion = 1;
constexpr std::string_view kAbiSlot = "{abi}";
// The content keys this engine reads, of which a package needs one; the keys of the format whose consumer this engine does not have.
constexpr std::string_view kContentKeys[] = {"project", "assemblies", "assets", "android_java", "native_libraries", "server_native_libraries", "modules", "cmake_module", "tool_parts", "build_steps"};
constexpr std::string_view kContentKeysOfBefore[] = {"project", "assets", "android_java"};
// the content keys an archive carries, those whose consumer this engine does not have among them
constexpr std::string_view kPackedContentKeys[] = {"project", "assemblies", "assets", "android_java", "native_libraries", "server_native_libraries", "modules", "cmake_module", "tool_parts", "build_steps"};

std::string text_of(const Value& v, std::string_view key) {
    const Value* x = v.find(key);
    return x != nullptr && x->type() == Type::String ? x->as_string() : std::string();
}
bool name_ok(std::string_view s, std::size_t max_length = kMaxNameLength) { return plain_package_text(s, max_length); }
bool relative_ok(std::string_view s, std::size_t max_length = kMaxPathLength) {
    if (s.empty() || s.size() > max_length || s.find('\\') != std::string_view::npos) return false;
    std::string folded, error;
    return platform::fold_relative(s, folded, error, platform::FolderItself::Refused, platform::PathForm::Windows) && folded == s;
}
// A location written into a project file or a lock: no password part and no query, so no secret lies in a committed file.
bool location_ok(std::string_view s) {
    if (s.find('?') != std::string_view::npos) return false;
    const std::size_t scheme = s.find("://");
    if (scheme == std::string_view::npos) return true;
    const std::string_view rest = s.substr(scheme + 3);
    const std::string_view authority = rest.substr(0, rest.find('/'));
    const std::size_t at = authority.rfind('@');
    return at == std::string_view::npos || authority.substr(0, at).find(':') == std::string_view::npos;
}
// A rev as git reads it in the source: no leading -, space or control character, no pseudo ref of the mirror and none of its own refs.
bool rev_ok(std::string_view rev) {
    if (rev.empty() || rev.starts_with('-') || std::ranges::any_of(rev, [](char c) { return static_cast<unsigned char>(c) <= ' ' || c == 0x7f; })) return false;
    const std::string_view ref = rev.substr(0, rev.find_first_of("~^@:{"));
    constexpr std::string_view kPseudo[] = {"FETCH_HEAD", "ORIG_HEAD", "MERGE_HEAD", "CHERRY_PICK_HEAD", "REVERT_HEAD", "BISECT_HEAD", "REBASE_HEAD", "AUTO_MERGE"};
    return std::ranges::find(kPseudo, ref) == std::end(kPseudo) && !rev.starts_with("refs/jage/");
}
constexpr std::string_view kRevRule = "rev is text without a leading -, a space or a control character, and names no pseudo ref other than HEAD";
// Lower-case hex of one of the given lengths: a hash that may become a path segment.
bool hex_ok(std::string_view s, std::initializer_list<std::size_t> lengths) { return std::ranges::any_of(lengths, [&](std::size_t n) { return lower_hex(s, n); }); }
// A version text of a packages row of before: lower-case letters, digits, periods, hyphens and underscores, not . or ..
bool version_text_of_before(std::string_view s) {
    return !s.empty() && s != "." && s != ".." && std::ranges::all_of(s, [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '-' || c == '_'; });
}
bool range_of(const Value* v, PackageRange& out) {
    if (v == nullptr || v->type() != Type::Object || v->as_object().size() != 2) return false;
    out.from = text_of(*v, "from");
    out.below = text_of(*v, "below");
    std::string a, b;
    return parse_package_version(out.from, a) && parse_package_version(out.below, b) && a == out.from && b == out.below && compare_package_versions(out.from, out.below) < 0;
}
Value range_value(const PackageRange& r) { return Value(Object{{"from", Value(r.from)}, {"below", Value(r.below)}}); }
Value requirements_value(const std::vector<PackageRequirement>& rows) {
    Array out;
    for (const PackageRequirement& r : rows) out.emplace_back(Object{{"name", Value(r.name)}, {"range", range_value(r.range)}});
    return Value(std::move(out));
}
bool requirements_of(const Value* v, std::vector<PackageRequirement>& out, std::string_view owner, std::string& error) {
    out.clear();
    if (v == nullptr) return true;
    if (v->type() != Type::Array) { error = std::string(owner) + ": dependencies must be an array"; return false; }
    std::set<std::string> seen;
    for (const Value& row : v->as_array()) {
        if (row.type() != Type::Object) { error = std::string(owner) + ": a dependency must be an object"; return false; }
        PackageRequirement r;
        r.name = text_of(row, "name");
        for (const std::string_view key : {"path", "git", "feed"})
            if (row.find(key) != nullptr) { error = std::string(owner) + ": dependency " + r.name + " names " + std::string(key) + ": a package names its dependencies by name and range only"; return false; }
        for (const auto& [key, value] : row.as_object()) {
            (void)value;
            if (key != "name" && key != "range") { error = std::string(owner) + ": dependency " + r.name + " has the member " + key + ", a dependency has name and range only"; return false; }
        }
        if (!name_ok(r.name)) { error = std::string(owner) + ": a dependency needs a package name (lower-case letter first, at most 48 characters)"; return false; }
        if (!range_of(row.find("range"), r.range)) { error = std::string(owner) + ": dependency " + r.name + " needs a range {\"from\", \"below\"} of two versions, from below below"; return false; }
        if (!seen.insert(r.name).second) { error = std::string(owner) + ": dependency " + r.name + " is named twice"; return false; }
        out.push_back(std::move(r));
    }
    std::ranges::sort(out, {}, &PackageRequirement::name);
    return true;
}
constinit std::atomic<bool (*)(std::string_view)> g_engine_reads{nullptr};
// The rows of tool_files, of a descriptor or of the lock; `why` says what is wrong with them.
bool tool_files_of(const Value& v, std::vector<PackageToolFile>& out, std::string& why) {
    out.clear();
    if (v.type() != Type::Array || v.as_array().empty()) { why = "tool_files must be a nonempty list of rows {\"ending\", \"name\"}"; return false; }
    for (const Value& row : v.as_array()) {
        PackageToolFile f{text_of(row, "ending"), text_of(row, "name")};
        if (row.type() != Type::Object || row.as_object().size() != 2 || f.ending.empty() || f.name.empty() ||
            std::ranges::any_of(f.name, [](char c) { return static_cast<unsigned char>(c) < 0x20 || c == 0x7F; })) { why = "a row of tool_files is {\"ending\", \"name\"}, both text in one line"; return false; }
        const bool letters = std::ranges::all_of(f.ending, [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '-' || c == '_'; });
        if (!letters || f.ending.front() != '.' || f.ending.back() == '.' || f.ending.find("..") != std::string::npos)
            { why = "tool_files names the ending " + f.ending + ": an ending is a dot, then lower-case letters, digits, hyphens and underscores, as in .pattern.json"; return false; }
        if (const auto reads = g_engine_reads.load(std::memory_order_acquire); reads != nullptr && reads(f.ending)) { why = "tool_files names the ending " + f.ending + ", which the engine reads itself: a build would leave out every such file of the game"; return false; }
        if (std::ranges::find(out, f.ending, &PackageToolFile::ending) != out.end()) { why = "tool_files names the ending " + f.ending + " twice"; return false; }
        out.push_back(std::move(f));
    }
    std::ranges::sort(out, {}, &PackageToolFile::ending);
    return true;
}
bool same_requirements(const std::vector<PackageRequirement>& a, const std::vector<PackageRequirement>& b) {
    return std::ranges::equal(a, b, [](const PackageRequirement& x, const PackageRequirement& y) { return x.name == y.name && x.range.from == y.range.from && x.range.below == y.range.below; });
}
bool json_object_file(std::string_view file, Value& out, std::string& error) {
    std::string text;
    core::json::ParseError pe;
    if (!platform::read_text(file, text)) { error = "cannot read " + std::string(file); return false; }
    if (!core::json::parse(text, out, pe) || out.type() != Type::Object) { error = "invalid JSON object in " + std::string(file); return false; }
    return true;
}
// A relative path of the descriptor that names an existing file or folder inside the package, through no link out.
bool package_path(platform::ResolvedRoot& root, const Value& v, std::string_view key, std::string_view name, bool folder, std::size_t max_length, std::string& out, std::string& error) {
    if (v.type() != Type::String || !relative_ok(v.as_string(), max_length)) { error = "package " + std::string(name) + ": " + std::string(key) + " must be a relative path inside the package of at most 120 characters"; return false; }
    if (!root.inside(v.as_string(), out, error)) { error = "package " + std::string(name) + ": " + std::string(key) + ": " + error; return false; }
    if (folder ? !platform::is_directory(out) : !platform::exists(out) || platform::is_directory(out)) { error = "package " + std::string(name) + ": " + std::string(key) + " names " + v.as_string() + ", which is no " + (folder ? "folder" : "file") + " of the package"; return false; }
    return true;
}
// A native key as build::is_native_library_key takes it: an Android ABI, or lower-case parts of letters, digits and dots joined by hyphens,
// the last one a machine (x64, arm64, x86, arm).
bool native_key_form(std::string_view key) {
    if (key == "arm64-v8a" || key == "armeabi-v7a") return true;
    const std::size_t dash = key.rfind('-');
    if (key.size() > 64 || dash == std::string_view::npos || dash == 0 || key.front() == '-' || key.find("--") != std::string_view::npos) return false;
    const std::string_view machine = key.substr(dash + 1);
    if (machine != "x64" && machine != "arm64" && machine != "x86" && machine != "arm") return false;
    return std::ranges::all_of(key, [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '-'; });
}
bool string_list(const Value& v) {
    return v.type() == Type::Array && std::ranges::all_of(v.as_array(), [](const Value& x) { return x.type() == Type::String && !x.as_string().empty(); });
}
}  // namespace

void set_ending_check(bool (*engine_reads)(std::string_view ending)) noexcept { g_engine_reads.store(engine_reads, std::memory_order_release); }

bool parse_package_version(std::string_view text, std::string& normalized, bool two_numbers) {
    std::string candidate(text);
    if (two_numbers && std::ranges::count(text, '.') == 1 && text.find('-') == std::string_view::npos && text.find('+') == std::string_view::npos) candidate += ".0";
    core::SemVer v;
    if (!core::parse_semver(candidate, v)) return false;
    if (std::ranges::any_of(v.prerelease, [](char c) { return c >= 'A' && c <= 'Z'; })) return false;
    const std::string_view numbers = std::string_view(candidate).substr(0, candidate.find('-'));
    for (std::size_t at = 0; at < numbers.size();) {
        const std::size_t end = std::min(numbers.find('.', at), numbers.size());
        if (end - at > 1 && numbers[at] == '0') return false;
        at = end + 1;
    }
    normalized = candidate;
    return true;
}
int compare_package_versions(std::string_view a, std::string_view b) {
    core::SemVer x, y;
    if (!core::parse_semver(a, x) || !core::parse_semver(b, y)) return a < b ? -1 : (a == b ? 0 : 1);
    return core::compare_semver(x, y);
}
bool version_in_range(std::string_view version, const PackageRange& range) {
    return compare_package_versions(range.from, version) <= 0 && compare_package_versions(version, range.below) < 0;
}
std::string range_text(const PackageRange& range) { return range.from + ".." + range.below; }
std::string native_path_rule(std::string_view path) {
    constexpr std::string_view rule = "a native library or module path takes ASCII letters, digits, '.', '_' and '-' only, its parts joined by single '/', so that it names one file on every file system";
    if (path.empty()) return "is empty: " + std::string(rule);
    for (std::size_t i = 0; i < path.size(); ++i) {
        const auto c = static_cast<unsigned char>(path[i]);
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-') continue;
        if (c == '/' && i != 0 && i + 1 != path.size() && path[i - 1] != '/') continue;
        if (c == '/') return "has an empty part at byte " + std::to_string(i) + ": " + std::string(rule);
        std::size_t n = 1;
        if (c >= 0x80) while (i + n < path.size() && (static_cast<unsigned char>(path[i + n]) & 0xC0) == 0x80) ++n;
        std::string bytes;
        for (std::size_t k = 0; k < n; ++k) {
            char hex[4];
            std::snprintf(hex, sizeof hex, " %02X", static_cast<unsigned char>(path[i + k]));
            bytes += hex;
        }
        const bool shown = c >= 0x20 && c != 0x7F;
        return "holds the character " + (shown ? "'" + std::string(path.substr(i, n)) + "' " : std::string()) + "(byte" + (n > 1 ? "s" : "") + bytes + ") at byte " + std::to_string(i) + ": " + std::string(rule);
    }
    return {};
}

bool read_package_descriptor(std::string_view folder, PackageDescriptor& out, std::string& error, DescriptorRead how) {
    out = PackageDescriptor{};
    const bool before = how == DescriptorRead::RowOfBefore;
    const std::size_t path_length = before ? std::string::npos : kMaxPathLength;
    platform::ResolvedRoot root{std::string(folder)};
    std::string file;
    if (!root.inside("package.json", file, error)) return false;
    Value d;
    if (!json_object_file(file, d, error)) return false;
    out.name = text_of(d, "name");
    if (!name_ok(out.name, before ? std::string::npos : kMaxNameLength)) { error = "package.json in " + std::string(folder) + " needs a name: a lower-case letter first, then lower-case letters, digits, hyphens or underscores, at most 48 characters"; return false; }
    const std::string& n = out.name;
    const auto refuse = [&](const std::string& why) { error = "package " + n + ": " + why; return false; };
    const std::string version = text_of(d, "version");
    if (!parse_package_version(version, out.version, true)) {
        if (!before || !version_text_of_before(version)) return refuse("version must be MAJOR.MINOR.PATCH with a lower-case prerelease where wanted, no leading zero and no build part (two numbers read as .0)");
        out.version = version;
    }
    for (const std::string_view key : {"display_name", "description", "author"})
        if (const Value* x = d.find(key); x != nullptr && x->type() != Type::String) return refuse(std::string(key) + " must be text");
    out.display_name = text_of(d, "display_name");
    out.description = text_of(d, "description");
    out.author = text_of(d, "author");
    out.licence = text_of(d, "licence");
    if (out.licence.empty()) return refuse("licence must be an SPDX identifier or proprietary");
    if (const Value* x = d.find("prefix")) {
        if (x->type() != Type::String || !name_ok(x->as_string())) return refuse("prefix must be one path segment of lower-case letters, digits, hyphens or underscores");
        out.prefix = x->as_string();
    }
    if (const Value* x = d.find("engine")) {
        if (x->type() != Type::Object || x->as_object().size() != 1 || !range_of(x->find("compatible"), out.engine))
            return refuse("engine must be {\"compatible\": {\"from\", \"below\"}} with two versions, from below below");
        out.has_engine = true;
    }
    if (!requirements_of(d.find("dependencies"), out.dependencies, "package " + n, error)) return false;
    if (std::ranges::find(out.dependencies, n, &PackageRequirement::name) != out.dependencies.end()) return refuse("it depends on itself");
    std::string full;
    if (const Value* x = d.find("project")) {
        if (!package_path(root, *x, "project", n, false, path_length, full, error)) return false;
        if (!x->as_string().ends_with(".csproj")) return refuse("project must name a .csproj file");
        out.project = x->as_string();
    }
    if (const Value* x = d.find("assets")) {
        if (!package_path(root, *x, "assets", n, true, path_length, full, error)) return false;
        out.assets = x->as_string();
    }
    const bool code_keys = !before && how != DescriptorRead::Pack;
    if (const Value* x = d.find("tests"); x != nullptr && code_keys) {
        if (!package_path(root, *x, "tests", n, false, path_length, full, error)) return false;
        if (!x->as_string().ends_with(".csproj")) return refuse("tests must name a .csproj file");
        out.tests = x->as_string();
    }
    if (const Value* x = d.find("assemblies"); x != nullptr && code_keys) {
        if (x->type() != Type::Array || x->as_array().empty()) return refuse("assemblies must be a list of .dll files of the package");
        std::set<std::string> names;
        for (const Value& a : x->as_array()) {
            if (!package_path(root, a, "assemblies", n, false, path_length, full, error)) return false;
            if (!assembly_file(a.as_string())) return refuse("assemblies names " + a.as_string() + ", which is no .dll file");
            std::string folded(platform::file_name(a.as_string()));
            std::ranges::transform(folded, folded.begin(), [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; });
            if (!names.insert(folded).second) return refuse("assemblies names two files called " + std::string(platform::file_name(a.as_string())));
            out.assemblies.push_back(a.as_string());
        }
    }
    if (const Value* x = d.find("android_java")) {
        if (x->type() != Type::Object) return refuse("android_java must be an object");
        out.android_java = *x;
    }
    if (const Value* x = d.find("tool_parts"); x != nullptr && code_keys) {
        if (x->type() != Type::Object) return refuse("tool_parts must be an object of pinned parts and licences");
        const Value* parts = x->find("parts");
        if (parts == nullptr || parts->type() != Type::Array || parts->as_array().empty()) return refuse("tool_parts.parts must be a nonempty list");
        if (const Value* source = x->find("licence_source"); source != nullptr && source->type() != Type::String) return refuse("tool_parts.licence_source must be text");
        if (const Value* licences = x->find("licences"); licences != nullptr && licences->type() != Type::Array) return refuse("tool_parts.licences must be a list");
        std::set<std::string> ids;
        for (const Value& part : parts->as_array()) {
            if (part.type() != Type::Object) return refuse("tool_parts.parts holds no part object");
            const Value* licence = part.find("licence");
            const Value* licences = x->find("licences");
            if (licence != nullptr && (licence->type() != Type::String || licence->as_string().empty() || licences == nullptr ||
                std::ranges::none_of(licences->as_array(), [&](const Value& row) { return text_of(row, "id") == licence->as_string(); })))
                return refuse("tool part licence is missing from tool_parts.licences");
            const std::string id = text_of(part, "id"), part_version = text_of(part, "version"), part_folder = text_of(part, "folder");
            const std::string prefix = "packages/" + out.name + "/";
            if (!part_folder.starts_with(prefix) || part_folder.size() == prefix.size())
                return refuse("tool_parts folders must be below " + prefix);
            if (!name_ok(id) || part_version.empty() || !relative_ok(part_folder) || !ids.insert(id).second) return refuse("tool_parts.parts needs unique ids, versions and folders inside the tool home");
            const Value* archives = part.find("archives");
            if (archives == nullptr || archives->type() != Type::Array || archives->as_array().empty()) return refuse("tool_parts " + id + " needs pinned archives");
            for (const Value& archive : archives->as_array()) {
                const std::string file_name = text_of(archive, "file"), hash = text_of(archive, "sha256");
                const Value* size = archive.find("size");
                if (archive.type() != Type::Object || text_of(archive, "host").empty() || file_name.empty() || file_name.find('/') != std::string::npos ||
                    hash.size() != 64 || !std::ranges::all_of(hash, [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); }) ||
                    size == nullptr || size->type() != Type::Int || size->as_int() <= 0) return refuse("tool_parts " + id + " needs an archive with host, file, size and SHA-256");
            }
            if (const Value* files = part.find("files")) {
                if (files->type() != Type::Object || files->as_object().empty()) return refuse("tool_parts " + id + ".files must map paths to SHA-256 hashes");
                for (const auto& [path, hash] : files->as_object())
                    if (!native_path_rule(path).empty() || hash.type() != Type::String || hash.as_string().size() != 64 ||
                        !std::ranges::all_of(hash.as_string(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); }))
                        return refuse("tool_parts " + id + ".files names a path or SHA-256 that does not read");
            }
        }
        out.tool_parts = *x;
    }
    if (const Value* x = d.find("build_steps"); x != nullptr && code_keys) {
        if (x->type() != Type::Array || x->as_array().empty()) return refuse("build_steps must be a nonempty list");
        std::set<std::string> steps;
        for (const Value& step : x->as_array()) {
            if (step.type() != Type::Object) return refuse("build_steps entries must be objects");
            const std::string kind = text_of(step, "kind"), name = text_of(step, "name");
            if (name.empty() || !steps.insert(name).second || (kind != "copy" && kind != "write" && kind != "run"))
                return refuse("each build_steps entry needs a unique name and a kind of copy, write or run");
            for (const auto& [key, value] : step.as_object()) {
                if (key == "kind" || key == "name") continue;
                if (key == "platforms" && string_list(value) && !value.as_array().empty() &&
                    std::ranges::all_of(value.as_array(), [](const auto& v) { return plain_package_text(v.as_string(), 64); })) continue;
                if (key == "role" && (text_of(step, key) == "client" || text_of(step, key) == "server")) continue;
                if (key == "storefront" && (text_of(step, key) == "steam" || text_of(step, key) == "epic")) continue;
                if (key == "setting" && !text_of(step, key).empty()) continue;
                if (kind != "run" && (key == "class" || key == "to") && !text_of(step, key).empty()) continue;
                if (kind == "copy" && ((key == "from" && !text_of(step, key).empty()) || (key == "executable" && value.type() == Type::Bool))) continue;
                if (kind == "write" && (key == "json" || (key == "text" && value.type() == Type::String))) continue;
                if (kind == "run") {
                    if (key == "tool" && text_of(step, key).starts_with("tool:")) continue;
                    if (key == "seconds" && value.type() == Type::Int && value.as_int() > 0 && value.as_int() <= 600) continue;
                    if (key == "args" && string_list(value)) continue;
                    if (key == "environment" && value.type() == Type::Object) continue;
                    if ((key == "inputs" || key == "outputs") && value.type() == Type::Array) {
                        for (const auto& item : value.as_array()) {
                            const auto* flag = item.type() == Type::Object && key == "outputs" ? item.find("executable") : nullptr;
                            if (item.type() != Type::Object || (flag != nullptr && flag->type() != Type::Bool) ||
                                item.as_object().size() != (key == "inputs" ? 2u : flag != nullptr ? 4u : 3u) ||
                                text_of(item, "from").empty() || text_of(item, "to").empty() || (key == "outputs" && text_of(item, "class").empty()))
                                return refuse("build_steps " + name + " has invalid " + key);
                        }
                        continue;
                    }
                }
                return refuse("build_steps " + name + " has an unknown or invalid field " + key);
            }
            if (kind == "run") {
                if (!step.find("tool") || !step.find("args") || !step.find("seconds") || !step.find("outputs") || step.find("outputs")->as_array().empty())
                    return refuse("build_steps " + name + " needs tool, args, seconds and outputs");
            } else if (!step.find("to") || !step.find("class") || (kind == "copy" && !step.find("from")) ||
                       (kind == "write" && (step.find("text") == nullptr) == (step.find("json") == nullptr))) {
                return refuse("build_steps " + name + " needs a source, class and destination");
            }
        }
        out.build_steps = *x;
    }
    // native libraries and modules: per native key, files of the package or a pinned tool part
    for (const std::string_view member : {std::string_view("native_libraries"), std::string_view("server_native_libraries"), std::string_view("modules")}) {
        const Value* x = d.find(member);
        if (x == nullptr || !code_keys) continue;
        const std::string key_text(member);
        if (x->type() != Type::Object || x->as_object().empty()) return refuse(key_text + " must be an object of native keys to lists of files");
        auto& parts = member == "modules" ? out.modules : member == "server_native_libraries" ? out.server_native_libraries : out.native_libraries;
        bool slotted = false, plain = false;
        for (const auto& [key, list] : x->as_object()) {
            if (!native_key_form(key)) return refuse(key_text + " names the key " + key + ", which is no native library key");
            if (!string_list(list) || list.as_array().empty()) return refuse(key_text + " " + key + " must be a list of files");
            std::vector<std::string> files;
            std::set<std::string> names;
            for (const Value& v : list.as_array()) {
                std::string path = v.as_string();
                if (path.starts_with("tool:")) {
                    const std::string_view reference(path);
                    const std::size_t slash = reference.find('/', 5);
                    const std::string_view id = slash == std::string_view::npos ? std::string_view() : reference.substr(5, slash - 5);
                    const std::string_view relative = slash == std::string_view::npos ? std::string_view() : reference.substr(slash + 1);
                    const Value* pinned = out.tool_parts.find("parts");
                    if (!name_ok(id) || !native_path_rule(relative).empty() || pinned == nullptr)
                        return refuse(key_text + " " + key + " names " + path + ", which is no file of a pinned tool part");
                    const auto part = std::ranges::find_if(pinned->as_array(), [&](const Value& entry) { return text_of(entry, "id") == id; });
                    if (part == pinned->as_array().end() || part->find("files") == nullptr || part->find("files")->find(relative) == nullptr)
                        return refuse(key_text + " " + key + " names " + path + ", which is no file of a pinned tool part");
                    if (!names.insert(std::string(platform::file_name(relative))).second) return refuse(key_text + " " + key + " names two files called " + std::string(platform::file_name(relative)));
                    files.push_back(std::move(path));
                    continue;
                }
                const std::size_t slot = path.find(kAbiSlot);
                if (slot != std::string::npos) {
                    if (member != "modules" || path.find(kAbiSlot, slot + 1) != std::string::npos || (slot != 0 && path[slot - 1] != '/') || path.size() == slot + kAbiSlot.size() || path[slot + kAbiSlot.size()] != '/')
                        return refuse(key_text + " names " + path + ": {abi} stands once, as a whole folder name of a modules path");
                    path.replace(slot, kAbiSlot.size(), running_package_engine().layout);
                    slotted = true;
                } else {
                    plain = true;
                }
                if (const std::string why = native_path_rule(path); !why.empty()) return refuse("package.json's " + key_text + " " + key + " names " + v.as_string() + ", which " + why);
                if (!package_path(root, Value(path), key_text, n, false, path_length, full, error)) {
                    if (slot != std::string::npos) error = "package " + n + ": " + key_text + " " + key + " has no " + path + " for this engine's gameplay ABI layout " + running_package_engine().layout;
                    return false;
                }
                if (!names.insert(std::string(platform::file_name(path))).second) return refuse(key_text + " " + key + " names two files called " + std::string(platform::file_name(path)));
                files.push_back(std::move(path));
            }
            parts.emplace_back(key, std::move(files));
        }
        if (slotted && plain) return refuse("modules mixes paths with and without {abi}: one version holds every module per layout, or one layout for all");
    }
    // ios: extra Info.plist keys from a JSON file of the package and usage texts for player.usage (manual 45, "In an iOS bundle"); pack checks the same
    if (const Value* x = d.find("ios"); x != nullptr && !before) {
        const auto plain = [](std::string_view t) { return !t.empty() && std::ranges::none_of(t, [](char c) { return static_cast<unsigned char>(c) < 0x20 || c == 0x7F; }); };
        if (x->type() != Type::Object || x->as_object().empty()) return refuse("ios must be an object with plist, usage or both");
        for (const auto& [key, value] : x->as_object()) {
            if (key == "plist") {
                if (!package_path(root, value, "ios.plist", n, false, path_length, full, error)) return false;
                if (!value.as_string().ends_with(".json")) return refuse("ios.plist must name a .json file");
                Value plist;
                if (!json_object_file(full, plist, error)) return refuse("ios.plist " + value.as_string() + " is no JSON object");
                if (plist.as_object().empty()) return refuse("ios.plist " + value.as_string() + " holds no key");
                std::set<std::string> keys;
                for (const auto& [k, v] : plist.as_object()) {
                    const bool texts = v.type() == Type::Array && std::ranges::all_of(v.as_array(), [&](const Value& e) { return e.type() == Type::String && plain(e.as_string()); });
                    if (!plain(k)) return refuse("ios.plist " + value.as_string() + " holds a key that is empty or has a control character");
                    if (!keys.insert(k).second) return refuse("ios.plist " + value.as_string() + " names the key " + k + " twice");
                    if ((v.type() != Type::String || !plain(v.as_string())) && v.type() != Type::Bool && !texts)
                        return refuse("ios.plist " + value.as_string() + ": the key " + k + " holds no text, boolean or list of texts without control characters");
                }
                out.ios_plist = std::move(plist);
            } else if (key == "usage") {
                if (value.type() != Type::Object || value.as_object().empty()) return refuse("ios.usage must be an object of uses to the texts the system shows");
                for (const auto& [use, text] : value.as_object()) {
                    if (text.type() != Type::String || !plain(text.as_string())) return refuse("ios.usage." + use + " must be the text the system shows, without control characters");
                    out.ios_usage.emplace_back(use, text.as_string());
                }
            } else {
                return refuse("ios has the member " + key + ", which is neither plist nor usage");
            }
        }
    }
    if (const Value* x = d.find("notices"); x != nullptr && code_keys) {
        if (!package_path(root, *x, "notices", n, false, path_length, full, error)) return false;
        out.notices = x->as_string();
    }
    if (const Value* x = d.find("platforms"); x != nullptr && code_keys) {
        if (!string_list(*x) || x->as_array().empty() || !std::ranges::all_of(x->as_array(), [](const Value& v) { return plain_package_text(v.as_string(), 64); }))
            return refuse("platforms must be a list of platform names");
        for (const Value& v : x->as_array()) out.platforms.push_back(v.as_string());
        std::ranges::sort(out.platforms);
        if (std::ranges::adjacent_find(out.platforms) != out.platforms.end()) return refuse("platforms names a platform twice");
    }
    if (const Value* x = d.find("cmake_module"); x != nullptr && code_keys) {
        if (x->type() == Type::String)
            for (const char c : x->as_string())
                if (std::string_view(";%$@'[]#").find(c) != std::string_view::npos || static_cast<unsigned char>(c) < 0x20 || c == 0x7F)
                    return refuse("cmake_module " + x->as_string() + " holds the character " + (static_cast<unsigned char>(c) < 0x20 || c == 0x7F ? std::string("of a control code") : std::string(1, c)) + ", which a CMake list or MSBuild reads as more than the character");
        if (!package_path(root, *x, "cmake_module", n, true, path_length, full, error)) return false;
        if (!platform::exists(platform::join(full, "jage_module.cmake"))) return refuse("cmake_module must name a folder of the package that holds jage_module.cmake");
        out.cmake_module = x->as_string();
    }
    if (const Value* x = d.find("tool_files"); x != nullptr && !before) {
        if (std::string why; !tool_files_of(*x, out.tool_files, why)) return refuse(why);
        if (d.find("cmake_module") == nullptr) return refuse("tool_files needs a cmake_module, the module whose tools open the files");
        for (const std::string_view key : {"project", "assemblies", "assets", "android_java", "native_libraries", "server_native_libraries", "modules", "ios", "build_steps"})
            if (d.find(key) != nullptr) return refuse("it has tool_files and " + std::string(key) + ": a package that brings something into the game leaves tool_files out, as the game does not run without it");
    }
    if (how == DescriptorRead::Pack) {
        for (const std::string_view key : kPackedContentKeys)
            if (d.find(key) != nullptr) out.parts.emplace_back(key);
        if (out.parts.empty()) return refuse("it has none of project, assemblies, assets, android_java, native_libraries, modules and cmake_module");
    } else {
        for (const std::string_view key : before ? std::span<const std::string_view>(kContentKeysOfBefore) : std::span<const std::string_view>(kContentKeys))
            if (d.find(key) != nullptr) out.parts.emplace_back(key);
        if (out.parts.empty()) return refuse(before ? "it has none of project, assets and android_java" : "it has none of project, assemblies, assets, android_java, native_libraries, modules and cmake_module");
    }
    if (how != DescriptorRead::StoreEntry)
        for (const std::string_view reserved : {"jage-export.json", "jage-export.sig"})
            if (platform::exists(platform::join(folder, reserved))) return refuse(std::string(reserved) + " at its root is the name of an archive's manifest, which a package folder may not hold");
    return true;
}

bool parse_package_lock(std::string_view text, PackageLock& out, std::string& error, bool* other_version) {
    out = PackageLock{};
    if (other_version != nullptr) *other_version = false;
    Value v;
    core::json::ParseError pe;
    if (!core::json::parse(text, v, pe) || v.type() != Type::Object) { error = "packages.lock.json is no JSON object"; return false; }
    if (text_of(v, "format") != "jage-package-lock") { error = "packages.lock.json is no jage-package-lock"; return false; }
    const Value* version = v.find("version");
    if (version == nullptr || version->type() != Type::Int) { error = "packages.lock.json has no version"; return false; }
    if (version->as_int() != kLockFormatVersion) {
        if (core::newer_format(v, "jage-package-lock", error)) error = "packages.lock.json: " + error;
        else error = "packages.lock.json is lock version " + std::to_string(version->as_int()) + ", this engine reads version " + std::to_string(kLockFormatVersion);
        if (other_version != nullptr) *other_version = true;
        return false;
    }
    out.roots = text_of(v, "roots");
    const Value* order = v.find("order");
    const Value* packages = v.find("packages");
    if (!hex_ok(out.roots, {64}) || order == nullptr || !string_list(*order) || packages == nullptr || packages->type() != Type::Array) { error = "packages.lock.json needs roots (64 lower-case hex), order and packages"; return false; }
    for (const Value& name : order->as_array()) out.order.push_back(name.as_string());
    for (const Value& row : packages->as_array()) {
        if (row.type() != Type::Object) { error = "packages.lock.json: a package must be an object"; return false; }
        LockedPackage p;
        p.name = text_of(row, "name"); p.version = text_of(row, "version"); p.source = text_of(row, "source");
        p.cls = text_of(row, "class"); p.location = text_of(row, "location"); p.file = text_of(row, "file"); p.sha256 = text_of(row, "sha256");
        p.tree = text_of(row, "tree"); p.prefix = text_of(row, "prefix"); p.cmake_module = text_of(row, "cmake_module");
        p.git = text_of(row, "git"); p.rev = text_of(row, "rev"); p.subfolder = text_of(row, "subfolder"); p.commit = text_of(row, "commit"); p.path = text_of(row, "path");
        if (const Value* s = row.find("size"); s != nullptr && s->type() == Type::Int) p.size = s->as_int();
        std::string normalized;
        const std::string at = "packages.lock.json: package " + p.name;
        if (!name_ok(p.name) || !parse_package_version(p.version, normalized) || normalized != p.version) { error = at + " needs a name and a version"; return false; }
        if (p.source != "path" && p.source != "feed" && p.source != "git") { error = at + " has the source " + p.source + ", which this engine does not read"; return false; }
        if ((p.source == "path" && p.path.empty()) || (p.source == "git" && (p.git.empty() || p.commit.empty() || p.tree.empty())) || (p.source == "feed" && (p.file.empty() || p.sha256.empty() || p.tree.empty())))
            { error = at + " lacks a member of its source " + p.source; return false; }
        if ((!p.sha256.empty() && !hex_ok(p.sha256, {64})) || (!p.tree.empty() && !hex_ok(p.tree, {64})) || (!p.commit.empty() && !hex_ok(p.commit, {40, 64})))
            { error = at + ": sha256 and tree are 64 lower-case hex digits, a commit 40 or 64"; return false; }
        if (!location_ok(p.location)) { error = at + " names a location with a password or a query"; return false; }
        if (std::string why; !p.git.empty() && !git_source_ok(p.git, why)) { error = at + ": git: " + why; return false; }
        if (!p.rev.empty() && !rev_ok(p.rev)) { error = at + ": " + std::string(kRevRule); return false; }
        if (!p.subfolder.empty() && !relative_ok(p.subfolder)) { error = at + ": subfolder must be a relative path inside the repository"; return false; }
        if (const Value* e = row.find("engine")) {
            const Value* compatible = e->type() == Type::Object ? e->find("compatible") : nullptr;
            const Value* layouts = e->type() == Type::Object ? e->find("abi_layouts") : nullptr;
            if (e->type() != Type::Object || (compatible == nullptr && layouts == nullptr) || (compatible != nullptr && !range_of(compatible, p.engine)))
                { error = at + ": engine holds compatible {from, below}, abi_layouts or both"; return false; }
            p.has_engine = compatible != nullptr;
            if (layouts != nullptr) {
                if (!string_list(*layouts) || !std::ranges::all_of(layouts->as_array(), [](const Value& x) { return hex_ok(x.as_string(), {16}); })) { error = at + ": abi_layouts must be a list of layouts of 16 hex digits"; return false; }
                for (const Value& l : layouts->as_array()) p.abi_layouts.push_back(l.as_string());
            }
        }
        if (!requirements_of(row.find("dependencies"), p.dependencies, at, error)) return false;
        if (const Value* x = row.find("tool_files"))
            if (std::string why; !tool_files_of(*x, p.tool_files, why)) { error = at + ": " + why; return false; }
        if (!out.packages.empty() && out.packages.back().name >= p.name) { error = "packages.lock.json: packages are not sorted by name or name one twice (" + p.name + ")"; return false; }
        out.packages.push_back(std::move(p));
    }
    std::vector<std::string> names = out.order;
    std::ranges::sort(names);
    if (names.size() != out.packages.size() || !std::ranges::equal(names, out.packages, {}, {}, &LockedPackage::name)) { error = "packages.lock.json: order does not name each package once"; return false; }
    std::set<std::string> placed;
    for (const std::string& name : out.order) {
        for (const PackageRequirement& r : locked_package(out, name)->dependencies)
            if (!placed.contains(r.name)) { error = "packages.lock.json: " + name + " stands before its dependency " + r.name + " in order, or the lock does not hold it"; return false; }
        placed.insert(name);
    }
    return true;
}

std::string write_package_lock(const PackageLock& lock) {
    Array packages;
    for (const LockedPackage& p : lock.packages) {
        Object o{{"name", Value(p.name)}, {"version", Value(p.version)}, {"source", Value(p.source)}};
        const auto add = [&o](std::string_view key, const std::string& value) { if (!value.empty()) o.emplace_back(std::string(key), Value(value)); };
        add("class", p.cls); add("location", p.location); add("file", p.file); add("sha256", p.sha256);
        if (p.source == "feed") o.emplace_back("size", Value(p.size));
        add("git", p.git); add("rev", p.rev); add("subfolder", p.subfolder); add("commit", p.commit); add("path", p.path);
        add("tree", p.tree); add("prefix", p.prefix);
        if (p.has_engine || !p.abi_layouts.empty()) {
            Object engine;
            if (p.has_engine) engine.emplace_back("compatible", range_value(p.engine));
            Array layouts;
            for (const std::string& l : p.abi_layouts) layouts.emplace_back(l);
            engine.emplace_back("abi_layouts", Value(std::move(layouts)));
            o.emplace_back("engine", Value(std::move(engine)));
        }
        add("cmake_module", p.cmake_module);
        if (!p.tool_files.empty()) {
            Array files;
            for (const PackageToolFile& f : p.tool_files) files.emplace_back(Object{{"ending", Value(f.ending)}, {"name", Value(f.name)}});
            o.emplace_back("tool_files", Value(std::move(files)));
        }
        if (!p.dependencies.empty()) o.emplace_back("dependencies", requirements_value(p.dependencies));
        packages.emplace_back(std::move(o));
    }
    Array order;
    for (const std::string& n : lock.order) order.emplace_back(n);
    const Value doc(Object{{"format", Value("jage-package-lock")}, {"version", Value(kLockFormatVersion)}, {"roots", Value(lock.roots)},
                           {"order", Value(std::move(order))}, {"packages", Value(std::move(packages))}});
    return core::json::write(doc);
}

const LockedPackage* locked_package(const PackageLock& lock, std::string_view name) {
    const auto it = std::ranges::find(lock.packages, name, &LockedPackage::name);
    return it == lock.packages.end() ? nullptr : &*it;
}

bool git_source_ok(std::string_view url, std::string& why) {
    if (url.empty() || url.starts_with('-')) { why = "a git source is a URL that does not begin with -"; return false; }
    if (std::ranges::any_of(url, [](char c) { return static_cast<unsigned char>(c) <= ' ' || c == 0x7f; })) { why = "a git source holds no space or control character"; return false; }
    if (url.find_first_of("?#") != std::string_view::npos) { why = "a git source holds no query and no fragment"; return false; }
    constexpr std::string_view kForms = "a git source is https://, ssh://, file:// or user@host:path";
    const std::size_t scheme = url.find("://");
    if (scheme == std::string_view::npos) {
        const std::size_t at = url.find('@'), colon = url.find(':');
        const bool scp = at != std::string_view::npos && colon != std::string_view::npos && at > 0 && colon > at + 1 && colon + 1 < url.size() && url.substr(0, colon).find('/') == std::string_view::npos;
        if (!scp) { why = kForms; return false; }
        if (url[at + 1] == '-') { why = "a git source's host does not begin with -"; return false; }
        return true;
    }
    const std::string_view kind = url.substr(0, scheme);
    if (kind != "https" && kind != "ssh" && kind != "file") { why = std::string(kForms) + ", and " + std::string(kind) + ":// is none of them"; return false; }
    if (std::string path; kind == "file" && !platform::file_url_path(url, path, why)) return false;
    const std::string_view rest = url.substr(scheme + 3);
    const std::string_view authority = rest.substr(0, rest.find('/'));
    const std::size_t at = authority.rfind('@');
    if (authority.substr(at == std::string_view::npos ? 0 : at + 1).starts_with('-')) { why = "a git source's host does not begin with -"; return false; }
    if (at == std::string_view::npos) return true;
    if (kind == "https") { why = "an https git source names no user: git's credential helper gives the login"; return false; }
    if (authority.substr(0, at).find(':') != std::string_view::npos) { why = "a git source holds no password"; return false; }
    return true;
}

std::string package_roots_hash(const Value& dependencies) {
    std::vector<std::pair<std::string, Value>> rows;
    if (dependencies.type() == Type::Array)
        for (const Value& row : dependencies.as_array()) {
            Object o{{"name", Value(text_of(row, "name"))}};
            if (const Value* r = row.find("range")) o.emplace_back("range", Value(Object{{"from", Value(text_of(*r, "from"))}, {"below", Value(text_of(*r, "below"))}}));
            for (const std::string_view key : {"git", "rev", "subfolder", "path", "feed"})
                if (row.find(key) != nullptr) o.emplace_back(std::string(key), Value(text_of(row, key)));
            rows.emplace_back(text_of(row, "name"), Value(std::move(o)));
        }
    std::ranges::sort(rows, {}, &std::pair<std::string, Value>::first);
    Array canonical;
    for (auto& [name, row] : rows) canonical.push_back(std::move(row));
    return core::sha256(core::json::write_line(Value(std::move(canonical)))).hex();
}

PackageEngine running_package_engine() {
    char layout[17];
    std::snprintf(layout, sizeof layout, "%016" PRIx64, scripting::kAbiLayout);
    return {std::string(core::version_name()), layout};
}

bool check_dependency_rows(const Value& rows, std::string& error) {
    if (rows.type() != Type::Array) { error = "project.json: dependencies must be an array"; return false; }
    std::set<std::string> names;
    for (const Value& row : rows.as_array()) {
        if (row.type() != Type::Object) { error = "project.json: a dependency must be an object"; return false; }
        const std::string name = text_of(row, "name");
        const std::string at = "project.json: dependency " + name;
        if (!name_ok(name)) { error = "project.json: a dependency needs a package name (lower-case letter first, at most 48 characters)"; return false; }
        if (!names.insert(name).second) { error = at + " is named twice"; return false; }
        const int sources = (row.find("range") != nullptr) + (row.find("git") != nullptr) + (row.find("path") != nullptr);
        if (sources != 1) { error = at + " names " + std::to_string(sources) + " sources: a row has exactly one of range, git and path"; return false; }
        PackageRange range;
        if (row.find("range") != nullptr && !range_of(row.find("range"), range)) { error = at + " needs a range {\"from\", \"below\"} of two versions, from below below"; return false; }
        if (row.find("feed") != nullptr && (row.find("range") == nullptr || text_of(row, "feed").empty())) { error = at + ": feed goes with a range and names a feed location"; return false; }
        if (const Value* x = row.find("feed"); x != nullptr && (x->type() != Type::String || !location_ok(x->as_string()) || x->as_string().starts_with('-')))
            { error = at + ": feed must be a location without a password, a query or a leading -"; return false; }
        if (const Value* x = row.find("git")) {
            std::string why;
            if (x->type() != Type::String || !git_source_ok(x->as_string(), why)) { error = at + ": git: " + (why.empty() ? std::string("must be text") : why); return false; }
        }
        for (const std::string_view key : {"rev", "subfolder"})
            if (const Value* x = row.find(key); x != nullptr && (row.find("git") == nullptr || x->type() != Type::String || x->as_string().empty() || x->as_string().starts_with('-') ||
                                                                 std::ranges::any_of(x->as_string(), [](char c) { return static_cast<unsigned char>(c) <= ' ' || c == 0x7f; })))
                { error = at + ": " + std::string(key) + " goes with git and is text without a leading -, a space or a control character"; return false; }
        if (const Value* x = row.find("subfolder"); x != nullptr && !relative_ok(x->as_string())) { error = at + ": subfolder must be a relative path inside the repository"; return false; }
        if (const Value* x = row.find("rev"); x != nullptr && !rev_ok(x->as_string())) { error = at + ": " + std::string(kRevRule); return false; }
        if (const Value* x = row.find("path")) {
            const std::string path = x->type() == Type::String ? x->as_string() : std::string();
            if (path.empty() || platform::is_absolute(path, platform::PathForm::Windows) || path.find('\\') != std::string::npos || path.find(':') != std::string::npos)
                { error = at + ": path must be relative to the project, with forward slashes"; return false; }
        }
        if (const Value* x = row.find("prefix"); x != nullptr && (x->type() != Type::String || !name_ok(x->as_string()))) { error = at + ": prefix must be one path segment of lower-case letters, digits, hyphens or underscores"; return false; }
        if (const Value* x = row.find("ios_plist_grants")) {
            std::set<std::string> granted;
            if (x->type() != Type::Array || x->as_array().empty()) { error = at + ": ios_plist_grants must be a list of Info.plist key names"; return false; }
            for (const Value& g : x->as_array())
                if (g.type() != Type::String || g.as_string().empty() || !granted.insert(g.as_string()).second) { error = at + ": ios_plist_grants names each key once, as text"; return false; }
        }
        if (const Value* x = row.find("overrides")) {
            if (x->type() != Type::Array) { error = at + ": overrides must be an array"; return false; }
            for (const Value& o : x->as_array())
                if (o.type() != Type::String || !relative_ok(o.as_string())) { error = at + ": an override must be an exact relative asset path"; return false; }
        }
    }
    return true;
}

bool package_lock_matches_rows(std::string_view project, const Value& dependencies, const PackageLock& lock, std::string& reason) {
    if (lock.roots != package_roots_hash(dependencies)) { reason = "project.json's dependencies changed since the lock was written"; return false; }
    for (const LockedPackage& p : lock.packages) {
        if (p.source == "path") {
            PackageDescriptor d;
            std::string why;
            const std::string folder = locked_package_folder(project, p);
            if (!p.tool_files.empty() && !folder.empty() && !platform::exists(folder)) continue;
            if (folder.empty() || !read_package_descriptor(folder, d, why)) { reason = "the path package " + p.name + " cannot be read (" + why + ")"; return false; }
            if (d.version != p.version) { reason = "the path package " + p.name + " is " + d.version + " now, the lock holds " + p.version; return false; }
            if (!same_requirements(d.dependencies, p.dependencies)) { reason = "the dependencies of the path package " + p.name + " changed"; return false; }
            if (d.prefix != p.prefix) { reason = "the prefix of the path package " + p.name + " changed"; return false; }
            if (d.has_engine != p.has_engine || d.engine.from != p.engine.from || d.engine.below != p.engine.below) { reason = "the engine range of the path package " + p.name + " changed"; return false; }
            if (d.tool_files != p.tool_files) { reason = "the tool_files of the path package " + p.name + " changed"; return false; }
        }
    }
    return true;
}

bool package_lock_current(std::string_view project, const Value& dependencies, const PackageLock& lock, const PackageEngine& engine, std::string& reason) {
    if (!package_lock_matches_rows(project, dependencies, lock, reason)) return false;
    for (const LockedPackage& p : lock.packages) {
        if (p.has_engine && !version_in_range(engine.version, p.engine)) {
            reason = p.name + " " + p.version + " is for engine " + range_text(p.engine) + ", this engine is " + engine.version;
            return false;
        }
        if (!p.abi_layouts.empty() && std::ranges::find(p.abi_layouts, engine.layout) == p.abi_layouts.end()) {
            reason = p.name + " " + p.version + " holds modules for other gameplay ABI layouts than this engine's " + engine.layout;
            return false;
        }
    }
    return true;
}

std::string package_store_directory() {
    std::string configured;
    const std::string base = platform::get_env("JAGE_PACKAGES_DIR", configured) && !configured.empty() ? configured : platform::join(platform::engine_local_data_directory(), "packages");
    const std::string folder = platform::normalize_as_used(platform::is_absolute(base) ? base : platform::join(platform::current_directory(), base));
    if (platform::confined()) platform::admit_engine_reads(folder);  // package contents, nothing of the user
    const std::string resolved = platform::resolved_path(folder);
    return resolved.empty() ? folder : platform::normalize_as_used(resolved);
}

std::string locked_package_folder(std::string_view project, const LockedPackage& p) {
    if (p.source == "path") {
        if (p.path.empty() || platform::is_absolute(p.path, platform::PathForm::Windows) || p.path.find('\\') != std::string::npos || p.path.find(':') != std::string::npos) return {};
        return platform::normalize(platform::join(project, p.path));
    }
    if (p.source == "git") return platform::join(platform::join(platform::join(package_store_directory(), "_git"), p.name), p.commit);
    return platform::join(platform::join(package_store_directory(), p.name), p.version + "+" + p.tree.substr(0, 12));
}

bool read_project_packages(std::string_view project, ProjectPackages& out, std::string& error) {
    out = ProjectPackages{};
    const std::string file = platform::join(project, "project.json");
    if (!platform::exists(file)) return true;
    if (!json_object_file(file, out.document, error)) return false;
    const Value* legacy = out.document.find("packages");
    const Value* rows = out.document.find("dependencies");
    if (legacy != nullptr && rows != nullptr) { error = "project.json has both packages and dependencies: jage package migrate moves the packages rows into dependencies"; return false; }
    if (legacy != nullptr) { out.mode = ProjectPackages::Mode::Legacy; out.rows = *legacy; return true; }
    if (rows == nullptr) return true;
    out.mode = ProjectPackages::Mode::Dependencies;
    out.rows = *rows;
    if (!check_dependency_rows(out.rows, error)) return false;
    const std::string lock = platform::join(project, kPackageLockFile);
    if (!platform::exists(lock)) return true;
    std::string text;
    if (!platform::read_text(lock, text)) { error = "cannot read " + lock; return false; }
    bool other_version = false;
    if (parse_package_lock(text, out.lock, out.lock_error, &other_version)) { out.has_lock = true; return true; }
    if (other_version) { error = out.lock_error; return false; }
    out.lock = PackageLock{};
    return true;
}

}  // namespace jage::assets
