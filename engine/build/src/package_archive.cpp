// Project package archives: the manifest of the kind package, pack, an archive's checks (manual 45, "The archive").
#include "jage/build/package_archive.hpp"

#include <algorithm>
#include <initializer_list>
#include <map>
#include <set>

#include "json_members.hpp"
#include "package_internal.hpp"
#include "jage/build/build.hpp"
#include "jage/build/pack.hpp"
#include "jage/core/sha256.hpp"
#include "jage/core/version.hpp"
#include "jage/platform/file.hpp"
#include "jage/scripting/abi_layout.hpp"

namespace jage::build {
namespace {

using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;

constexpr std::string_view kManifestFormat = kArchiveNames.format;
constexpr std::size_t kMaxPathLength = assets::kMaxPackagePathLength;
constexpr std::string_view kAbiSlot = "{abi}";
constexpr std::string_view kContentOrder[] = {"project", "assemblies", "assets", "android_java", "native_libraries", "server_native_libraries", "modules", "cmake_module", "tool_parts", "build_steps"};

std::string packed(std::string_view path) { return std::string(kPackageFolder) + "/" + std::string(path); }
std::string unpacked(std::string_view path) { return std::string(path.substr(kPackageFolder.size() + 1)); }

std::string folded(std::string_view s) {
    std::string out(s);
    for (char& c : out) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return out;
}
std::string text_of(const Value& v, std::string_view key) {
    const Value* x = v.find(key);
    return x != nullptr && x->type() == Type::String ? x->as_string() : std::string();
}
std::string joined(const std::vector<std::string>& items) {
    std::string out;
    for (const std::string& s : items) out += (out.empty() ? "" : ", ") + s;
    return out;
}

// a path below a package as every system can hold it: the platform's rule in its Windows form, already folded, within the length bound
bool relative_path(std::string_view path, std::size_t max = kMaxPathLength) {
    std::string folded_path, ignored;
    return !path.empty() && path.size() <= max && platform::fold_relative(path, folded_path, ignored, platform::FolderItself::Refused, platform::PathForm::Windows) &&
           folded_path == path;
}
// the archive's own entries, which no file at the package's root may be named under case folding
bool reserved_name(std::string_view path) { return kArchiveNames.meta(folded(path)); }
std::string reserved_refusal(std::string_view path) {
    return std::string(path) + " at its root is the name of an archive's manifest, which a package folder may not hold";
}

// Every member of an object one of `known`, each once: the manifest holds the set it was written with and nothing else.
bool members_known(const Value& v, std::initializer_list<std::string_view> known, const std::string& where, std::string& error) {
    std::set<std::string_view> seen;
    for (const auto& [key, value] : v.as_object()) {
        (void)value;
        if (std::ranges::find(known, std::string_view(key)) == known.end()) { error = where + " has the member " + key + ", which a project package manifest does not hold"; return false; }
        if (!seen.insert(key).second) { error = where + " has the member " + key + " twice"; return false; }
    }
    return true;
}

Value strings_json(const std::vector<std::string>& items) {
    Array a;
    for (const std::string& s : items) a.emplace_back(s);
    return Value(std::move(a));
}
Value range_json(const assets::PackageRange& r) { return Value(Object{{"from", Value(r.from)}, {"below", Value(r.below)}}); }
Value requirements_json(const std::vector<assets::PackageRequirement>& rows) {
    Array a;
    for (const assets::PackageRequirement& r : rows) a.emplace_back(Object{{"name", Value(r.name)}, {"range", range_json(r.range)}});
    return Value(std::move(a));
}

// a list of texts, sorted and each once when `sorted`
bool strings_from(const Value* v, std::vector<std::string>& out, bool sorted) {
    out.clear();
    if (v == nullptr || v->type() != Type::Array) return false;
    for (const Value& x : v->as_array()) {
        if (x.type() != Type::String || x.as_string().empty()) return false;
        if (sorted && !out.empty() && !(out.back() < x.as_string())) return false;
        out.push_back(x.as_string());
    }
    return true;
}
bool range_from(const Value* v, assets::PackageRange& r) {
    if (v == nullptr || v->type() != Type::Object || v->as_object().size() != 2) return false;
    r = {text_of(*v, "from"), text_of(*v, "below")};
    std::string a, b;
    return assets::parse_package_version(r.from, a) && a == r.from && assets::parse_package_version(r.below, b) && b == r.below && assets::compare_package_versions(r.from, r.below) < 0;
}
bool requirements_from(const Value* v, std::vector<assets::PackageRequirement>& out) {
    out.clear();
    if (v == nullptr) return true;
    if (v->type() != Type::Array) return false;
    for (const Value& row : v->as_array()) {
        assets::PackageRequirement r;
        if (row.type() != Type::Object || row.as_object().size() != 2 || !assets::plain_package_text(r.name = text_of(row, "name")) || !range_from(row.find("range"), r.range)) return false;
        out.push_back(std::move(r));
    }
    std::ranges::sort(out, {}, &assets::PackageRequirement::name);
    return std::ranges::adjacent_find(out, {}, &assets::PackageRequirement::name) == out.end();
}
bool same_requirements(const std::vector<assets::PackageRequirement>& a, const std::vector<assets::PackageRequirement>& b) {
    return std::ranges::equal(a, b, [](const auto& x, const auto& y) { return x.name == y.name && x.range.from == y.range.from && x.range.below == y.range.below; });
}

// The descriptor's facts the manifest repeats, as package/package.json states them.
bool descriptor_matches(const Value& d, const PackageManifest& m, std::string& error) {
    assets::PackageRange compatible;
    std::vector<assets::PackageRequirement> deps;
    std::vector<std::string> platforms, content;
    if (const Value* v = d.find("platforms"); v != nullptr && strings_from(v, platforms, false)) std::ranges::sort(platforms);
    for (const std::string_view key : kContentOrder) if (d.find(key) != nullptr) content.emplace_back(key);
    const Value* engine = d.find("engine");
    const std::string prefix = d.find("prefix") != nullptr ? text_of(d, "prefix") : text_of(d, "name");
    std::string differs;
    if (text_of(d, "name") != m.name) differs = "name";
    else if (text_of(d, "version") != m.version) differs = "version";
    else if (prefix != m.prefix) differs = "prefix";
    else if (engine == nullptr || !range_from(engine->find("compatible"), compatible) || compatible.from != m.compatible.from || compatible.below != m.compatible.below) differs = "engine.compatible";
    else if (!requirements_from(d.find("dependencies"), deps) || !same_requirements(deps, m.dependencies)) differs = "dependencies";
    else if (text_of(d, "licence") != m.licence) differs = "licence";
    else if (platforms != m.platforms) differs = "platforms";
    else if (content != m.parts.content) differs = "parts.content";
    if (differs.empty()) return true;
    error = "the manifest's " + differs + " is not that of package/package.json";
    return false;
}

// The module paths of a descriptor's `modules`, every key's list in key order.
std::vector<std::string> module_paths(const Value& d) {
    std::vector<std::string> out;
    const Value* modules = d.find("modules");
    if (modules == nullptr || modules->type() != Type::Object) return out;
    for (const auto& [key, list] : modules->as_object()) {
        (void)key;
        if (list.type() == Type::Array)
            for (const Value& x : list.as_array()) if (x.type() == Type::String && !x.as_string().starts_with("tool:")) out.push_back(x.as_string());
    }
    return out;
}
std::string with_layout(std::string_view path, std::string_view layout) {
    std::string out(path);
    const std::size_t at = out.find(kAbiSlot);
    return at == std::string::npos ? out : out.replace(at, kAbiSlot.size(), layout);
}

// One package's walk: files in byte order, what the C# build leaves out listed instead, links refused.
struct Walk {
    std::string root, name;
    std::vector<std::string> files, left_out;
    std::map<std::string, std::string> spellings;  // a path and every folder above it, case-folded, to the spelling first seen
};
bool spelled_once(Walk& w, const std::string& path, std::string& error) {
    for (std::size_t end = path.find('/'); ; end = path.find('/', end + 1)) {
        const std::string part = end == std::string::npos ? path : path.substr(0, end);
        const auto [at, fresh] = w.spellings.emplace(folded(part), part);
        if (!fresh && at->second != part) { error = "package " + w.name + ": " + at->second + " and " + part + " are one path under case folding, which a package may not hold"; return false; }
        if (end == std::string::npos) return true;
    }
}
bool walk(Walk& w, const std::string& rel, std::string& error) {
    std::vector<platform::FileInfo> entries;
    const std::string here = rel.empty() ? w.root : platform::join(w.root, rel);
    if (!platform::list_directory(here, entries)) { error = "cannot list " + here; return false; }
    const bool project_folder = std::any_of(entries.begin(), entries.end(), [](const platform::FileInfo& e) { return !e.directory && e.name.ends_with(".csproj"); });
    for (const platform::FileInfo& e : entries) {
        const std::string path = rel.empty() ? e.name : rel + "/" + e.name;
        if (assets::csharp_build_leaves_out(e.name, e.directory, project_folder)) { w.left_out.push_back(path + (e.directory ? "/" : "")); continue; }
        if (e.link) { error = "package " + w.name + ": " + path + " is a link, which a package may not hold"; return false; }
        if (rel.empty() && reserved_name(path)) { error = "package " + w.name + ": " + reserved_refusal(path); return false; }
        if (path.size() > kMaxPathLength) { error = "package " + w.name + ": " + path + " is longer than 120 characters"; return false; }
        if (!relative_path(path)) { error = "package " + w.name + ": the name " + path + " is no path every system can hold (rule W of manual 04)"; return false; }
        if (!spelled_once(w, path, error)) return false;
        if (e.directory) { if (!walk(w, path, error)) return false; continue; }
        w.files.push_back(path);
    }
    return true;
}

bool packed_file(const std::vector<std::string>& files, std::string_view path) { return std::binary_search(files.begin(), files.end(), path); }

// The archive-only keys of the descriptor: their form, and every path a file the archive holds.
bool check_archive_keys(const Value& d, const std::string& name, const std::vector<std::string>& files, std::vector<std::string>& platforms, std::vector<std::string>& native,
                      std::string& error) {
    const auto refuse = [&](const std::string& why) { error = "package " + name + ": " + why; return false; };
    const auto file_key = [&](const Value* v, std::string_view key, std::string_view ending) {
        if (v->type() != Type::String || !packed_file(files, v->as_string()) || !v->as_string().ends_with(ending))
            return refuse(std::string(key) + " must name a file of the package" + (ending.empty() ? std::string() : " ending in " + std::string(ending)));
        return true;
    };
    if (const Value* v = d.find("notices"); v != nullptr && !file_key(v, "notices", "")) return false;
    if (const Value* v = d.find("tests"); v != nullptr && !file_key(v, "tests", ".csproj")) return false;
    if (const Value* v = d.find("platforms")) {
        std::vector<std::string> list;
        if (!strings_from(v, list, false) || list.empty() || !std::ranges::all_of(list, [](const std::string& p) { return assets::plain_package_text(p, 64); }))
            return refuse("platforms must be a list of platform names");
        std::ranges::sort(list);
        if (std::ranges::adjacent_find(list) != list.end()) return refuse("platforms names a platform twice");
        platforms = std::move(list);
    }
    if (const Value* v = d.find("assemblies")) {
        std::vector<std::string> list;
        if (!strings_from(v, list, false) || list.empty()) return refuse("assemblies must be a list of .dll files of the package");
        for (const std::string& f : list) if (!packed_file(files, f) || !assets::assembly_file(f)) return refuse("assemblies names " + f + ", which is no .dll file of the package");
    }
    std::set<std::string> keys;
    for (const std::string_view member : {std::string_view("native_libraries"), std::string_view("server_native_libraries"), std::string_view("modules")}) {
        const Value* v = d.find(member);
        if (v == nullptr) continue;
        if (v->type() != Type::Object || v->as_object().empty()) return refuse(std::string(member) + " must be an object of native keys to lists of files");
        for (const auto& [key, list] : v->as_object()) {
            std::vector<std::string> paths;
            if (!is_native_library_key(key)) return refuse(std::string(member) + " names the key " + key + ", which is no native library key");
            if (!strings_from(&list, paths, false) || paths.empty()) return refuse(std::string(member) + " " + key + " must be a list of files");
            for (const std::string& f : paths) {
                if (f.starts_with("tool:")) {
                    const std::size_t slash = f.find('/', 5);
                    const std::string id = slash == std::string::npos ? std::string() : f.substr(5, slash - 5);
                    const std::string path = slash == std::string::npos ? std::string() : f.substr(slash + 1);
                    const Value* pinned = d.find("tool_parts");
                    const Value* parts = pinned != nullptr ? pinned->find("parts") : nullptr;
                    if (id.empty() || !assets::native_path_rule(path).empty() || parts == nullptr || parts->type() != Type::Array ||
                        std::ranges::none_of(parts->as_array(), [&](const Value& part) {
                            const Value* part_id = part.find("id"), *pins = part.find("files");
                            return part_id != nullptr && part_id->type() == Type::String && part_id->as_string() == id && pins != nullptr && pins->find(path) != nullptr;
                        })) return refuse(std::string(member) + " names " + f + ", which is no file of a pinned tool part");
                    continue;
                }
                const std::size_t slot = f.find(kAbiSlot);
                const bool abi = member == "modules" && slot != std::string::npos;
                if (abi && (f.find(kAbiSlot, slot + 1) != std::string::npos || (slot != 0 && f[slot - 1] != '/') || f.size() == slot + kAbiSlot.size() || f[slot + kAbiSlot.size()] != '/'))
                    return refuse("modules names " + f + ": {abi} stands once, as a whole folder name");
                if (const std::string why = assets::native_path_rule(with_layout(f, "abi")); !why.empty()) return refuse("package.json's " + std::string(member) + " " + key + " names " + f + ", which " + why);
                if (!abi && !packed_file(files, f)) return refuse(std::string(member) + " names " + f + ", which is no file of the package");
            }
            keys.insert(key);
        }
    }
    native.assign(keys.begin(), keys.end());
    if (const Value* v = d.find("ios")) {
        if (v->type() != Type::Object) return refuse("ios must be an object with plist and usage");
        for (const auto& [key, value] : v->as_object()) {
            if (key == "plist") { if (!file_key(&value, "ios.plist", ".json")) return false; }
            else if (key == "usage") {
                if (value.type() != Type::Object || !std::ranges::all_of(value.as_object(), [](const auto& e) { return e.second.type() == Type::String && !e.second.as_string().empty(); }))
                    return refuse("ios.usage must be an object of usage texts");
            } else return refuse("ios has the member " + key + ", which is neither plist nor usage");
        }
    }
    if (const Value* v = d.find("cmake_module")) {
        if (v->type() != Type::String || !packed_file(files, v->as_string() + "/jage_module.cmake")) return refuse("cmake_module must name a folder of the package that holds jage_module.cmake");
    }
    return true;
}

// The one layout a built module's bytes name, or a refusal that names the file.
bool module_layout(const std::string& root, const std::string& name, const std::string& path, std::string& layout, std::string& error) {
    std::vector<std::uint8_t> bytes;
    if (!platform::read_file(platform::join(root, path), bytes)) { error = "cannot read " + platform::join(root, path); return false; }
    const std::vector<std::string> found = abi_layout_markers(bytes);
    if (found.empty()) { error = "package " + name + ": the module " + path + " carries no gameplay ABI layout marker: build it with this engine's gameplay.hpp"; return false; }
    if (found.size() > 1) { error = "package " + name + ": the module " + path + " names the gameplay ABI layouts " + joined(found) + ", a module is built for one"; return false; }
    layout = found.front();
    return true;
}

// Every layout the modules are built for: one folder per layout where a path holds {abi}, else the markers, which agree.
bool module_layouts(const std::string& root, const std::string& name, const std::vector<std::string>& paths, const std::vector<std::string>& files, std::vector<std::string>& out,
                    std::string& error) {
    std::set<std::string> layouts;
    const bool any_slot = std::ranges::any_of(paths, [](const std::string& p) { return p.find(kAbiSlot) != std::string::npos; });
    if (any_slot && !std::ranges::all_of(paths, [](const std::string& p) { return p.find(kAbiSlot) != std::string::npos; })) {
        error = "package " + name + ": modules mixes paths with and without {abi}: one version holds every module per layout, or one layout for all";
        return false;
    }
    if (!any_slot) {
        for (const std::string& p : paths) {
            std::string layout;
            if (!module_layout(root, name, p, layout, error)) return false;
            layouts.insert(layout);
        }
        if (layouts.size() > 1) { error = "package " + name + ": its modules are built for the layouts " + joined({layouts.begin(), layouts.end()}) + ": name them with {abi}"; return false; }
        out.assign(layouts.begin(), layouts.end());
        return true;
    }
    for (const std::string& p : paths) {
        const std::string before = p.substr(0, p.find(kAbiSlot));
        for (const std::string& f : files)
            if (f.starts_with(before) && f.size() > before.size() + 17 && f[before.size() + 16] == '/' && assets::lower_hex(std::string_view(f).substr(before.size(), 16), 16))
                layouts.insert(f.substr(before.size(), 16));
    }
    if (layouts.empty()) { error = "package " + name + ": modules names " + paths.front() + ", and no layout folder of 16 hex digits holds it"; return false; }
    for (const std::string& layout : layouts)
        for (const std::string& p : paths) {
            const std::string file = with_layout(p, layout);
            if (!packed_file(files, file)) { error = "package " + name + ": the layout folder " + layout + " lacks " + file + ": every layout folder holds every module"; return false; }
            std::string built;
            if (!module_layout(root, name, file, built, error)) return false;
            if (built != layout) { error = "package " + name + ": the module " + file + " is built for the layout " + built + ", its folder names " + layout; return false; }
        }
    out.assign(layouts.begin(), layouts.end());
    return true;
}

bool parts_from(const Value* v, PackageParts& out) {
    if (v == nullptr || v->type() != Type::Object) return false;
    const Value* assets = v->find("assets");
    const Value* bytes = v->find("asset_bytes");
    if (!strings_from(v->find("content"), out.content, false) || !strings_from(v->find("native"), out.native, true) || assets == nullptr || assets->type() != Type::Int ||
        assets->as_int() < 0 || bytes == nullptr || bytes->type() != Type::Int || bytes->as_int() < 0)
        return false;
    out.assets = static_cast<std::uint64_t>(assets->as_int());
    out.asset_bytes = static_cast<std::uint64_t>(bytes->as_int());
    return std::ranges::all_of(out.content, [](const std::string& c) { return std::ranges::find(kContentOrder, c) != std::end(kContentOrder); }) &&
           std::ranges::all_of(out.native, [](const std::string& k) { return is_native_library_key(k); });
}

// The module files of a descriptor carry markers of the manifest's layouts: per {abi} folder its own, else one of the set.
bool check_archive_modules(const ZipTree& zip, const Value& d, const PackageManifest& m, std::string& error) {
    const std::vector<std::string> paths = module_paths(d);
    if (paths.empty() != m.abi_layouts.empty()) {
        error = paths.empty() ? "the manifest names the gameplay ABI layouts " + joined(m.abi_layouts) + ", and the descriptor names no module"
                              : "the descriptor names modules, and the manifest's abi_layouts is empty";
        return false;
    }
    for (const std::string& p : paths) {
        const bool slot = p.find(kAbiSlot) != std::string::npos;
        const std::vector<std::string> layouts = slot ? m.abi_layouts : std::vector<std::string>{std::string()};
        for (const std::string& layout : layouts) {
            const std::string file = packed(with_layout(p, layout));
            std::vector<std::uint8_t> bytes;
            if (!zip.read(file, bytes)) { error = "the archive lacks the module " + file + " its descriptor names"; return false; }
            const std::vector<std::string> found = abi_layout_markers(bytes);
            const bool ok = found.size() == 1 && (slot ? found.front() == layout : std::ranges::find(m.abi_layouts, found.front()) != m.abi_layouts.end());
            if (!ok) { error = "the module " + file + " names the layouts " + (found.empty() ? std::string("none") : joined(found)) + ", which are not the manifest's abi_layouts"; return false; }
        }
    }
    return true;
}

// a path with its longest existing head resolved through links, the rest as written
std::string resolved_or_lexical(std::string_view path) {
    std::string head = platform::normalize_as_used(path), tail;
    for (;;) {
        const std::string resolved = platform::resolved_path(head);
        if (!resolved.empty()) return tail.empty() ? resolved : platform::join(resolved, tail);
        const std::string parent(platform::parent_path(head));
        if (parent.empty() || parent == head) return platform::normalize_as_used(path);
        const std::string leaf(platform::file_name(head));
        tail = tail.empty() ? leaf : leaf + "/" + tail;
        head = parent;
    }
}

}  // namespace

std::string write_package_manifest(const PackageManifest& m) {
    Array files;
    for (const ExportFile& f : m.files) {
        Object o{{"path", Value(f.path)}, {"size", Value(f.size)}, {"sha256", Value(f.sha256)}};
        if (f.executable) o.emplace_back("executable", Value(true));
        files.emplace_back(std::move(o));
    }
    Object engine{{"version", Value(m.engine_version)}, {"commit", Value(m.engine_commit)}, {"compatible", range_json(m.compatible)}, {"abi_layouts", strings_json(m.abi_layouts)}};
    Object o{{"format", Value(kArchiveNames.format)}, {"version", Value(kPackageFormat)}, {"kind", Value(kKindPackage)}, {"name", Value(m.name)}, {"package_version", Value(m.version)},
             {"class", Value(m.access)}, {"licence", Value(m.licence)}, {"prefix", Value(m.prefix)}, {"engine", Value(std::move(engine))}, {"platforms", strings_json(m.platforms)},
             {"dependencies", requirements_json(m.dependencies)}, {"parts", package_parts_json(m.parts)}, {"files", Value(std::move(files))}};
    return core::json::write(Value(std::move(o)));
}

bool read_package_manifest(std::string_view text, PackageManifest& m, std::string& error) {
    m = PackageManifest{};
    const std::string where("the package's manifest");
    Value v;
    core::json::ParseError pe;
    if (!core::json::parse(text, v, pe) || v.type() != Type::Object) { error = where + " is no JSON object"; return false; }
    std::string format, kind;
    std::int64_t version = 0;
    if (!detail::string_member(v, "format", where, format, error) || !detail::int_member(v, "version", where, version, error) || !detail::string_member(v, "kind", where, kind, error)) return false;
    if (format != kManifestFormat) { error = where + " is no " + std::string(kManifestFormat); return false; }
    if (kind != kKindPackage) { error = where + " is of the kind " + kind + ": jage package reads project packages, jage export and jage engine the others"; return false; }
    if (version != kPackageFormat) { error = where + " is format version " + std::to_string(version) + ", this engine reads project packages of version " + std::to_string(kPackageFormat); return false; }
    if (!members_known(v, {"format", "version", "kind", "name", "package_version", "class", "licence", "prefix", "engine", "platforms", "dependencies", "parts", "files"}, where, error))
        return false;
    const auto bad = [&](std::string_view member) { error = where + " has no valid " + std::string(member); return false; };
    m.name = text_of(v, "name");
    m.version = text_of(v, "package_version");
    m.access = text_of(v, "class");
    m.licence = text_of(v, "licence");
    m.prefix = text_of(v, "prefix");
    std::string normalized;
    if (!assets::plain_package_text(m.name)) return bad("name");
    if (!assets::parse_package_version(m.version, normalized) || normalized != m.version) return bad("package_version");
    if (!valid_access_class(m.access, error)) return false;
    if (m.licence.empty()) return bad("licence");
    if (!assets::plain_package_text(m.prefix)) return bad("prefix");
    const Value* engine = v.find("engine");
    if (engine == nullptr || engine->type() != Type::Object) return bad("engine");
    if (!members_known(*engine, {"version", "commit", "compatible", "abi_layouts"}, where + " engine", error)) return false;
    m.engine_version = text_of(*engine, "version");
    m.engine_commit = text_of(*engine, "commit");
    if (m.engine_version.empty() || m.engine_commit.empty() || !range_from(engine->find("compatible"), m.compatible)) return bad("engine");
    if (!strings_from(engine->find("abi_layouts"), m.abi_layouts, true) || !std::ranges::all_of(m.abi_layouts, [](const std::string& l) { return assets::lower_hex(l, 16); })) return bad("engine.abi_layouts");
    if (!strings_from(v.find("platforms"), m.platforms, true) || !std::ranges::all_of(m.platforms, [](const std::string& p) { return assets::plain_package_text(p, 64); })) return bad("platforms");
    if (!requirements_from(v.find("dependencies"), m.dependencies) || v.find("dependencies") == nullptr) return bad("dependencies");
    if (const Value* parts = v.find("parts"); parts != nullptr && parts->type() == Type::Object && !members_known(*parts, {"content", "assets", "asset_bytes", "native"}, where + " parts", error))
        return false;
    if (!parts_from(v.find("parts"), m.parts)) return bad("parts");
    const Value* list = nullptr;
    if (!detail::array_member(v, "files", where, list, error)) return false;
    Walk spelling{{}, m.name, {}, {}, {}};
    for (std::size_t i = 0; i < list->as_array().size(); ++i) {
        const Value& f = list->as_array()[i];
        const std::string at = where + " files " + std::to_string(i);
        ExportFile file;
        if (!detail::object_at(f, at, error) || !members_known(f, {"path", "size", "sha256", "executable"}, at, error) || !detail::string_member(f, "path", at, file.path, error) ||
            !detail::size_member(f, "size", at, file.size, error) || !detail::string_member(f, "sha256", at, file.sha256, error))
            return false;
        if (const Value* x = f.find("executable")) {
            if (x->type() != Type::Bool) { error = at + " has an 'executable' that is no boolean"; return false; }
            file.executable = x->as_bool();
        }
        if (!file.path.starts_with(std::string(kPackageFolder) + "/") || !relative_path(unpacked(file.path))) { error = at + " is " + file.path + ", no path below package/"; return false; }
        if (reserved_name(unpacked(file.path))) { error = at + " is " + file.path + ": " + reserved_refusal(unpacked(file.path)); return false; }
        if (!assets::lower_hex(file.sha256, 64)) { error = at + " has no SHA-256 of 64 lower-case hex digits"; return false; }
        if (!m.files.empty() && !(m.files.back().path < file.path)) { error = at + " is out of order or listed twice"; return false; }
        if (!spelled_once(spelling, unpacked(file.path), error)) return false;
        m.files.push_back(std::move(file));
    }
    return true;
}

namespace detail {
bool package_members_known(const Value& v, std::initializer_list<std::string_view> known, const std::string& where, std::string& error) { return members_known(v, known, where, error); }
Value package_requirements_json(const std::vector<assets::PackageRequirement>& rows) { return requirements_json(rows); }
bool read_package_range(const Value* v, assets::PackageRange& out) { return range_from(v, out); }
bool read_package_requirements(const Value* v, std::vector<assets::PackageRequirement>& out) { return v != nullptr && requirements_from(v, out); }
bool read_package_strings(const Value* v, std::vector<std::string>& out, bool sorted) { return strings_from(v, out, sorted); }
bool read_package_parts(const Value* v, PackageParts& out) {
    std::string ignored;
    return v != nullptr && v->type() == Type::Object && members_known(*v, {"content", "assets", "asset_bytes", "native"}, {}, ignored) && parts_from(v, out);
}
}  // namespace detail

Value package_parts_json(const PackageParts& p) {
    return Value(Object{{"content", strings_json(p.content)}, {"assets", Value(p.assets)}, {"asset_bytes", Value(p.asset_bytes)}, {"native", strings_json(p.native)}});
}

std::string package_tree_hash(std::span<const ExportFile> files) {
    std::vector<std::pair<std::string, std::string>> rows;
    for (const ExportFile& f : files) if (f.path.starts_with(std::string(kPackageFolder) + "/")) rows.emplace_back(unpacked(f.path), f.sha256);
    std::ranges::sort(rows);
    std::string lines;
    for (const auto& [path, sha] : rows) lines += sha + " " + path + "\n";
    return core::sha256(lines).hex();
}

std::vector<std::string> abi_layout_markers(std::span<const std::uint8_t> bytes) {
    const std::string_view head(scripting::kAbiLayoutMarkerHead);
    const std::string_view all(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    std::set<std::string> found;
    for (std::size_t at = all.find(head); at != std::string_view::npos; at = all.find(head, at + 1))
        if (at + head.size() + 16 <= all.size() && assets::lower_hex(all.substr(at + head.size(), 16), 16)) found.emplace(all.substr(at + head.size(), 16));
    return {found.begin(), found.end()};
}

bool package_admits_running_engine(const PackageManifest& m, std::string& reason) {
    const assets::PackageEngine engine = assets::running_package_engine();
    reason.clear();
    if (!assets::version_in_range(engine.version, m.compatible))
        reason = m.name + " " + m.version + " runs with engine " + m.compatible.from + " up to below " + m.compatible.below + ", this engine is " + engine.version;
    else if (!m.abi_layouts.empty() && std::ranges::find(m.abi_layouts, engine.layout) == m.abi_layouts.end())
        reason = m.name + " " + m.version + " holds modules for the gameplay ABI layouts " + joined(m.abi_layouts) + ", this engine's is " + engine.layout;
    return reason.empty();
}

bool read_package_folder(std::string_view folder, PackageFolder& out, std::string& error) {
    out = PackageFolder{};
    const std::string root = platform::normalize_as_used(folder);
    if (!platform::is_directory(root)) { error = root + " is no package folder"; return false; }
    assets::PackageDescriptor d;
    if (!assets::read_package_descriptor(root, d, error, assets::DescriptorRead::Pack)) return false;
    std::string text;
    core::json::ParseError pe;
    if (!platform::read_text(platform::join(root, "package.json"), text) || !core::json::parse(text, out.descriptor, pe)) { error = "cannot read " + platform::join(root, "package.json"); return false; }
    const auto refuse = [&](const std::string& why) { error = "package " + d.name + ": " + why; return false; };
    if (text_of(out.descriptor, "version") != d.version) return refuse("an archive needs the version as MAJOR.MINOR.PATCH, " + text_of(out.descriptor, "version") + " is read as " + d.version + " only from a path or git source");
    if (!d.has_engine) return refuse("an archive needs engine.compatible, the engine versions the package runs with");
    Walk w{root, d.name, {}, {}, {}};
    if (!walk(w, {}, error)) return false;
    std::ranges::sort(w.files);
    std::ranges::sort(w.left_out);
    PackageManifest& m = out.manifest;
    if (!check_archive_keys(out.descriptor, d.name, w.files, m.platforms, m.parts.native, error)) return false;
    assets::CodeNames code;
    if (!d.project.empty() && !code.project(platform::join(root, d.project), d.name, "project", error)) return false;
    if (const Value* t = out.descriptor.find("tests"); t != nullptr && !code.project(platform::join(root, t->as_string()), d.name, "tests project", error)) return false;
    if (const Value* list = out.descriptor.find("assemblies"))
        for (const Value& a : list->as_array())
            if (!code.assembly(platform::file_name(a.as_string()), d.name, "assemblies", error)) return false;
    if (!module_layouts(root, d.name, module_paths(out.descriptor), w.files, m.abi_layouts, error)) return false;
    m.name = d.name;
    m.version = d.version;
    m.licence = d.licence;
    m.prefix = d.prefix.empty() ? d.name : d.prefix;
    m.compatible = d.engine;
    m.dependencies = d.dependencies;
    for (const std::string_view key : kContentOrder) if (out.descriptor.find(key) != nullptr) m.parts.content.emplace_back(key);
    for (const std::string& f : w.files) {
        std::vector<std::uint8_t> bytes;
        if (!platform::read_file(platform::join(root, f), bytes)) { error = "cannot read " + platform::join(root, f); return false; }
        if (!d.assets.empty() && f.starts_with(d.assets + "/")) {
            ++m.parts.assets;
            m.parts.asset_bytes += bytes.size();
        }
        m.files.push_back(ExportFile{packed(f), bytes.size(), detail::hash_hex(bytes), {}, detail::executable_bytes(bytes)});
        out.sources.emplace_back(packed(f), platform::join(root, f));
    }
    out.left_out = std::move(w.left_out);
    out.tree = package_tree_hash(m.files);
    return true;
}

bool package_folder_tree(std::string_view folder, std::string_view name, std::vector<ExportFile>& files, std::string& tree, std::string& error) {
    files.clear();
    Walk w{platform::normalize_as_used(folder), std::string(name), {}, {}, {}};
    if (!walk(w, {}, error)) return false;
    std::ranges::sort(w.files);
    for (const std::string& f : w.files) {
        std::vector<std::uint8_t> bytes;
        if (!platform::read_file(platform::join(w.root, f), bytes)) { error = "cannot read " + platform::join(w.root, f); return false; }
        files.push_back(ExportFile{packed(f), bytes.size(), detail::hash_hex(bytes), {}, detail::executable_bytes(bytes)});
    }
    tree = package_tree_hash(files);
    return true;
}

bool folder_admits_packing_engine(const PackageManifest& m, std::string& error) {
    const std::string running(core::version_name());
    if (assets::version_in_range(running, m.compatible)) return true;
    error = "package " + m.name + ": engine.compatible is " + m.compatible.from + " up to below " + m.compatible.below + ", which excludes the packing engine " + running;
    return false;
}

bool pack_package(const PackagePackOptions& o, PackagePackResult& out, std::string& error) {
    out = PackagePackResult{};
    if (!package_archive_name(o.out)) { error = "--out names the archive, a file ending in " + std::string(kArchiveNames.package_ending); return false; }
    if (!valid_access_class(o.access, error)) return false;
    const std::string inside = resolved_or_lexical(o.folder);
    if (resolved_or_lexical(o.out).starts_with(inside + "/")) { error = "--out names " + o.out + ", inside the package folder " + o.folder + ": the archive would pack itself"; return false; }
    PackageFolder folder;
    if (!read_package_folder(o.folder, folder, error) || !folder_admits_packing_engine(folder.manifest, error)) return false;
    SigningKey key;
    if (!detail::package_signing_key(o.access, o.signing_key, key, out.signing, error, kKindPackage)) return false;
    PackageManifest& m = folder.manifest;
    m.access = o.access;
    m.engine_version = engine_version_name();
    m.engine_commit = engine_commit_name();
    std::vector<ZipEntry> entries;
    entries.reserve(m.files.size() + 2);
    // the manifest stored, not deflated: a reader verifies its signature before it inflates or parses anything
    entries.push_back(ZipEntry{std::string(kArchiveNames.manifest), {}, false});
    entries.push_back(ZipEntry{std::string(kArchiveNames.signature), {}, false});
    for (std::size_t i = 0; i < m.files.size(); ++i) {
        ZipEntry e{m.files[i].path, {}, true, m.files[i].executable};
        if (!platform::read_file(folder.sources[i].second, e.data) || detail::hash_hex(e.data) != m.files[i].sha256) { error = folder.sources[i].second + " changed while it was packed"; return false; }
        entries.push_back(std::move(e));
    }
    const std::string text = write_package_manifest(m);
    entries[0].data.assign(text.begin(), text.end());
    const std::string sig = detail::signature_text(key, entries[0].data, m.access);
    entries[1].data.assign(sig.begin(), sig.end());
    std::vector<std::uint8_t> zip;
    if (!write_zip(entries, zip, error)) return false;
    const std::string archive = platform::normalize_as_used(o.out);
    if (!platform::create_directories(std::string(platform::parent_path(archive))) || !platform::write_file(archive, zip)) { error = "cannot write " + archive; return false; }
    out.manifest = std::move(m);
    out.archive = archive;
    out.size = zip.size();
    out.sha256 = detail::hash_hex(zip);
    out.tree = folder.tree;
    out.left_out = std::move(folder.left_out);
    return true;
}

bool open_package_archive_bytes(std::vector<std::uint8_t> bytes, std::string_view archive, std::string_view key_file, std::string_view home, OpenedPackage& out,
                                std::vector<std::string>& mismatches, std::string& error) {
    out = OpenedPackage{};
    mismatches.clear();
    out.size = bytes.size();
    out.sha256 = detail::hash_hex(bytes);
    out.zip = std::make_shared<ZipTree>();
    if (!out.zip->open_owned(std::move(bytes), "", error)) { error = std::string(archive) + ": " + error; return false; }
    std::string text, sig;
    if (!detail::read_stored_manifest(*out.zip, archive, text, sig, error)) return false;
    // the signature first, with the project package key of the class it names: no byte of the manifest is parsed before it verifies
    ExportKey key;
    if (!detail::verify_manifest_signature(kKindPackage, text, sig, key_file, detail::package_home(home), key, error)) return false;
    PackageManifest& m = out.manifest;
    if (!read_package_manifest(text, m, error)) return false;
    if (m.access != key.access) { error = "the package's manifest of class " + m.access + " is signed with the key of class " + key.access; return false; }
    out.signing = detail::signing_of(key);
    out.key = key;
    const ZipTree& zip = *out.zip;
    std::set<std::string> listed;
    for (const ExportFile& f : m.files) {
        listed.insert(f.path);
        std::vector<std::uint8_t> data;
        platform::FileInfo info;
        const bool present = zip.stat(f.path, info);
        if (!present || info.size != f.size || !zip.read(f.path, data) || data.size() != f.size || detail::hash_hex(data) != f.sha256)
            mismatches.push_back(f.path + (present ? " does not match the manifest" : " is missing"));
    }
    for (const std::string& name : zip.names())
        if (!kArchiveNames.meta(name) && listed.count(name) == 0) mismatches.push_back(name + " is not in the manifest");
    out.tree = package_tree_hash(m.files);
    const std::string descriptor = packed("package.json");
    if (std::ranges::any_of(mismatches, [&](const std::string& s) { return s.starts_with(descriptor + " "); })) return true;
    std::vector<std::uint8_t> d;
    core::json::ParseError pe;
    if (!listed.contains(descriptor) || !zip.read(descriptor, d) || !core::json::parse(std::string_view(reinterpret_cast<const char*>(d.data()), d.size()), out.descriptor, pe) ||
        out.descriptor.type() != Type::Object) {
        error = std::string(archive) + " holds no package/package.json";
        return false;
    }
    if (!descriptor_matches(out.descriptor, m, error) || !check_archive_modules(zip, out.descriptor, m, error)) { error = std::string(archive) + ": " + error; return false; }
    out.matches = mismatches.empty();
    return true;
}

bool open_package_archive(std::string_view archive, std::string_view key_file, std::string_view home, OpenedPackage& out, std::vector<std::string>& mismatches, std::string& error) {
    std::vector<std::uint8_t> bytes;
    if (!detail::read_archive_bytes(archive, bytes, error)) return false;
    return open_package_archive_bytes(std::move(bytes), archive, key_file, home, out, mismatches, error);
}

}  // namespace jage::build
