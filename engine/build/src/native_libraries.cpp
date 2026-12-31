// The project's own native libraries, keyed by Android ABI or .NET runtime identifier, and the checks of a desktop client's (manual 28, "Native libraries").
#include <algorithm>
#include <array>
#include <cstdint>
#include <map>
#include <string>
#include "jage/assets/packages.hpp"
#include "jage/build/build.hpp"
#include "jage/build/platform_module.hpp"
#include "jage/build/tool_home.hpp"
#include "jage/core/sha256.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/scripting/scripting.hpp"

namespace jage::build {
namespace {

using core::json::Type;
using core::json::Value;

constexpr std::array<std::string_view, 2> kAndroidAbis = {"arm64-v8a", "armeabi-v7a"};

struct Machine {
    std::string_view arch, name;
    std::uint32_t macho = 0, pe = 0, elf = 0;
    bool wide = true;
};
constexpr std::array<Machine, 4> kMachines{{
    {"x64", "x86-64", 0x01000007u, 0x8664u, 62u, true},
    {"arm64", "AArch64", 0x0100000Cu, 0xAA64u, 183u, true},
    {"x86", "x86", 7u, 0x014Cu, 3u, false},
    {"arm", "ARM", 12u, 0x01C4u, 40u, false},
}};

const Machine* machine_of(std::string_view rid) {
    const std::size_t dash = rid.rfind('-');
    const std::string_view arch = dash == std::string_view::npos ? std::string_view() : rid.substr(dash + 1);
    for (const Machine& m : kMachines) if (m.arch == arch) return &m;
    return nullptr;
}

bool rid_part(std::string_view s) {
    return !s.empty() && std::all_of(s.begin(), s.end(), [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.'; });
}

std::uint32_t le16(std::span<const std::uint8_t> b, std::size_t at) { return static_cast<std::uint32_t>(b[at]) | (static_cast<std::uint32_t>(b[at + 1]) << 8); }
std::uint32_t le32(std::span<const std::uint8_t> b, std::size_t at) { return le16(b, at) | (le16(b, at + 2) << 16); }
std::uint32_t be32(std::span<const std::uint8_t> b, std::size_t at) {
    return (static_cast<std::uint32_t>(b[at]) << 24) | (static_cast<std::uint32_t>(b[at + 1]) << 16) | (static_cast<std::uint32_t>(b[at + 2]) << 8) | static_cast<std::uint32_t>(b[at + 3]);
}
std::uint64_t be64(std::span<const std::uint8_t> b, std::size_t at) { return (static_cast<std::uint64_t>(be32(b, at)) << 32) | be32(b, at + 4); }

// a thin Mach-O image: a dynamic library of the machine
bool macho_dylib(std::span<const std::uint8_t> b, const Machine& m) {
    if (b.size() < 28) return false;
    const std::uint32_t magic = le32(b, 0);
    if (magic != (m.wide ? 0xFEEDFACFu : 0xFEEDFACEu)) return false;
    return le32(b, 4) == m.macho && le32(b, 12) == 6;  // MH_DYLIB
}

bool check_macho(std::span<const std::uint8_t> b, const Machine& m, std::string& why) {
    if (b.size() >= 8 && (be32(b, 0) == 0xCAFEBABEu || be32(b, 0) == 0xCAFEBABFu)) {
        const bool fat64 = be32(b, 0) == 0xCAFEBABFu;
        const std::size_t entry = fat64 ? 32 : 20;
        const std::uint32_t count = be32(b, 4);
        if (count == 0 || count > 64 || 8 + count * entry > b.size()) { why = "is a universal file whose architecture table does not fit the file"; return false; }
        for (std::uint32_t i = 0; i < count; ++i) {
            const std::size_t at = 8 + i * entry;
            if (be32(b, at) != m.macho) continue;
            const std::uint64_t offset = fat64 ? be64(b, at + 8) : be32(b, at + 8), size = fat64 ? be64(b, at + 16) : be32(b, at + 12);
            if (offset > b.size() || size > b.size() - offset) { why = "is a universal file whose " + std::string(m.name) + " slice lies outside the file"; return false; }
            if (macho_dylib(b.subspan(static_cast<std::size_t>(offset), static_cast<std::size_t>(size)), m)) return true;
            why = "is a universal file whose " + std::string(m.name) + " slice is no dynamic library";
            return false;
        }
        why = "is a universal file without an " + std::string(m.name) + " slice";
        return false;
    }
    if (macho_dylib(b, m)) return true;
    if (b.size() >= 28 && (le32(b, 0) == 0xFEEDFACFu || le32(b, 0) == 0xFEEDFACEu)) why = le32(b, 12) != 6 ? "is a Mach-O file but no dynamic library" : "is a Mach-O library of another machine, not " + std::string(m.name);
    else why = "is no Mach-O dynamic library";
    return false;
}

bool check_pe(std::span<const std::uint8_t> b, const Machine& m, std::string& why) {
    if (b.size() < 0x40 || b[0] != 'M' || b[1] != 'Z') { why = "is no PE library"; return false; }
    const std::uint32_t pe = le32(b, 0x3C);
    if (pe > b.size() || b.size() - pe < 24 || b[pe] != 'P' || b[pe + 1] != 'E' || b[pe + 2] != 0 || b[pe + 3] != 0) { why = "is no PE library"; return false; }
    if (le16(b, pe + 4) != m.pe) { why = "is a PE file of another machine, not " + std::string(m.name); return false; }
    if ((le16(b, pe + 22) & 0x2000u) == 0) { why = "is a PE file but no DLL"; return false; }
    return true;
}

bool check_elf(std::span<const std::uint8_t> b, const Machine& m, std::string& why) {
    if (b.size() < 52 || b[0] != 0x7F || b[1] != 'E' || b[2] != 'L' || b[3] != 'F') { why = "is no ELF library"; return false; }
    if (b[4] != (m.wide ? 2 : 1) || b[5] != 1) { why = std::string("is not a ") + (m.wide ? "64" : "32") + "-bit little-endian ELF file, which " + std::string(m.name) + " is"; return false; }
    if (le16(b, 16) != 3) { why = "is an ELF file but no shared object"; return false; }
    if (le16(b, 18) != m.elf) { why = "is an ELF library of another machine, not " + std::string(m.name); return false; }
    return true;
}

constexpr char ascii_lower(char c) noexcept { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; }

}  // namespace

bool is_native_library_key(std::string_view key) {
    if (std::find(kAndroidAbis.begin(), kAndroidAbis.end(), key) != kAndroidAbis.end()) return true;
    if (machine_of(key) == nullptr) return false;
    for (std::size_t at = 0; at < key.size();) {
        const std::size_t dash = std::min(key.find('-', at), key.size());
        if (!rid_part(key.substr(at, dash - at))) return false;
        at = dash + 1;
    }
    return key.find('-') != std::string_view::npos;
}

bool native_libraries(const Value& project_settings, std::string_view root, std::string_view key, std::vector<std::string>& out, bool& named, std::string& error) {
    out.clear();
    named = false;
    const Value* player = project_settings.find("player");
    const Value* libs = player != nullptr ? player->find("native_libraries") : nullptr;
    if (libs == nullptr || libs->type() == Type::Null) return true;
    if (libs->type() != Type::Object) { error = "player.native_libraries maps an ABI or a runtime identifier to a list of library paths, as {\"osx-arm64\": [\"native/osx-arm64/libfoo.dylib\"]}"; return false; }
    named = true;
    for (const auto& [k, list] : libs->as_object()) {
        if (!is_native_library_key(k))
            { error = "player.native_libraries names the ABI " + k + ": an Android client's ABIs are arm64-v8a and armeabi-v7a, and a desktop client's key is a .NET runtime identifier (osx-arm64, win-x64, linux-x64, linux-arm64)"; return false; }
        if (list.type() != Type::Array) { error = "player.native_libraries." + k + " is a list of library paths"; return false; }
        for (const Value& x : list.as_array())
            if (x.type() == Type::String)
                if (const std::string why = assets::native_path_rule(x.as_string()); !why.empty()) { error = "project.json: player.native_libraries." + k + " names " + x.as_string() + ", which " + why; return false; }
    }
    const Value* list = libs->find(key);
    if (list == nullptr) return true;
    const platform::ResolvedRoot project{std::string(root)};
    for (const Value& x : list->as_array()) {
        std::string rel, why;
        if (x.type() != Type::String || !platform::fold_relative(x.as_string(), rel, why) || rel.find(':') != std::string::npos) { error = "player.native_libraries." + std::string(key) + " names " + (x.type() == Type::String ? x.as_string() : std::string("a value")) + ", not a path inside the project"; return false; }
        const std::string file = platform::join(root, rel);
        // a link inside the project could name any file of the machine: every part of the path below the root is a plain entry
        for (std::size_t at = rel.find('/'); ; at = rel.find('/', at + 1)) {
            if (platform::is_link(platform::join(root, rel.substr(0, at)))) { error = "player.native_libraries." + std::string(key) + " names " + rel + ", which passes through a link: name the library's own file inside the project"; return false; }
            if (at == std::string::npos) break;
        }
        std::string checked;
        if (!project.inside(rel, checked, why)) { error = "player.native_libraries." + std::string(key) + ": " + why; return false; }
        if (!platform::exists(file) || platform::is_directory(file)) { error = "player.native_libraries." + std::string(key) + " names " + rel + ", which is no file of the project"; return false; }
        const std::string_view name = platform::file_name(file);
        if (std::any_of(out.begin(), out.end(), [&](const std::string& f) { return same_file_name(platform::file_name(f), name); })) { error = "player.native_libraries." + std::string(key) + " names " + rel + " twice"; return false; }
        out.push_back(file);
    }
    return true;
}

bool check_module_names(const Value& project_settings, std::string& error) {
    const Value* player = project_settings.find("player");
    const Value* list = player != nullptr ? player->find("modules") : nullptr;
    if (list == nullptr || list->type() != Type::Array) return true;
    for (const Value& x : list->as_array())
        if (x.type() == Type::String)
            if (const std::string why = assets::native_path_rule(x.as_string()); !why.empty()) { error = "project.json: player.modules names " + x.as_string() + ", which " + why; return false; }
    return true;
}

std::string folded_file_name(std::string_view name) {
    std::string s(name);
    std::ranges::transform(s, s.begin(), ascii_lower);
    return s;
}

bool same_file_name(std::string_view a, std::string_view b) noexcept { return std::ranges::equal(a, b, {}, ascii_lower, ascii_lower); }

std::string native_library_line(const NativeLibraryReport& library) {
    return "native library " + library.file + " (" + library.key + ", " + std::to_string(library.bytes) + " bytes) " + library.place;
}

std::string host_library_key() {
    const std::string system = host_platform();
    const std::string os = system == "macos" ? "osx" : system == "windows" ? "win" : system;
#if defined(__aarch64__) || defined(_M_ARM64)
    return os + "-arm64";
#elif defined(__x86_64__) || defined(_M_X64)
    return os + "-x64";
#else
    return {};
#endif
}

bool has_native_parts(const assets::GamePackage& package) noexcept { return !package.native_libraries.empty() || !package.server_native_libraries.empty() || !package.modules.empty(); }

bool package_tool_file(const assets::GamePackage& p, std::string_view f, std::string_view tools, std::string& source, std::string& error) {
    if (!f.starts_with("tool:")) { error = "package " + p.name + " has an invalid tool file " + std::string(f); return false; }
    const std::size_t slash = f.find('/', 5);
    if (slash == std::string_view::npos) { error = "package " + p.name + " has an invalid tool file " + std::string(f); return false; }
    const std::string_view id = f.substr(5, slash - 5), relative = f.substr(slash + 1);
    const core::json::Value* rows = p.tool_parts.find("parts");
    if (rows == nullptr || rows->type() != core::json::Type::Array) { error = "package " + p.name + " has no pinned tool parts"; return false; }
    const auto pin = std::ranges::find_if(rows->as_array(), [&](const core::json::Value& row) {
        const core::json::Value* value = row.find("id");
        return value != nullptr && value->type() == core::json::Type::String && value->as_string() == id;
    });
    if (pin == rows->as_array().end()) { error = "package " + p.name + " has no pinned tool part " + std::string(id); return false; }
    ModuleTable table;
    if (!package_module_table(p, table, error)) return false;
    const ToolPart* part = table.part(id);
    if (part == nullptr) { error = "package " + p.name + " has no tool part " + std::string(id); return false; }
    const std::string home = tools.empty() ? tool_home() : std::string(tools);
    if (!quick_check_part(home, *part, error)) { error = "package " + p.name + " tool part " + std::string(id) + ": " + error; return false; }
    const core::json::Value* hashes = pin->find("files");
    const core::json::Value* hash = hashes == nullptr ? nullptr : hashes->find(relative);
    if (hash == nullptr || hash->type() != core::json::Type::String) { error = "package " + p.name + " has no pinned hash for " + std::string(f); return false; }
    platform::ResolvedRoot root(tool_part_root(home, *part, tool_host()));
    if (!root.inside(relative, source, error)) { error = "package " + p.name + " tool file " + std::string(f) + ": " + error; return false; }
    std::vector<std::uint8_t> bytes;
    if (!platform::read_file(source, bytes) || core::sha256(bytes).hex() != hash->as_string()) { error = "package " + p.name + " tool file " + std::string(f) + " differs from its pinned SHA-256"; return false; }
    return true;
}

bool package_native_files(std::span<const assets::GamePackage> closure, std::string_view key, std::vector<PackageNativeFile>& out, std::string& error, bool server, std::string_view tools) {
    out.clear();
    std::map<std::string, std::string> owners;
    for (const assets::GamePackage& p : closure) {
        const std::pair<std::string_view, const decltype(p.modules)*> members[] = {{server ? "server_native_libraries" : "native_libraries", server ? &p.server_native_libraries : &p.native_libraries}, {"modules", &p.modules}};
        for (const auto& [member, parts] : members)
            for (const auto& [k, files] : *parts) {
                if (!is_native_library_key(k)) { error = "package " + p.name + ": " + std::string(member) + " names the key " + k + ", which is no native library key (an Android ABI or a .NET runtime identifier)"; return false; }
                if (k != key) continue;
                for (const std::string& f : files) {
                    const std::string name(platform::file_name(f));
                    if (const auto [at, fresh] = owners.emplace(folded_file_name(name), p.name); !fresh) { error = "packages " + at->second + " and " + p.name + " both bring the native file " + name + " for " + std::string(key); return false; }
                    std::string source = f;
                    if (f.starts_with("tool:") && !package_tool_file(p, f, tools, source, error)) return false;
                    out.push_back(PackageNativeFile{p.name, p.version, source, std::string(key), member == "modules"});
                }
            }
    }
    return true;
}

bool development_native_code(std::string_view project, const core::json::Value& project_settings, DevelopmentNativeCode& out, std::string& error) {
    out = {};
    std::vector<PackageNativeFile> native;
    const std::string key = host_library_key();
    if (!assets::read_packages(project, out.closure, error) || !package_native_files(out.closure, key, native, error)) return false;
    std::vector<std::string> own;
    bool named = false;
    if (!check_module_names(project_settings, error) || !native_libraries(project_settings, project, key, own, named, error)) return false;
    for (const std::string& l : own) out.libraries.emplace_back(std::string(platform::file_name(l)), platform::canonical_path(l));
    for (const PackageNativeFile& f : native) {
        if (f.module) { out.modules.push_back(f.file); continue; }
        const std::string name(platform::file_name(f.file));
        for (const std::string& l : own)
            if (same_file_name(platform::file_name(l), name)) { error = "package " + f.package + " brings the native library " + name + ", which player.native_libraries names as well"; return false; }
        out.libraries.emplace_back(name, f.file);
    }
    for (const assets::GamePackage& p : out.closure)
        if (has_native_parts(p) && std::none_of(native.begin(), native.end(), [&](const PackageNativeFile& f) { return f.package == p.name; }))
            out.notes.push_back("package " + p.name + " " + p.version + " brings no native library or module for " + key + ", this machine's key: its native code does not load here");
    return true;
}

bool is_apple_library_key(std::string_view key) { return key.starts_with("osx-") || key.starts_with("ios-") || key.starts_with("iossimulator-") || key.starts_with("maccatalyst-"); }

bool steam_app_id(const Value& project_settings, std::uint32_t& out, std::string& error) {
    out = 0;
    const Value* player = project_settings.find("player");
    const Value* id = player != nullptr ? player->find("steam_app_id") : nullptr;
    if (id == nullptr || id->type() == Type::Null) return true;
    if (id->type() != Type::Int || id->as_int() <= 0 || id->as_int() > 0xFFFFFFFFll) {
        error = "player.steam_app_id is a positive 32-bit Steam application id";
        return false;
    }
    out = static_cast<std::uint32_t>(id->as_int());
    return true;
}

bool check_desktop_library(std::span<const std::uint8_t> bytes, std::string_view name, std::string_view rid, std::string& error) {
    const auto fail = [&](const std::string& why) { error = "player.native_libraries." + std::string(rid) + ": " + std::string(name) + " " + why; return false; };
    const Machine* m = machine_of(rid);
    if (m == nullptr) return fail("is for a runtime identifier whose machine the build does not know");
    std::string why;
    const std::string_view ext = scripting::native_library_extension(name);
    if (is_apple_library_key(rid)) {
        if (ext != ".dylib") return fail("is not named <name>.dylib, the name a P/Invoke on macOS and iOS opens");
        return check_macho(bytes, *m, why) || fail(why);
    }
    if (rid.starts_with("win")) {
        if (ext.size() != 4) return fail("is not named <name>.dll, the name a P/Invoke on Windows opens");
        return check_pe(bytes, *m, why) || fail(why);
    }
    if (!ext.starts_with(".so")) return fail("is not named <name>.so or <name>.so.N, the names a P/Invoke on Linux opens");
    return check_elf(bytes, *m, why) || fail(why);
}

std::vector<std::string> vc_runtime_imports(std::span<const std::uint8_t> b) {
    std::vector<std::string> out;
    const auto fits = [&](std::size_t at, std::size_t n) { return at <= b.size() && n <= b.size() - at; };
    if (!fits(0, 0x40) || b[0] != 'M' || b[1] != 'Z') return out;
    const std::uint32_t pe = le32(b, 0x3C);
    if (!fits(pe, 24) || b[pe] != 'P' || b[pe + 1] != 'E' || b[pe + 2] != 0 || b[pe + 3] != 0) return out;
    const std::uint32_t sections = le16(b, pe + 6), opt_size = le16(b, pe + 20);
    const std::size_t opt = std::size_t{pe} + 24;
    if (!fits(opt, 2)) return out;
    const bool wide = le16(b, opt) == 0x20B;
    const std::size_t dirs = opt + (wide ? 112u : 96u);
    if (!fits(dirs - 4, 4)) return out;
    const std::uint32_t dir_count = le32(b, dirs - 4);
    // the file offset of an address inside a section's raw data, 0 for none
    const auto offset = [&](std::uint32_t rva) -> std::size_t {
        for (std::uint32_t i = 0; i < sections; ++i) {
            const std::size_t s = opt + opt_size + std::size_t{40} * i;
            if (!fits(s, 40)) return 0;
            const std::uint32_t vsize = le32(b, s + 8), va = le32(b, s + 12), rsize = le32(b, s + 16), raw = le32(b, s + 20);
            if (rva < va) continue;
            const std::size_t d = rva - va;
            if (d < std::max(vsize, rsize) && d < rsize && raw < b.size() && d < b.size() - raw) return std::size_t{raw} + d;
        }
        return 0;
    };
    // the import directory (descriptors of 20 bytes, the name at +12) and the delay-load one (32 bytes, the name at +4, its attribute 1: addresses relative)
    const struct { std::uint32_t index, size, name_at; } kinds[] = {{1, 20, 12}, {13, 32, 4}};
    for (const auto& k : kinds) {
        if (k.index >= dir_count || !fits(dirs + std::size_t{8} * k.index, 8)) continue;
        const std::uint32_t rva = le32(b, dirs + std::size_t{8} * k.index);
        std::size_t at = rva == 0 ? 0 : offset(rva);
        for (int n = 0; at != 0 && fits(at, k.size) && n < 4096; ++n, at += k.size) {
            if (std::all_of(b.begin() + static_cast<std::ptrdiff_t>(at), b.begin() + static_cast<std::ptrdiff_t>(at + k.size), [](std::uint8_t x) { return x == 0; })) break;
            if (k.index == 13 && (le32(b, at) & 1u) == 0) continue;
            const std::size_t name = offset(le32(b, at + k.name_at));
            if (name == 0) continue;
            std::string dll;
            for (std::size_t i = name; i < b.size() && b[i] != 0 && dll.size() < 256; ++i) dll.push_back(static_cast<char>(b[i]));
            std::string lower = dll;
            for (char& c : lower) c = c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
            const auto family = [&](std::string_view stem) { return lower.starts_with(stem) && lower.size() > stem.size() && lower[stem.size()] >= '0' && lower[stem.size()] <= '9'; };
            if (lower.ends_with(".dll") && (family("msvcp") || family("vcruntime") || family("concrt") || family("vccorlib") || lower == "ucrtbased.dll")) out.push_back(dll);
        }
    }
    return out;
}

}  // namespace jage::build
