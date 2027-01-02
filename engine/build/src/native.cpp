// A client build's C#: the game assemblies and Jage.Runtime compiled by NativeAOT into one shared library (manual 28, "Native game code").
#include <algorithm>
#include <charconv>
#include <set>
#include <system_error>

#if !defined(_WIN32)
#include <unistd.h>
#endif

#include "modules/host_checks.hpp"
#include "jage/build/build.hpp"
#include "jage/build/engine_parts.hpp"
#include "jage/build/export_package.hpp"
#include "jage/build/exporter.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/engine_part.hpp"
#include "jage/core/json.hpp"
#include "jage/core/sha256.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/time.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/scripting/host.hpp"
#include "jage/scripting/scripting.hpp"

namespace jage::build {
namespace {

using core::json::Type;
using core::json::Value;

// bump when the generated project changes: the cache key covers it
constexpr std::string_view kShellVersion = "jage-native-game-2";

std::uint32_t le32(std::span<const std::uint8_t> b, std::size_t at) {
    return at + 4 <= b.size() ? static_cast<std::uint32_t>(b[at]) | static_cast<std::uint32_t>(b[at + 1]) << 8 | static_cast<std::uint32_t>(b[at + 2]) << 16 | static_cast<std::uint32_t>(b[at + 3]) << 24 : 0u;
}

// a C# identifier, or with `dotted` several joined by dots: ASCII letters, digits and '_', any other UTF-8 character as a letter (the
// entry writes it as an escape, which can only fail to compile)
bool identifier_path(std::string_view s, bool dotted) {
    if (!core::valid_utf8(s)) return false;
    bool start = true;
    for (const char c : s) {
        if (c == '.' && dotted && !start) { start = true; continue; }
        const bool letter = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_' || static_cast<unsigned char>(c) >= 0x80;
        if (!letter && (start || c < '0' || c > '9')) return false;
        start = false;
    }
    return !start;
}

std::string xml(std::string_view s) {
    std::string out;
    for (const char c : s) {
        if (c == '&') out += "&amp;";
        else if (c == '<') out += "&lt;";
        else if (c == '>') out += "&gt;";
        else if (c == '"') out += "&quot;";
        else out += c;
    }
    return out;
}

bool copy_tree(const std::string& from, const std::string& to, std::string& error) {
    if (!platform::is_directory(from)) {
        std::vector<std::uint8_t> bytes;
        if (!platform::read_file(from, bytes) || !platform::create_directories(std::string(platform::parent_path(to))) || !platform::write_file(to, bytes)) { error = "cannot copy " + from + " to " + to; return false; }
        return true;
    }
    std::vector<platform::FileInfo> entries;
    if (!platform::list_directory(from, entries) || !platform::create_directories(to)) { error = "cannot copy " + from; return false; }
    for (const platform::FileInfo& e : entries)
        if (!copy_tree(platform::join(from, e.name), platform::join(to, e.name), error)) return false;
    return true;
}

}  // namespace

void game_dependencies(const std::string& game, std::vector<std::string>& out) {
    const std::string_view ext = platform::extension(game);
    std::string text;
    if (!platform::read_text(game.substr(0, game.size() - ext.size()) + ".deps.json", text)) return;
    Value deps;
    core::json::ParseError perr;
    if (!core::json::parse(text, deps, perr)) return;
    const Value* targets = deps.find("targets");
    if (targets == nullptr || targets->type() != Type::Object) return;
    const std::string dir(platform::parent_path(game));
    for (const auto& [tfm, libs] : targets->as_object()) {
        if (libs.type() != Type::Object) continue;
        for (const auto& [lib, desc] : libs.as_object()) {
            const Value* runtime = desc.find("runtime");
            if (runtime == nullptr || runtime->type() != Type::Object) continue;
            for (const auto& [file, info] : runtime->as_object()) {
                const std::string name(platform::file_name(file));
                const std::string path = platform::join(dir, name);
                if (name != "Jage.Runtime.dll" && path != platform::normalize(game) && platform::exists(path) && std::find(out.begin(), out.end(), path) == out.end()) out.push_back(path);
            }
        }
    }
}

bool is_managed_assembly(std::span<const std::uint8_t> b) noexcept {
    if (b.size() < 0x40 || b[0] != 'M' || b[1] != 'Z') return false;
    const std::size_t pe = le32(b, 0x3c);
    if (pe + 24 > b.size() || b[pe] != 'P' || b[pe + 1] != 'E' || b[pe + 2] != 0 || b[pe + 3] != 0) return false;
    const std::size_t opt = pe + 24;
    if (opt + 2 > b.size()) return false;
    const unsigned magic = static_cast<unsigned>(b[opt]) | static_cast<unsigned>(b[opt + 1]) << 8;
    const std::size_t count_at = magic == 0x20b ? opt + 108 : magic == 0x10b ? opt + 92 : 0;
    if (count_at == 0 || le32(b, count_at) <= 14) return false;
    // data directory 14: the CLI header every .NET assembly carries
    return le32(b, count_at + 4 + 14 * 8) != 0 && le32(b, count_at + 4 + 14 * 8 + 4) != 0;
}

namespace {

std::uint64_t number_after(std::string_view text, std::string_view key) {
    const std::size_t at = text.find(key);
    std::uint64_t value = 0;
    if (at != std::string_view::npos) (void)std::from_chars(text.data() + at + key.size(), text.data() + text.size(), value);
    return value;
}

// "process 23792, running for 41 s" from the holder's note in the lock file, "another process" while the note is missing or a dead one's
std::string holder_of(std::string_view lock_path) {
    std::string note;
    if (!platform::FileLock::read_note(lock_path, note)) return "another process";
    const std::uint64_t pid = number_after(note, "pid "), since = number_after(note, "since ");
    if (pid == 0 || !platform::process_alive(static_cast<std::uint32_t>(pid))) return "another process";
    const std::int64_t seconds = std::max<std::int64_t>(0, platform::wall_ns() / 1'000'000'000 - static_cast<std::int64_t>(since));
    return "process " + std::to_string(pid) + ", running for " + std::to_string(seconds) + " s";
}

}  // namespace

bool native_work_root(std::string_view shared, std::string& root, std::string& error) {
    // a folder another user made stays untouched: what lies in it could be exchanged under the compile
    const auto take = [](const std::string& folder) {
        const platform::EngineRootAccess own(platform::EngineRoot::NativeWork, folder);
        return !platform::owned_by_another(folder) && platform::create_private_directories(folder) && platform::is_owner_only(folder);
    };
    root = std::string(shared);
    if (take(root)) return true;
#if defined(_WIN32)
    root += "-" + core::sha256(platform::process_user_sid()).hex().substr(0, 8);
#else
    root += "-" + std::to_string(::geteuid());
#endif
    if (!take(root)) { error = "cannot compile the game: neither " + std::string(shared) + " nor " + root + " is or becomes a folder of this user alone; its owner or an administrator has to remove " + root; return false; }
    core::emit(core::Severity::Info, "build", std::string(shared) + " is not this user's: compiling in " + root + ", so the build id and the symbols differ from a build in " + std::string(shared));
    return true;
}

bool lock_native_work(platform::FileLock& lock, std::string_view lock_path, std::int64_t wait_ms, std::string& error) {
    constexpr std::int64_t kPollNs = 100'000'000, kTellEveryMs = 30'000;
    const std::string path(lock_path);
    const std::int64_t start = platform::monotonic_ns();
    std::int64_t told_ms = -kTellEveryMs;
    for (;;) {
        bool busy = false;
        if (lock.acquire(path, &busy)) break;
        if (!busy) { error = "cannot open the lock " + path; return false; }
        const std::int64_t waited_ms = (platform::monotonic_ns() - start) / 1'000'000;
        if (waited_ms >= wait_ms) {
            error = "another build compiles the same game (" + holder_of(path) + "), the lock is " + path + (wait_ms > 0 ? ", waited " + std::to_string(waited_ms / 1000) + " s" : "");
            return false;
        }
        if (waited_ms - told_ms >= kTellEveryMs) {
            core::emit(core::Severity::Warning, "build", "waiting for " + holder_of(path) + " to finish compiling the same game (" + path + ")");
            told_ms = waited_ms;
        }
        platform::sleep_ns(kPollNs);
    }
    // only says who holds the lock; the lock itself does not depend on it
    (void)lock.write_note("pid " + std::to_string(platform::current_process_id()) + "\nsince " + std::to_string(platform::wall_ns() / 1'000'000'000) + "\n");
    return true;
}

bool run_process_under_lock(platform::FileLock& lock, std::string_view program, std::span<const std::string_view> args, platform::ProcessResult& out, std::string_view working_directory,
                            std::span<const std::pair<std::string, std::string>> environment) {
    const bool open = lock.set_inheritable(true);
    const bool ran = platform::run_tied(platform::ProgramClass::ProjectBuild, program, args, out, working_directory, environment);
    if (open) (void)lock.set_inheritable(false);
    return ran;
}

// A .NET assembly's metadata tables (ECMA-335 II.22): a public top-level type for typeof in the generated entry, the modules its P/Invokes import.
bool read_assembly_imports(std::span<const std::uint8_t> b, AssemblyImports& out) {
    constexpr int kMaxArity = 64;
    out = AssemblyImports{};
    const auto u16 = [&](std::size_t at) -> std::uint32_t { return at + 2 <= b.size() ? static_cast<std::uint32_t>(b[at] | (b[at + 1] << 8)) : 0u; };
    const auto u32 = [&](std::size_t at) -> std::uint32_t { return at + 4 <= b.size() ? u16(at) | (u16(at + 2) << 16) : 0u; };
    if (b.size() < 0x40 || b[0] != 'M' || b[1] != 'Z') return false;
    const std::size_t pe = u32(0x3C);
    if (u32(pe) != 0x00004550u) return false;
    const std::uint32_t sections = u16(pe + 6), optional_size = u16(pe + 20);
    const std::size_t opt = pe + 24;
    const std::uint32_t magic = u16(opt);
    if (magic != 0x10b && magic != 0x20b) return false;
    const std::size_t dirs = opt + (magic == 0x20b ? 112 : 96);
    const auto file_of = [&](std::uint32_t rva) -> std::size_t {
        for (std::uint32_t s = 0; s < sections; ++s) {
            const std::size_t at = opt + optional_size + static_cast<std::size_t>(s) * 40;
            const std::uint64_t va = u32(at + 12), size = std::max(u32(at + 8), u32(at + 16)), raw = u32(at + 20);
            if (rva >= va && rva < va + size) return static_cast<std::size_t>(raw + (rva - va));
        }
        return 0;
    };
    const std::size_t cli = file_of(u32(dirs + 14 * 8));
    if (cli == 0) return false;
    const std::size_t root = file_of(u32(cli + 8));
    if (root == 0 || u32(root) != 0x424A5342u) return false;
    std::size_t at = root + 16 + u32(root + 12);
    const std::uint32_t streams = u16(at + 2);
    at += 4;
    std::size_t tables = 0, strings = 0, tables_end = 0, strings_end = 0;
    for (std::uint32_t s = 0; s < streams && at + 8 < b.size(); ++s) {
        const std::uint64_t offset = static_cast<std::uint64_t>(root) + u32(at), end_of = offset + u32(at + 4);
        if (end_of > b.size()) return false;
        std::size_t name = at + 8, end = name;
        while (end < b.size() && b[end] != 0) ++end;
        const std::string_view n(reinterpret_cast<const char*>(b.data() + name), end - name);
        if (n == "#~" || n == "#-") { tables = static_cast<std::size_t>(offset); tables_end = static_cast<std::size_t>(end_of); }
        else if (n == "#Strings") { strings = static_cast<std::size_t>(offset); strings_end = static_cast<std::size_t>(end_of); }
        at = name + ((end - name + 4) & ~static_cast<std::size_t>(3));
    }
    if (tables == 0 || strings == 0 || tables + 24 > tables_end) return false;
    const std::uint32_t heaps = b[tables + 6];
    const std::size_t str = (heaps & 1) != 0 ? 4 : 2, guid = (heaps & 2) != 0 ? 4 : 2, blob = (heaps & 4) != 0 ? 4 : 2;
    const std::uint64_t valid = static_cast<std::uint64_t>(u32(tables + 8)) | (static_cast<std::uint64_t>(u32(tables + 12)) << 32);
    std::uint32_t rows[64] = {};
    std::size_t row_at = tables + 24;
    for (int t = 0; t < 64; ++t)
        if (((valid >> t) & 1u) != 0) { rows[t] = u32(row_at); row_at += 4; }
    if ((heaps & 0x40) != 0) row_at += 4;
    if (row_at > tables_end) return false;
    const auto index = [&](int table) -> std::size_t { return rows[table] < 65536 ? 2 : 4; };
    const auto coded = [&](std::initializer_list<int> ts, int bits) -> std::size_t {
        std::uint32_t most = 0;
        for (int t : ts) most = std::max(most, t < 0 ? 0u : rows[t]);
        return most < (1u << (16 - bits)) ? 2 : 4;
    };
    const std::size_t type_def_or_ref = coded({0x02, 0x01, 0x1B}, 2), member_ref_parent = coded({0x02, 0x01, 0x1A, 0x06, 0x1B}, 3), method_def_or_ref = coded({0x06, 0x0A}, 1);
    const std::size_t has_custom_attribute = coded({0x06, 0x04, 0x01, 0x02, 0x08, 0x09, 0x0A, 0x00, 0x0E, 0x17, 0x14, 0x11, 0x1A, 0x1B, 0x20, 0x23, 0x26, 0x27, 0x28, 0x2A, 0x2C, 0x2B}, 5);
    // row sizes through AssemblyRef (ECMA-335 II.22)
    std::size_t size[0x24] = {};
    size[0x00] = 2 + str + 3 * guid;
    size[0x01] = coded({0x00, 0x1A, 0x23, 0x01}, 2) + 2 * str;
    size[0x02] = 4 + 2 * str + type_def_or_ref + index(0x04) + index(0x06);
    size[0x03] = index(0x04);
    size[0x04] = 2 + str + blob;
    size[0x05] = index(0x06);
    size[0x06] = 8 + str + blob + index(0x08);
    size[0x07] = index(0x08);
    size[0x08] = 4 + str;
    size[0x09] = index(0x02) + type_def_or_ref;
    size[0x0A] = member_ref_parent + str + blob;
    size[0x0B] = 2 + coded({0x04, 0x08, 0x17}, 2) + blob;
    size[0x0C] = has_custom_attribute + coded({-1, -1, 0x06, 0x0A, -1}, 3) + blob;
    size[0x0D] = coded({0x04, 0x08}, 1) + blob;
    size[0x0E] = 2 + coded({0x02, 0x06, 0x20}, 2) + blob;
    size[0x0F] = 6 + index(0x02);
    size[0x10] = 4 + index(0x04);
    size[0x11] = blob;
    size[0x12] = index(0x02) + index(0x14);
    size[0x13] = index(0x14);
    size[0x14] = 2 + str + type_def_or_ref;
    size[0x15] = index(0x02) + index(0x17);
    size[0x16] = index(0x17);
    size[0x17] = 2 + str + blob;
    size[0x18] = 2 + index(0x06) + coded({0x14, 0x17}, 1);
    size[0x19] = index(0x02) + 2 * method_def_or_ref;
    size[0x1A] = str;
    size[0x1B] = blob;
    size[0x1C] = 2 + coded({0x04, 0x06}, 1) + str + index(0x1A);
    size[0x1D] = 4 + index(0x04);
    size[0x1E] = 8;
    size[0x1F] = 4;
    size[0x20] = 16 + blob + 2 * str;
    size[0x21] = 4;
    size[0x22] = 12;
    size[0x23] = 12 + 2 * blob + 2 * str;
    std::size_t table_at[0x24] = {};
    std::uint64_t p = row_at;
    for (int t = 0; t <= 0x23; ++t) {
        table_at[t] = static_cast<std::size_t>(p);
        p += static_cast<std::uint64_t>(rows[t]) * size[t];
        if (p > tables_end) return false;
    }
    const auto read = [&](std::size_t q, std::size_t n) -> std::uint32_t { return n == 2 ? u16(q) : u32(q); };
    const auto row = [&](int t, std::uint32_t i) -> std::size_t { return table_at[t] + static_cast<std::size_t>(i - 1) * size[t]; };
    const auto text = [&](std::uint32_t offset) -> std::string {
        std::string s;
        for (std::size_t i = strings + offset; i < strings_end && b[i] != 0 && s.size() < kMaxMetadataString; ++i) s += static_cast<char>(b[i]);
        return s;
    };
    const auto editor = [&](std::size_t pos) { return same_file_name(text(read(pos, str)), "Jage.Editor"); };
    out.uses_editor = rows[0x20] != 0 && editor(row(0x20, 1) + 16 + blob);
    for (std::uint32_t i = 1; i <= rows[0x23]; ++i) {
        const auto& name = out.references.emplace_back(text(read(row(0x23, i) + 12 + blob, str)));
        if (same_file_name(name, "Jage.Editor")) out.uses_editor = true;
    }
    const auto full_name = [&](std::size_t name_at) { const std::string space = text(read(name_at + str, str)); return (space.empty() ? "" : space + ".") + text(read(name_at, str)); };
    // types the compiler warns about or refuses in a typeof: [Obsolete] and [Experimental]
    std::vector<bool> marked(static_cast<std::size_t>(rows[0x02]) + 1, false);
    const std::size_t cat_size = coded({-1, -1, 0x06, 0x0A, -1}, 3);
    for (std::uint32_t i = 1; i <= rows[0x0C]; ++i) {
        const std::size_t r = row(0x0C, i);
        const std::uint32_t parent = read(r, has_custom_attribute), type = read(r + has_custom_attribute, cat_size);
        if ((parent & 31u) != 3u || (parent >> 5) == 0 || (parent >> 5) > rows[0x02]) continue;
        std::string attribute;
        if ((type & 7u) == 3u && (type >> 3) >= 1 && (type >> 3) <= rows[0x0A]) {
            const std::uint32_t owner = read(row(0x0A, type >> 3), member_ref_parent);
            if ((owner & 7u) == 1u && (owner >> 3) >= 1 && (owner >> 3) <= rows[0x01]) attribute = full_name(row(0x01, owner >> 3) + size[0x01] - 2 * str);
            else if ((owner & 7u) == 0u && (owner >> 3) >= 1 && (owner >> 3) <= rows[0x02]) attribute = full_name(row(0x02, owner >> 3) + 4);
        } else if ((type & 7u) == 2u && (type >> 3) >= 1) {
            for (std::uint32_t t = rows[0x02]; t >= 1; --t)
                if (read(row(0x02, t) + 4 + 2 * str + type_def_or_ref + index(0x04), index(0x06)) <= (type >> 3)) { attribute = full_name(row(0x02, t) + 4); break; }
        }
        if (attribute == "System.ObsoleteAttribute" || attribute == "System.Diagnostics.CodeAnalysis.ExperimentalAttribute") marked[parent >> 5] = true;
    }
    for (std::uint32_t i = 1; i <= rows[0x02] && out.type.empty(); ++i) {
        const std::size_t r = row(0x02, i);
        if ((u32(r) & 0x7u) != 1u || marked[i]) continue;
        std::string name = text(read(r + 4, str));
        const std::string space = text(read(r + 4 + str, str));
        std::string args;
        if (const std::size_t tick = name.find('`'); tick != std::string::npos) {
            int arity = 0;
            const auto parsed = std::from_chars(name.data() + tick + 1, name.data() + name.size(), arity);
            if (parsed.ec != std::errc() || parsed.ptr != name.data() + name.size() || arity < 1 || arity > kMaxArity) continue;
            name.resize(tick);
            args = "<" + std::string(static_cast<std::size_t>(arity - 1), ',') + ">";
        }
        if (!identifier_path(name, false) || (!space.empty() && !identifier_path(space, true))) continue;
        out.type = space.empty() ? name + args : space + "." + name + args;
    }
    const std::size_t forwarded = coded({0x04, 0x06}, 1);
    for (std::uint32_t i = 1; i <= rows[0x1C]; ++i) {
        const std::uint32_t scope = read(row(0x1C, i) + 2 + forwarded + str, index(0x1A));
        if (scope == 0 || scope > rows[0x1A]) continue;
        std::string module = text(read(row(0x1A, scope), str));
        if (!module.empty() && std::find(out.modules.begin(), out.modules.end(), module) == out.modules.end()) out.modules.push_back(std::move(module));
    }
    return true;
}

std::string assembly_type_reference(std::string_view type) {
    constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    bool start = true, args = false;
    for (std::size_t i = 0; i < type.size();) {
        const auto c = static_cast<unsigned char>(type[i]);
        args = args || c == '<';
        if (start && !args) out += '@';
        start = c == '.';
        if (c < 0x80) {
            out += static_cast<char>(c);
            ++i;
            continue;
        }
        const std::size_t n = c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : 2;
        std::uint32_t cp = c & (0x7Fu >> n);
        for (std::size_t k = 1; k < n && i + k < type.size(); ++k) cp = cp << 6 | (static_cast<unsigned char>(type[i + k]) & 0x3Fu);
        i += n;
        const int digits = cp > 0xFFFF ? 8 : 4;
        out += digits == 8 ? "\\U" : "\\u";
        for (int d = digits - 1; d >= 0; --d) out += kHex[(cp >> (4 * d)) & 0xFu];
    }
    return out;
}

bool unnamed_dependency(std::string_view file, const AssemblyImports& imports, std::span<const std::string> listed, std::vector<std::string>& warnings, std::string& error) {
    for (const std::string& m : imports.modules)
        for (const std::string& l : listed)
            if (scripting::native_import_stem(m) == scripting::native_import_stem(platform::file_name(l))) {
                error = std::string(file) + " calls " + std::string(platform::file_name(l)) + " of player.native_libraries (P/Invoke \"" + m + "\") and has no public top-level type without [Obsolete] or [Experimental] whose name and namespace are C# identifiers, which the generated entry names, so the native library resolver would not cover the call";
                return false;
            }
    warnings.push_back(std::string(file) + " has no public top-level type without [Obsolete] or [Experimental] whose name and namespace are C# identifiers: the native library resolver does not cover its P/Invokes" +
                       (imports.modules.empty() ? std::string(" (it has none)") : " (it imports none of player.native_libraries)"));
    return true;
}

// An installed engine's NativeAOT compiler is its part aot; a build tree restores from its own feed.
static bool need_native_packs(const scripting::Toolchain& tc, std::string& error) {
    const std::string feed = platform::join(tc.root, "share/jage/nuget");
    const std::string compiler = platform::join(feed, "runtime." + tc.rid + ".microsoft.dotnet.ilcompiler." + tc.runtime_version + ".nupkg");
    if (!platform::is_directory(feed) || platform::exists(compiler)) return true;
    std::string why;
    if (core::fetch_engine_part(kPartAot, why) && platform::exists(compiler)) return true;
    error = !why.empty() ? why : "this engine has no NativeAOT packs in " + feed + ", which make a game's native library: " + core::engine_part_repair(kPartAot);
    return false;
}

bool compile_native_game(const NativeGame& g, NativeGameResult& r, std::string& error) {
    r = NativeGameResult{};
    if (g.assemblies.empty()) { error = "no game assembly to compile"; return false; }
    const std::string platform_name = g.platform.empty() ? host_platform() : g.platform;
    const Exporter* exporter = find_exporter(platform_name);
    if (exporter == nullptr) { error = "no exporter builds for " + platform_name + ": the platforms are " + exporter_names(); return false; }
    const bool from_engine = exporter->csharp_from_engine();
    if (const std::string why = exporter->csharp_refused(host_platform()); !why.empty()) { error = platform_name == "web" ? why : "a " + platform_name + " client's C# does not compile on " + host_platform() + ": " + why; return false; }
    std::string text;
    Value rt;
    core::json::ParseError perr;
    if (!platform::read_text(platform::join(g.runtime, "runtime.json"), text) || !core::json::parse(text, rt, perr)) { error = "no runtime.json in " + g.runtime; return false; }
    const Value* aot = rt.find("aot");
    if (aot == nullptr || aot->type() != Type::Object) { error = "the runtime at " + g.runtime + " names no NativeAOT toolchain (an engine build with JAGE_CSHARP_AOT): a client build ships its C# compiled"; return false; }
    auto tool = [&](const char* key) { const Value* v = aot->find(key); return v != nullptr ? v->as_string() : std::string(); };
    std::string dotnet = tool("dotnet"), nuget = tool("nuget_config"), home = tool("home");
    std::string sdk_version = tool("sdk_version");
    const std::string rid = tool("rid"), cli_home = tool("cli_home");
    std::string runtime_assembly = platform::join(g.runtime, "csharp/Jage.Runtime.dll");
    // a runtime names its toolchain by version: the SDK and the feed are the engine's, found from this binary
    if (dotnet.empty()) {
        scripting::Toolchain tc;
        if (!scripting::need_toolchain(tc, error) || !need_native_packs(tc, error)) return false;
        if (tool("sdk_version") != tc.pinned_sdk) { error = "the runtime at " + g.runtime + " was built for .NET SDK " + tool("sdk_version") + ", this engine compiles with " + tc.pinned_sdk; return false; }
        sdk_version = tc.sdk_version;
        if (from_engine && tool("runtime_version") != tc.runtime_version) { error = "the runtime at " + g.runtime + " was built for .NET " + tool("runtime_version") + ", this engine compiles with " + tc.runtime_version; return false; }
        dotnet = tc.dotnet;
        home = tc.dotnet_home;
        nuget = tc.nuget_config;
        // a runtime that carries no C#: the game compiles against this engine's Jage.Runtime
        if (from_engine) runtime_assembly = platform::join(tc.csharp, "Jage.Runtime.dll");
    }
    if (dotnet.empty() || rid.empty() || !platform::exists(dotnet)) { error = "the runtime's NativeAOT toolchain is not at " + dotnet; return false; }
    NativeTarget target;
    if (!exporter->native_target(g, *aot, target, error)) return false;
    if (!platform::exists(runtime_assembly)) { error = (from_engine ? "this engine has no " + runtime_assembly : "the runtime at " + g.runtime + " has no csharp/Jage.Runtime.dll") + " to compile the game against"; return false; }
    const scripting::GcProfile* gc = scripting::find_gc_profile(g.gc_profile);
    if (gc == nullptr) { error = scripting::gc_profile_missing(g.gc_profile); return false; }

    // the references: every game, its dependencies beside it, the named libraries; Jage.Runtime is the engine runtime's
    std::vector<std::string> games, refs;
    for (const std::string& a : g.assemblies) games.push_back(platform::normalize(a));
    for (const std::string& l : g.libraries) refs.push_back(platform::normalize(l));
    for (const std::string& a : games) game_dependencies(a, refs);
    std::erase_if(refs, [&](const std::string& x) { return std::find(games.begin(), games.end(), x) != games.end(); });
    std::set<std::string> names;
    for (const std::string& f : games) if (!names.insert(std::string(platform::file_name(f))).second) { error = "two game assemblies are named " + std::string(platform::file_name(f)); return false; }
    std::erase_if(refs, [&](const std::string& x) { return !names.insert(std::string(platform::file_name(x))).second; });

    std::vector<std::size_t> start_gates;
    for (std::size_t i = 0; i < games.size(); ++i)
        if (scripting::assembly_file_has_start_gate(games[i])) start_gates.push_back(i);
    r.has_start_gate = !start_gates.empty();

    // the generated project: one exported entry that enters every game, Jage.Runtime's exit
    std::string entry = "// generated by jage build: the client build's one NativeAOT library (manual 28)\n";
    for (std::size_t i = 0; i < games.size(); ++i) entry += "extern alias game" + std::to_string(i) + ";\n";
    // every assembly by a type of it, so the native library resolver covers a package's P/Invokes too (manual 28, "Native libraries")
    std::string assemblies;
    for (std::size_t i = 0; i < games.size(); ++i) assemblies += "typeof(game" + std::to_string(i) + "::Jage.Generated.GameEntry).Assembly, ";
    for (std::size_t i = 0; i < refs.size(); ++i) {
        std::vector<std::uint8_t> bytes;
        if (!platform::read_file(refs[i], bytes)) { error = "cannot read the assembly " + refs[i]; return false; }
        AssemblyImports imports;
        (void)read_assembly_imports(bytes, imports);
        if (imports.type.empty()) {
            if (!unnamed_dependency(platform::file_name(refs[i]), imports, g.native_libraries, r.warnings, error)) return false;
            continue;
        }
        entry += "extern alias lib" + std::to_string(i) + ";\n";
        assemblies += "typeof(lib" + std::to_string(i) + "::" + assembly_type_reference(imports.type) + ").Assembly, ";
    }
    entry += "namespace JageNative {\npublic static class Entry {\n"
             "    [System.Runtime.InteropServices.UnmanagedCallersOnly(EntryPoint = \"jage_game_entry\")]\n"
             "    public static int Enter(nint api, nint sim, uint flags) {\n"
             "#pragma warning disable CS0612, CS0618\n"
             "        global::Jage.Hosting.NativeImports.Register(new System.Reflection.Assembly[] { " + assemblies + "});\n"
             "#pragma warning restore CS0612, CS0618\n";
    for (std::size_t i = 0; i < games.size(); ++i) entry += "        if (game" + std::to_string(i) + "::Jage.Generated.GameEntry.Enter(api, sim, flags) == 0) return 0;\n";
    entry += "        return 1;\n    }\n";
    if (!start_gates.empty()) {
        entry += "    [System.Runtime.InteropServices.UnmanagedCallersOnly(EntryPoint = \"jage_game_start_gate\")]\n"
                 "    public static int StartGate(nint api) {\n"
                 "#pragma warning disable CS0612, CS0618\n"
                 "        global::Jage.Hosting.NativeImports.Register(new System.Reflection.Assembly[] { " + assemblies + "});\n"
                 "#pragma warning restore CS0612, CS0618\n";
        for (std::size_t i : start_gates) {
            entry += "        if (game" + std::to_string(i) + "::Jage.Generated.StartGateEntry.BeforeWindow(api) == 0) return 0;\n";
            if (start_gates.size() > 1) entry += "        if (global::Jage.Hosting.GameRunner.StartRefused) return 1;\n";
        }
        entry += "        return 1;\n    }\n";
    }
    entry += "    [System.Runtime.InteropServices.UnmanagedCallersOnly(EntryPoint = \"jage_game_exit\")]\n"
             "    public static void Exit() => global::Jage.Hosting.GameRunner.Exit();\n" + target.entry + "}\n}\n";
    std::string project = (target.targets.empty() ? std::string("<Project Sdk=\"Microsoft.NET.Sdk\">\n") : std::string("<Project>\n  <Import Project=\"Sdk.props\" Sdk=\"Microsoft.NET.Sdk\" />\n")) + "  <PropertyGroup>\n"
        "    <TargetFramework>net10.0</TargetFramework>\n    <AssemblyName>JageGame</AssemblyName>\n    <RootNamespace>JageNative</RootNamespace>\n"
        "    <RuntimeIdentifier>" + xml(rid) + "</RuntimeIdentifier>\n    <PublishAot>true</PublishAot>\n    <PublishAotUsingRuntimePack>true</PublishAotUsingRuntimePack>\n    <NativeLib>Shared</NativeLib>\n"
        // the packs' version, also under a later SDK of the machine
        "    <RuntimeFrameworkVersion>" + xml(tool("runtime_version")) + "</RuntimeFrameworkVersion>\n"
        "    <Nullable>disable</Nullable>\n    <ImplicitUsings>disable</ImplicitUsings>\n    <LangVersion>latest</LangVersion>\n"
        "    <Deterministic>true</Deterministic>\n    <PathMap>$(MSBuildProjectDirectory)=/_/</PathMap>\n    <InvariantGlobalization>true</InvariantGlobalization>\n"
        "    <SatelliteResourceLanguages>en</SatelliteResourceLanguages>\n    <GenerateDocumentationFile>false</GenerateDocumentationFile>\n    <DisableTransitiveFrameworkReferenceDownloads>true</DisableTransitiveFrameworkReferenceDownloads>\n"
        "    <StackTraceSupport>false</StackTraceSupport>\n    <UseSystemResourceKeys>true</UseSystemResourceKeys>\n    <StripSymbols>true</StripSymbols>\n"
        "    <IlcGenerateMapFile>false</IlcGenerateMapFile>\n    <TrimmerSingleWarn>false</TrimmerSingleWarn>\n    <TreatWarningsAsErrors>true</TreatWarningsAsErrors>\n"
        "    <IlcTreatWarningsAsErrors>true</IlcTreatWarningsAsErrors>\n  </PropertyGroup>\n  <ItemGroup>\n"
        "    <Reference Include=\"Jage.Runtime\"><HintPath>refs/Jage.Runtime.dll</HintPath></Reference>\n";
    for (std::size_t i = 0; i < games.size(); ++i) {
        const std::string name(platform::file_name(games[i]));
        project += "    <Reference Include=\"" + xml(name.substr(0, name.size() - platform::extension(name).size())) + "\"><HintPath>refs/" + xml(name) + "</HintPath><Aliases>game" + std::to_string(i) + "</Aliases></Reference>\n";
    }
    for (std::size_t i = 0; i < refs.size(); ++i) {
        const std::string name(platform::file_name(refs[i]));
        project += "    <Reference Include=\"" + xml(name.substr(0, name.size() - platform::extension(name).size())) + "\"><HintPath>refs/" + xml(name) + "</HintPath><Aliases>lib" + std::to_string(i) + "</Aliases></Reference>\n";
    }
    project += "  </ItemGroup>\n";
    // the platform's additions: a soname, linker options for deterministic output, the compiler package
    project += target.project;
    project += "  <Import Project=\"gc.props\" />\n";
    // behind the SDK's own targets, so a target of the same name replaces theirs
    if (!target.targets.empty()) project += "  <Import Project=\"Sdk.targets\" Sdk=\"Microsoft.NET.Sdk\" />\n" + target.targets;
    project += "</Project>\n";
    const std::string gc_props = scripting::gc_msbuild(*gc);

    // keyed by every input and the toolchain's versions (never its paths), so an unchanged game reuses its library
    std::string key_text = std::string(kShellVersion) + "\n" + rid + "\n" + sdk_version + "\n" + tool("runtime_version") + "\n" + target.key + project + "\n" + entry + "\n" + gc_props;
    for (const std::string& rel : target.pack_files) key_text += "\npack " + rel;
    std::vector<std::string> files = {runtime_assembly};
    files.insert(files.end(), games.begin(), games.end());
    files.insert(files.end(), refs.begin(), refs.end());
    std::vector<std::pair<std::string, std::vector<std::uint8_t>>> inputs;
    for (const std::string& f : files) {
        inputs.emplace_back(std::string(platform::file_name(f)), std::vector<std::uint8_t>{});
        if (!platform::read_file(f, inputs.back().second)) { error = "cannot read the assembly " + f; return false; }
    }
    for (const auto& [name, bytes] : inputs) {
        r.key_inputs.push_back(name + " " + core::sha256(bytes).hex());
        key_text += "\n" + r.key_inputs.back();
    }
    const std::string key = core::sha256(key_text).hex().substr(0, 24);
    r.key = key;
    std::string cache_root;
    if (!platform::get_env("JAGE_NATIVE_CACHE", cache_root) || cache_root.empty()) cache_root = platform::join(platform::engine_cache_directory(), "native");
    const std::string cache = platform::join(cache_root, key);
    const platform::EngineRootAccess own_cache(platform::EngineRoot::NativeCache, cache_root);
    const std::string lib_name = "JageGame" + std::string(exporter->library_extension()), sym_name = "JageGame" + std::string(exporter->symbols_extension());
    r.library = platform::join(cache, lib_name);
    r.symbols = platform::join(cache, sym_name);
    for (const std::string& rel : target.pack_files) r.pack_files.push_back(platform::join(cache, std::string(platform::file_name(rel))));
    const std::string done_marker = platform::join(cache, "done");
    const auto complete = [&] { return platform::exists(done_marker) && platform::exists(r.library) && platform::exists(r.symbols) && std::ranges::all_of(r.pack_files, [](const std::string& f) { return platform::exists(f); }); };
    if (complete()) {
        (void)platform::touch_modified_time(done_marker);
        r.cached = true;
        return true;
    }

    // one path on every machine, packages inside: the debug map's and the PDB's paths feed the library and its symbols
#if defined(_WIN32)
    std::string program_data;
    if (!platform::get_env("ProgramData", program_data) || program_data.empty()) { error = "ProgramData is not set: the NativeAOT work folder lies in %ProgramData%\\jage-native"; return false; }
    const std::string shared = platform::join(program_data, "jage-native");
#else
    const std::string shared = "/tmp/jage-native";
#endif
    std::string root;
    if (!native_work_root(shared, root, error)) return false;
    const platform::EngineRootAccess own_work(platform::EngineRoot::NativeWork, root);
    const std::string work = platform::join(root, key), lock = work + ".lock";
    platform::FileLock work_lock;
    if (!lock_native_work(work_lock, lock, g.lock_wait_ms, error)) return false;
    // the build that held the lock may have compiled this very library
    if (complete()) {
        (void)platform::touch_modified_time(done_marker);
        r.cached = true;
        return true;
    }
    if (platform::exists(work) && !platform::remove_directory(work)) { error = "cannot clear " + work; return false; }
    // remove work on every exit while keeping work.lock
    struct WorkCleanup {
        const std::string& dir;
        ~WorkCleanup() { if (platform::exists(dir)) (void)platform::remove_directory(dir); }
    } work_cleanup{work};
    const std::string src = platform::join(work, "src"), publish = platform::join(work, "publish"), restored = platform::join(work, "packages");
    if (!platform::create_directories(platform::join(src, "refs"))) { error = "cannot create " + src; return false; }
    for (const auto& [name, bytes] : inputs)
        if (!platform::write_file(platform::join(src, "refs/" + name), bytes)) { error = "cannot write " + name + " into " + src; return false; }
    // an empty Directory.Build.props and .targets keep MSBuild from importing anything above the work folder
    if (!platform::write_text(platform::join(src, "JageGame.csproj"), project) || !platform::write_text(platform::join(src, "Entry.cs"), entry) || !platform::write_text(platform::join(src, "gc.props"), gc_props) ||
        !platform::write_text(platform::join(src, "Directory.Build.props"), "<Project />\n") || !platform::write_text(platform::join(src, "Directory.Build.targets"), "<Project />\n")) { error = "cannot write the project into " + src; return false; }
    // the compiler's variables are the child's alone: the editor and the MCP server compile in process, beside threads that read the environment
    const std::pair<const char*, std::string> variables[] = {
        {"ZERO_AR_DATE", "1"}, {"DOTNET_ROOT", home}, {"NUGET_PACKAGES", restored}, {"DOTNET_CLI_HOME", cli_home.empty() ? platform::join(work, "home") : cli_home}};
    std::vector<std::pair<std::string, std::string>> environment;
    for (const auto& [k, v] : scripting::dotnet_environment()) environment.emplace_back(k, v);
    for (const auto& [k, v] : variables)
        if (!v.empty()) environment.emplace_back(k, v);
    // the targets start them by name
    if (!target.tools.empty()) {
        std::string path;
        (void)platform::get_env("PATH", path);
        environment.emplace_back("PATH", target.tools + ":" + path);
    }
    const scripting::DotnetCallTemp temp;
    temp.add_to(environment);
    // MSBuild's Exec tasks run a script in the temp folder, and NativeAOT's do not quote its path: a blank or a letter outside ASCII there reads as a missing linker
    const std::string scratch = platform::join(work, "temp");
    if (!platform::create_directories(scratch)) { error = "cannot create " + scratch; return false; }
    for (auto& [name, value] : environment) if (name == "TMPDIR" || name == "TEMP" || name == "TMP") value = scratch;
    const std::string csproj = platform::join(src, "JageGame.csproj");
    std::vector<std::string> args = {"publish", csproj, "-c", "Release", "-r", rid, "-o", publish, "--nologo", "-v:minimal", "-nodeReuse:false", "-p:UseSharedCompilation=false", "-p:RestorePackagesPath=" + restored};
    if (!nuget.empty()) args.push_back("-p:RestoreConfigFile=" + nuget);
    // another platform's runtime brings its NativeAOT pack along
    if (const std::string packs = platform::join(g.runtime, "nuget"); platform::is_directory(packs)) args.push_back("-p:RestoreAdditionalProjectSources=" + packs);
    for (const std::string& p : target.properties) args.push_back("-p:" + p);
    std::vector<std::string_view> argv(args.begin(), args.end());
    platform::ProcessResult pr;
    core::emit(core::Severity::Info, "build", "compiling the game's C# with NativeAOT in " + work);
    if (!run_process_under_lock(work_lock, dotnet, argv, pr, src, environment)) { error = "cannot start " + dotnet; return false; }
    r.log = pr.stdout_text + pr.stderr_text;
    if (pr.exit_code != 0 || !platform::exists(platform::join(publish, lib_name))) {
        // the compiler's warnings are errors here: every line that names one
        std::string lines;
        std::size_t at = 0;
        while (at < r.log.size()) {
            const std::size_t end = std::min(r.log.find('\n', at), r.log.size());
            const std::string_view line(r.log.data() + at, end - at);
            if (line.find("error") != std::string_view::npos || line.find("warning") != std::string_view::npos) lines += "\n  " + std::string(line);
            at = end + 1;
        }
        error = "NativeAOT did not compile the game (" + work + "):" + (lines.empty() ? "\n" + r.log : lines);
        // .NET's line for a missing linker names no package
        if (const std::string_view fix = modules::native_linker_fix(host_platform()); !fix.empty() && r.log.find("Platform linker") != std::string::npos) error += "\n  " + std::string(fix);
        return false;
    }
    // the symbols beside the library, or where the linker wrote them when publish copies the library alone
    std::string symbols = platform::join(publish, sym_name);
    if (!platform::exists(symbols)) symbols = platform::join(src, "obj/Release/net10.0/" + rid + "/native/" + sym_name);
    if (!platform::exists(symbols)) { error = "NativeAOT wrote no symbol file " + sym_name + " in " + publish; return false; }
    if (platform::exists(cache) && !platform::remove_directory(cache)) { error = "cannot clear " + cache; return false; }
    if (!copy_tree(platform::join(publish, lib_name), r.library, error) || !copy_tree(symbols, r.symbols, error)) return false;
    // the runtime pack as NuGet restored it: lower-case id, then the version
    const std::string pack = platform::join(restored, "microsoft.netcore.app.runtime.nativeaot." + rid + "/" + tool("runtime_version"));
    for (std::size_t i = 0; i < target.pack_files.size(); ++i) {
        const std::string from = platform::join(pack, target.pack_files[i]);
        if (!platform::exists(from)) { error = "the NativeAOT runtime pack of " + rid + " has no " + target.pack_files[i] + " (" + pack + ")"; return false; }
        if (!copy_tree(from, r.pack_files[i], error)) return false;
    }
    if (!platform::write_text(platform::join(cache, "Entry.cs"), entry)) { error = "cannot write " + cache + "/Entry.cs"; return false; }
    // the text the key hashes, so two entries of one game name the input that moved
    if (!platform::write_text(platform::join(cache, "key.txt"), key_text)) { error = "cannot write " + cache + "/key.txt"; return false; }
    if (!platform::write_text(platform::join(cache, "done"), key + "\n")) { error = "cannot write " + cache + "/done"; return false; }
    return true;
}

bool store_symbols(const std::string& from, const std::string& dir, const std::string& build_id, std::string& out, std::string& error) {
    out = platform::join(platform::join(dir, build_id), std::string(platform::file_name(from)));
    if (platform::exists(out) && !platform::remove_directory(out) && !platform::remove_file(out)) { error = "cannot replace " + out; return false; }
    return copy_tree(from, out, error);
}

void prune_symbols(const std::string& dir, std::string_view keep_id, std::size_t keep, std::vector<std::string>& removed, std::vector<std::string>& failed) {
    std::vector<platform::FileInfo> entries;
    if (keep == 0 || !platform::list_directory(dir, entries)) return;
    const auto is_build_id = [](std::string_view name) {
        return name.size() == 64 && std::ranges::all_of(name, [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
    };
    std::vector<const platform::FileInfo*> older;
    bool kept_own = false;
    for (const platform::FileInfo& e : entries) {
        if (!e.directory || e.link || !is_build_id(e.name)) continue;
        if (e.name == keep_id) kept_own = true;
        else older.push_back(&e);
    }
    // newest first; a tie goes by name, which a clock's resolution can leave
    std::ranges::sort(older, [](const platform::FileInfo* a, const platform::FileInfo* b) { return a->modified_ns != b->modified_ns ? a->modified_ns > b->modified_ns : a->name > b->name; });
    const std::size_t room = keep - (kept_own ? 1 : 0);
    for (std::size_t i = room; i < older.size(); ++i) {
        const std::string path = platform::join(dir, older[i]->name);
        (platform::remove_directory(path) ? removed : failed).push_back(path);
    }
}

}  // namespace jage::build
