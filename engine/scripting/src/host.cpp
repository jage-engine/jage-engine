// The script host: units on a world and its simulation (manual chapter 22).
#include "jage/core/profile_stream.hpp"
#include <algorithm>
#include <atomic>
#include <mutex>

#include "clr.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/android.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/termination.hpp"
#include "jage/platform/time.hpp"
#include "jage/schema/schema.hpp"
#include "jage/scripting/host.hpp"
#include "jage/scripting/managed_call.hpp"
#include "jage/scripting/scripting.hpp"
#include "jage/scripting/unit_load.hpp"

namespace jage::scripting {

namespace {

void remove_private_copy(std::string& copy) {
    if (copy.empty()) return;
    const std::string dir(platform::parent_path(copy));
    (void)platform::remove_file(copy);
    copy.clear();
    if (!dir.empty()) {
        std::vector<platform::FileInfo> left;
        if (platform::list_directory(dir, left) && left.empty()) (void)platform::remove_directory(dir);
    }
}

}  // namespace

namespace {
std::atomic<std::uint64_t> g_next_steps_owner{1};
// never closed: libraries whose code cannot go (a NativeAOT runtime, a unit whose migration steps stay listed)
struct ResidentLibraries {
    std::mutex mutex;
    std::vector<std::pair<std::string, std::unique_ptr<platform::Library>>> libraries;
    std::vector<void*> java_loaded;  // the JNI_OnLoad functions that ran: once in a process
};
ResidentLibraries& resident_libraries() {
    static auto* resident = new ResidentLibraries();
    return *resident;
}
#if defined(__ANDROID__)
// Whether a resident library's JNI_OnLoad already ran in this process; mark lists it.
bool java_load_listed(void* onload, bool mark) {
    ResidentLibraries& r = resident_libraries();
    const std::lock_guard lock(r.mutex);
    if (std::ranges::find(r.java_loaded, onload) != r.java_loaded.end()) return true;
    if (mark) r.java_loaded.push_back(onload);
    return false;
}
#endif
platform::Library* keep_resident_library(platform::Library&& library, std::string key = {}) {
    if (!library.loaded()) return nullptr;
    ResidentLibraries& r = resident_libraries();
    const std::lock_guard lock(r.mutex);
    r.libraries.emplace_back(std::move(key), std::make_unique<platform::Library>(std::move(library)));
    return r.libraries.back().second.get();
}
platform::Library* find_resident_library(std::string_view key) {
    if (key.empty()) return nullptr;
    ResidentLibraries& r = resident_libraries();
    const std::lock_guard lock(r.mutex);
    for (const auto& [k, lib] : r.libraries) if (k == key && lib != nullptr && lib->loaded()) return lib.get();
    return nullptr;
}
std::string library_cache_key(std::string_view path) {
    const std::string c = platform::canonical_path(path);
    return c.empty() ? platform::normalize(path) : c;
}
platform::Library* open_resident_game_library(std::string_view path, std::string& error) {
    const std::string key = library_cache_key(path);
    if (platform::Library* existing = find_resident_library(key)) return existing;
    platform::Library lib;
    if (!lib.open(path, error)) return nullptr;
#if defined(__ANDROID__)
    if (void* onload = lib.symbol("JNI_OnLoad"); onload != nullptr && platform::java_context().vm == nullptr) {
        core::emit(core::Severity::Info, "scripting", std::string(path) + ": no Java VM in this process, so its JNI_OnLoad did not run and System.Security.Cryptography is not available");
    } else if (onload != nullptr && !java_load_listed(onload, false)) {
        const core::Nanoseconds t0 = core::now();
        if (!platform::run_jni_onload(onload, error)) {
            error = std::string(path) + ": " + error;
            (void)keep_resident_library(std::move(lib), key);
            return nullptr;
        }
        (void)java_load_listed(onload, true);
        const std::int64_t us = (core::now() - t0) / 1000;
        core::emit(core::Severity::Info, "scripting", "the game library's JNI_OnLoad ran in " + std::to_string(us / 1000) + "." + std::to_string(us % 1000 / 100) + " ms");
    }
#endif
    return keep_resident_library(std::move(lib), key);
}
LeavingCode g_kept;  // the thread that plays

// True: a debugger is attached, and the context left but stays loaded.
bool keep_for_debugger(std::int32_t& clr, bool schemas, std::string_view name) {
    if (clr <= 0 || !debugger_attached() || clr_unload_in_steps(clr, schemas, ClrUnloadStep::Keep) != 1) return false;
    g_kept.contexts.push_back({std::string(name), std::exchange(clr, 0), schemas});
    return true;
}

// Removes owner's migration steps before closing code; when removal stays refused, abandons the steps and keeps the code resident.
bool retire_code(std::uint64_t owner, std::string_view name, std::string_view where, platform::Library& library, std::string& copy, std::int32_t& clr, int max_tries) {
    std::string error;
    bool removed = false;
    for (int tries = 0; tries < max_tries && !(removed = schema::remove_migrations(owner, error)); ++tries) {}
    if (!removed) {
        schema::abandon_migrations(owner);
        mark_migration_steps_abandoned(owner);
        core::emit(core::Severity::Error, "scripting", std::string(where) + ": " + std::string(name) + ": " + error + "; its code stays resident with its steps listed");
        keep_resident_library(std::move(library));
        copy.clear();
        clr = 0;
        return false;
    }
    if (!release_migration_steps(owner)) {
        keep_resident_library(std::move(library));  // an inspector call still runs in it
        copy.clear();
        clr = 0;
        return false;
    }
    library.close();
    remove_private_copy(copy);
    if (clr > 0 && !keep_for_debugger(clr, false, name)) {
        bool collected = false;
        std::string unload_error;
        if (!clr_unload(clr, collected, unload_error)) core::emit(core::Severity::Error, "scripting", std::string(name) + ": " + unload_error);
        clr = 0;
    }
    return true;
}

// The thread that runs the project's C# owns its render objects, not the one that started the runtime.
void own_render_objects() { (void)managed_control(JAGE_CONTROL_RENDER_ADOPT); }

void tool_holds(std::string_view name) {
    core::emit(core::Severity::Info, "scripting", std::string(name) + ": a scene tool's run of the code before still goes on; that code leaves the memory when it ends");
}
}  // namespace

bool retire_schema_code(std::uint64_t owner, std::string_view name, std::string_view where, std::int32_t& clr, bool& collected, int max_tries, LeavingCode* beside) {
    collected = true;
    std::string error;
    if (owner != 0) {
        bool removed = false;
        for (int tries = 0; tries < max_tries && !(removed = schema::remove_migrations(owner, error)); ++tries) {}
        if (!removed) {
            schema::abandon_migrations(owner);
            mark_migration_steps_abandoned(owner);
            core::emit(core::Severity::Error, "scripting", std::string(where) + ": " + std::string(name) + ": " + error + "; its schema code stays resident");
            clr = 0;
            collected = false;
            return false;
        }
        if (!release_migration_steps(owner)) {
            clr = 0;
            collected = false;
            return false;
        }
    }
    if (keep_for_debugger(clr, true, name)) return true;
    if (clr > 0 && beside != nullptr && clr_unload_in_steps(clr, true, ClrUnloadStep::Begin) == 1) {
        beside->contexts.push_back({std::string(name), clr, true});
        clr = 0;
    }
    if (clr > 0) {
        std::string unload_error;
        bool runs = false;
        if (!clr_unload_schemas(clr, collected, runs, unload_error)) core::emit(core::Severity::Error, "scripting", std::string(name) + ": " + unload_error);
        else if (runs) tool_holds(name);
        else if (!collected) core::emit(core::Severity::Error, "scripting", std::string(name) + ": its schema collectible context was not collected after unload");
        clr = 0;
    }
    return true;
}

std::uint64_t next_migration_owner() noexcept { return g_next_steps_owner.fetch_add(1, std::memory_order_relaxed); }

bool load_assembly_schemas(std::string_view path, SchemaUnit& out, std::string& error, const GcProfile* gc) {
    out = {};
    if (platform::detail::refused_library(path, error)) return false;
    platform::FileInfo fi;
    if (!platform::stat(path, fi)) {
        error = "no assembly at " + std::string(path);
        return false;
    }
    out.stamp_ns = fi.modified_ns;
    out.stamp_size = fi.size;
    if (!clr_start(gc != nullptr ? *gc : default_gc_profile(), error)) return false;
    own_render_objects();
    const std::string_view file = platform::file_name(path);
    const std::string name(file.substr(0, file.size() - platform::extension(path).size()));
    const std::uint64_t owner = g_next_steps_owner.fetch_add(1, std::memory_order_relaxed);
    std::int32_t clr = 0;
    bool ok = false;
    {
        const UnitScope scope(0, name, owner);
        const RelayoutScope relayout;
        ok = clr_register_schemas(path, clr, error);
    }
    if (!ok) {
        bool collected = true;
        (void)retire_schema_code(owner, name, "schema load", clr, collected, 10);
        return false;
    }
    out.path = std::string(path);
    if (clr == 0) {
        bool collected = true;
        (void)retire_schema_code(owner, name, "schema load", clr, collected, 10);
        out.steps_owner = 0;
        out.clr = 0;
        out.collected = true;
    } else {
        out.steps_owner = owner;
        out.clr = clr;
        out.collected = false;
    }
    return true;
}

namespace { std::atomic<bool> g_hold_preparation{false}; }
void hold_assembly_preparation(bool on) noexcept { g_hold_preparation.store(on, std::memory_order_release); }

bool prepare_assembly(std::string_view path, AssemblyStep step, const GcProfile* gc) {
    std::string ignored;
    if (platform::detail::refused_library(path, ignored)) return false;
    if (step == AssemblyStep::Read || step == AssemblyStep::Types) {
        while (step == AssemblyStep::Read && g_hold_preparation.load(std::memory_order_acquire)) platform::sleep_ns(1'000'000);
        if (!platform::exists(path) || !clr_start(gc != nullptr ? *gc : default_gc_profile(), ignored)) return false;
    }
    if (step == AssemblyStep::EnterModules) own_render_objects();
    return managed_attached() && clr_prepare_game(path, static_cast<std::int32_t>(step));
}

void forget_prepared_assemblies() { clr_forget_prepared_games(); }

bool prepare_assembly_schemas(std::string_view path, std::string& error, const GcProfile* gc) {
    if (!platform::exists(path)) {
        error = "no assembly at " + std::string(path);
        return false;
    }
    return clr_start(gc != nullptr ? *gc : default_gc_profile(), error) && clr_prepare_schemas(path, error);
}

void forget_prepared_schemas() {
    std::string ignored;
    if (clr_status().started) (void)clr_prepare_schemas({}, ignored);
}

namespace { std::atomic<bool> g_hold_collection{false}; }
void hold_code_collection(bool on) noexcept { g_hold_collection.store(on, std::memory_order_release); }

void collect_code(const LeavingCode& code) {
    while (g_hold_collection.load(std::memory_order_acquire)) platform::sleep_ns(1'000'000);
    for (const LeavingCode::Context& c : code.contexts) (void)clr_unload_in_steps(c.clr, c.schemas, ClrUnloadStep::Collect);
}

void end_code(LeavingCode& code) {
    for (const LeavingCode::Context& c : code.contexts) {
        const std::int32_t left = clr_unload_in_steps(c.clr, c.schemas, ClrUnloadStep::End);
        if (c.schemas && code.schema_collected) code.schema_collected(c.clr, left == 1);
        if (left == 0) core::emit(core::Severity::Error, "scripting", c.name + ": its " + (c.schemas ? "schema " : "") + "collectible context was not collected after unload");
        else if (left == 2) tool_holds(c.name);
    }
    code.contexts.clear();
}

std::size_t kept_code() noexcept { return g_kept.contexts.size(); }

LeavingCode let_kept_code_go() {
    for (const LeavingCode::Context& c : g_kept.contexts) (void)clr_unload_in_steps(c.clr, c.schemas, ClrUnloadStep::LetGo);
    return std::exchange(g_kept, {});
}

void unload_assembly_schemas(SchemaUnit& unit, LeavingCode* beside) {
    if (unit.steps_owner == 0 && unit.clr <= 0) {
        unit = {};
        return;
    }
    const std::string_view file = platform::file_name(unit.path);
    const std::string name(file.empty() ? std::string_view("schemas") : file.substr(0, file.size() - platform::extension(unit.path).size()));
    bool collected = true;
    (void)retire_schema_code(unit.steps_owner, name, "schema unload", unit.clr, collected, 10, beside);
    unit.steps_owner = 0;
    unit.clr = 0;
    unit.collected = collected;
    unit.path.clear();
    unit.stamp_ns = 0;
    unit.stamp_size = 0;
}

bool assembly_has_start_gate(std::span<const std::uint8_t> b) {
    const auto u16 = [&](std::size_t at) -> std::uint32_t { return at + 2 <= b.size() ? static_cast<std::uint32_t>(b[at] | (b[at + 1] << 8)) : 0u; };
    const auto u32 = [&](std::size_t at) -> std::uint32_t { return at + 4 <= b.size() ? u16(at) | (u16(at + 2) << 16) : 0u; };
    if (b.size() < 0x40 || b[0] != 'M' || b[1] != 'Z') return false;
    const std::size_t pe = u32(0x3C);
    if (pe + 24 > b.size() || u32(pe) != 0x00004550u) return false;
    const std::uint32_t sections = u16(pe + 6), optional_size = u16(pe + 20);
    const std::size_t opt = pe + 24;
    const std::uint32_t magic = u16(opt);
    if (magic != 0x10b && magic != 0x20b) return false;
    const std::size_t dirs = opt + (magic == 0x20b ? 112 : 96);
    const auto file_of = [&](std::uint32_t rva) -> std::size_t {
        for (std::uint32_t s = 0; s < sections; ++s) {
            const std::size_t at = opt + optional_size + static_cast<std::size_t>(s) * 40;
            if (at + 40 > b.size()) break;
            const std::uint64_t va = u32(at + 12), sz = std::max(u32(at + 8), u32(at + 16)), raw = u32(at + 20);
            if (rva >= va && rva < va + sz) return static_cast<std::size_t>(raw + (rva - va));
        }
        return 0;
    };
    const std::size_t cli = file_of(u32(dirs + 14 * 8));
    if (cli == 0 || cli + 16 > b.size()) return false;
    const std::size_t root = file_of(u32(cli + 8));
    if (root == 0 || root + 20 > b.size() || u32(root) != 0x424A5342u) return false;
    std::size_t at = root + 16 + u32(root + 12);
    if (at + 4 > b.size()) return false;
    const std::uint32_t streams = u16(at + 2);
    at += 4;
    std::size_t tables = 0, strings = 0, tables_end = 0, strings_end = 0;
    for (std::uint32_t s = 0; s < streams && at + 8 < b.size(); ++s) {
        const std::uint64_t off = static_cast<std::uint64_t>(root) + u32(at), end_of = off + u32(at + 4);
        if (end_of > b.size()) return false;
        std::size_t name = at + 8, end = name;
        while (end < b.size() && b[end] != 0) ++end;
        const std::string_view n(reinterpret_cast<const char*>(b.data() + name), end - name);
        if (n == "#~" || n == "#-") { tables = static_cast<std::size_t>(off); tables_end = static_cast<std::size_t>(end_of); }
        else if (n == "#Strings") { strings = static_cast<std::size_t>(off); strings_end = static_cast<std::size_t>(end_of); }
        at = name + ((end - name + 4) & ~static_cast<std::size_t>(3));
    }
    if (tables == 0 || strings == 0 || tables + 24 > tables_end) return false;
    const std::uint32_t heaps = b[tables + 6];
    const std::size_t str = (heaps & 1) != 0 ? 4 : 2, guid = (heaps & 2) != 0 ? 4 : 2;
    const std::uint64_t valid = static_cast<std::uint64_t>(u32(tables + 8)) | (static_cast<std::uint64_t>(u32(tables + 12)) << 32);
    std::uint32_t rows[64] = {};
    std::size_t row_at = tables + 24;
    for (int t = 0; t < 64; ++t) if (((valid >> t) & 1u) != 0) { if (row_at + 4 > tables_end) return false; rows[t] = u32(row_at); row_at += 4; }
    if ((heaps & 0x40) != 0) row_at += 4;
    if (row_at > tables_end) return false;
    const auto index = [&](int table) -> std::size_t { return rows[table] < 65536 ? 2 : 4; };
    const auto coded = [&](std::initializer_list<int> ts, int bits) -> std::size_t {
        std::uint32_t most = 0;
        for (int t : ts) most = std::max(most, rows[t]);
        return most < (1u << (16 - bits)) ? 2 : 4;
    };
    const std::size_t sz0 = 2 + str + 3 * guid;
    const std::size_t sz1 = coded({0x00, 0x1A, 0x23, 0x01}, 2) + 2 * str;
    const std::size_t sz2 = 4 + 2 * str + coded({0x02, 0x01, 0x1B}, 2) + index(0x04) + index(0x06);
    const std::size_t td_off = row_at + static_cast<std::size_t>(rows[0x00]) * sz0 + static_cast<std::size_t>(rows[0x01]) * sz1;
    if (td_off + static_cast<std::size_t>(rows[0x02]) * sz2 > tables_end) return false;
    const auto read_idx = [&](std::size_t p, std::size_t width) -> std::uint32_t { return width == 4 ? u32(p) : u16(p); };
    const auto read_str = [&](std::uint32_t off) -> std::string_view {
        if (strings + off >= strings_end) return {};
        std::size_t p = strings + off, e = p;
        while (e < strings_end && b[e] != 0) ++e;
        return std::string_view(reinterpret_cast<const char*>(b.data() + p), e - p);
    };
    for (std::uint32_t i = 0; i < rows[0x02]; ++i) {
        const std::size_t r = td_off + static_cast<std::size_t>(i) * sz2;
        if (read_str(read_idx(r + 4, str)) == "StartGateEntry" && read_str(read_idx(r + 4 + str, str)) == "Jage.Generated") return true;
    }
    return false;
}

bool assembly_file_has_start_gate(std::string_view path) {
    std::vector<std::uint8_t> bytes;
    return platform::read_file(path, bytes) && assembly_has_start_gate(bytes);
}

bool run_assembly_start_gate(std::string_view path, bool& ran, std::string& error, const GcProfile* gc) {
    ran = false;
    if (!assembly_file_has_start_gate(path)) return true;
    (void)platform::reset_inherited_signal_dispositions();
    if (!clr_start(gc != nullptr ? *gc : default_gc_profile(), error)) return false;
    return clr_run_start_gate(path, ran, error);
}

void discard_assembly_start_gate(std::string_view path) {
    clr_discard_start_gate(path);
}

bool run_library_start_gate(std::string_view path, bool& ran, std::string& error, const GcProfile* gc) {
    ran = false;
    (void)platform::reset_inherited_signal_dispositions();
    for (const auto& [k, v] : gc_environment(gc != nullptr ? *gc : default_gc_profile())) (void)platform::set_env(k, v);
    platform::Library* lib = open_resident_game_library(path, error);
    if (lib == nullptr) return false;
    auto* gate = reinterpret_cast<JageStartGateFn>(lib->symbol(JAGE_GAME_START_GATE_SYMBOL));
    if (gate == nullptr) return true;
    ran = true;
    if (managed_call(gate, &api()) == 0) {
        error = std::string(path) + ": start gate failed (the console has the managed error)";
        return false;
    }
    return true;
}

struct ScriptHost::Unit {
    UnitInfo info;
    std::uint64_t steps_owner = g_next_steps_owner.fetch_add(1, std::memory_order_relaxed);  // owns the unit's migration steps
    platform::Library library;
    std::string copy;  // the private copy a module loads from
    JageModuleEntryFn entry = nullptr;
    JageModuleExitFn exit = nullptr;
    std::int32_t clr = 0;
    bool entered = false;
    ~Unit() {
        if (steps_owner != 0) (void)retire_code(steps_owner, info.name, "unit teardown", library, copy, clr, 10);
    }
    struct Watched { std::string path; std::int64_t ns = 0; std::uint64_t size = 0; };
    std::vector<Watched> dependencies;  // an assembly's own dependencies, stamped when the host first sees them loaded
    // a reload the schema refused: the file it saw, and when the next try may run
    std::int64_t refused_ns = 0;
    std::uint64_t refused_size = 0;
    core::Nanoseconds retry_after = 0;
    core::Nanoseconds backoff = 0;
    bool reload_waits = false;  // for the debugger to detach
};

namespace {

std::atomic<std::uint64_t> g_copies{0};

bool stamp(std::string_view path, std::int64_t& ns, std::uint64_t& size) {
    platform::FileInfo fi;
    if (!platform::stat(path, fi)) return false;
    ns = fi.modified_ns;
    size = fi.size;
    return true;
}

std::string private_copy(std::string_view path, std::string& error) {
    std::vector<std::uint8_t> bytes;
    if (!platform::read_file(path, bytes)) {
        error = "cannot read " + std::string(path);
        return {};
    }
    const std::string dir = module_copy_directory();
    (void)platform::create_directories(dir);
    const std::string name(platform::file_name(path));
    const std::string ext(platform::extension(path));
    const std::string copy = platform::join(dir, name.substr(0, name.size() - ext.size()) + "-" + std::to_string(g_copies.fetch_add(1, std::memory_order_relaxed) + 1) + ext);
    if (!platform::write_file(copy, bytes)) {
        error = "cannot write " + copy;
        return {};
    }
    return copy;
}

}  // namespace

namespace {
struct PreparedModule {
    std::string key;
    platform::Library library;
    std::string copy;
    std::int64_t stamp_ns = 0;
    std::uint64_t stamp_size = 0;
};
struct PreparedModules {
    std::mutex mutex;
    std::vector<PreparedModule> entries;
};
PreparedModules& prepared_modules() {
    static auto* m = new PreparedModules();
    return *m;
}
void store_prepared_module(PreparedModule&& entry) {
    PreparedModule replaced;
    {
        PreparedModules& pm = prepared_modules();
        const std::lock_guard lock(pm.mutex);
        for (PreparedModule& e : pm.entries) {
            if (e.key == entry.key) {
                replaced = std::move(e);
                e = std::move(entry);
                break;
            }
        }
        if (!entry.key.empty()) pm.entries.push_back(std::move(entry));
    }
    if (replaced.library.loaded()) replaced.library.close();
    remove_private_copy(replaced.copy);
}
bool take_prepared_module(std::string_view key, platform::Library& library, std::string& copy, std::int64_t& stamp_ns, std::uint64_t& stamp_size) {
    PreparedModules& pm = prepared_modules();
    const std::lock_guard lock(pm.mutex);
    for (auto it = pm.entries.begin(); it != pm.entries.end(); ++it) {
        if (it->key != key) continue;
        library = std::move(it->library);
        copy = std::move(it->copy);
        stamp_ns = it->stamp_ns;
        stamp_size = it->stamp_size;
        pm.entries.erase(it);
        return true;
    }
    return false;
}
}  // namespace

void discard_module_start_gate(std::string_view path) {
    platform::Library lib;
    std::string copy;
    std::int64_t ns = 0;
    std::uint64_t sz = 0;
    if (!take_prepared_module(library_cache_key(path), lib, copy, ns, sz)) return;
    lib.close();
    remove_private_copy(copy);
}

bool run_module_start_gate(std::string_view path, bool& ran, std::string& error) {
    ran = false;
    platform::Library lib;
    std::string copy;
    std::int64_t stamp_ns = 0;
    std::uint64_t stamp_size = 0;
    if (platform::parent_path(path).empty()) {
        if (!lib.open(path, error)) return false;
    } else {
        if (!stamp(path, stamp_ns, stamp_size)) {
            error = "no module at " + std::string(path);
            return false;
        }
        copy = private_copy(path, error);
        if (copy.empty() || !lib.open(copy, error)) return false;
    }
    auto* gate = reinterpret_cast<JageStartGateFn>(lib.symbol(JAGE_MODULE_START_GATE_SYMBOL));
    if (gate == nullptr) { lib.close(); remove_private_copy(copy); return true; }
    ran = true;
    const std::int32_t ok = managed_call(gate, &api());
    if (ok == 0) {
        lib.close();
        remove_private_copy(copy);
        error = std::string(path) + ": module start gate failed";
        return false;
    }
    store_prepared_module(PreparedModule{library_cache_key(path), std::move(lib), std::move(copy), stamp_ns, stamp_size});
    return true;
}

std::string module_copy_directory() { return platform::join(platform::process_temp_directory(), "modules"); }

ScriptHost::ScriptHost(ecs::World& world, sim::Simulation& sim) : world_(world), sim_(bind(sim)) {
    // before any .NET runtime starts and saves the signal actions it chains to
    (void)platform::reset_inherited_signal_dispositions();
    track_world(world_);
}

ScriptHost::~ScriptHost() {
    std::string error;
    // unload() takes the unit out whether or not its context was collected
    while (!units_.empty()) {
        Unit& u = *units_.back();
        bool removed = false;
        for (int tries = 0; tries < 10 && !(removed = schema::remove_migrations(u.steps_owner, error)); ++tries) {}
        if (!removed) {
            schema::abandon_migrations(u.steps_owner);
            mark_migration_steps_abandoned(u.steps_owner);
            core::emit(core::Severity::Error, "scripting", "unload at shutdown: " + u.info.name + ": " + error + "; its code stays resident with its steps listed");
            leave_keeping(u);
            keep_resident_library(std::move(u.library));
            u.copy.clear();
            u.clr = 0;  // the collectible context is never unloaded
            u.steps_owner = 0;  // already abandoned above; ~Unit must not retry removal
            const std::uint32_t id = u.info.id;
            units_.pop_back();
            std::erase_if(infos_, [id](const UnitInfo& i) { return i.id == id; });
            continue;
        }
        if (!unload(u.info.id, error)) core::emit(core::Severity::Error, "scripting", "unload at shutdown: " + error);
    }
    untrack_world(world_);
    unbind(sim_);
}

const UnitInfo* ScriptHost::unit(std::uint32_t id) const noexcept JAGE_LIFETIMEBOUND {
    for (const UnitInfo& i : infos_)
        if (i.id == id) return &i;
    return nullptr;
}

std::uint64_t ScriptHost::migration_owner(std::uint32_t id) const noexcept {
    for (const auto& u : units_)
        if (u->info.id == id) return u->steps_owner;
    return 0;
}

bool ScriptHost::context_alive(std::uint32_t id) const {
    const auto it = std::find_if(units_.begin(), units_.end(), [id](const auto& u) { return u->info.id == id; });
    return it != units_.end() && (*it)->info.kind == UnitKind::Assembly && (*it)->entered && clr_alive((*it)->clr) == 1;
}

std::int32_t ScriptHost::clr_handle(std::uint32_t id) const noexcept {
    const auto it = std::find_if(units_.begin(), units_.end(), [id](const auto& u) { return u->info.id == id; });
    return it != units_.end() && (*it)->info.kind == UnitKind::Assembly ? (*it)->clr : 0;
}

bool ScriptHost::enter(Unit& u, bool reload, std::string& error) {
    JAGE_PROFILE_ZONE("script-enter", "scripting");
    const UnitScope scope(u.info.id, u.info.name, u.steps_owner);
    const RelayoutScope relayout;
    const schema::SystemBatch systems;  // the unit's declarations reach the listing together, at the end
    const std::uint32_t flags = reload ? JAGE_ENTRY_RELOAD : 0u;
    if (u.info.kind == UnitKind::Assembly) {
        // The private hosting bit is consumed by Host.Load before entering the game.
        constexpr std::uint32_t prepare_jit = 1u << 31;
        if (!clr_load(u.info.path, sim_, flags | (prepare_jit_ ? prepare_jit : 0u), u.clr, error)) {
            (void)remove_unit_systems(sim_, u.info.id);
            return false;
        }
    } else if (JAGE_PROFILE_ZONE("game-setup", "script"); managed_call(u.entry, &api(), sim_, flags) == 0) {
        error = u.info.name + ": the entry refused the engine (ABI version or layout) or a type registration failed";
        (void)remove_unit_systems(sim_, u.info.id);
        return false;
    }
    u.entered = true;
    ++u.info.loads;
    return true;
}

void ScriptHost::leave(Unit& u) {
    {
        const schema::SystemBatch systems;
        (void)remove_unit_systems(sim_, u.info.id);
    }
    if (!u.entered) return;
    u.entered = false;
    if (u.info.kind == UnitKind::Assembly && keep_for_debugger(u.clr, false, u.info.name)) {
        u.info.last_unload_collected = true;
    } else if (u.info.kind == UnitKind::Assembly && leaving_ != nullptr && clr_unload_in_steps(u.clr, false, ClrUnloadStep::Begin) == 1) {
        leaving_->contexts.push_back({u.info.name, std::exchange(u.clr, 0), false});
        u.info.last_unload_collected = true;
    } else if (u.info.kind == UnitKind::Assembly) {
        bool collected = false;
        std::string error;
        if (!clr_unload(u.clr, collected, error)) core::emit(core::Severity::Error, "scripting", u.info.name + ": " + error);
        u.info.last_unload_collected = collected;
        if (!collected) core::emit(core::Severity::Error, "scripting", u.info.name + ": its collectible context was not collected after unload");
        u.clr = 0;
    } else if (u.exit != nullptr) {
        managed_call(u.exit);
    }
    code_left();
}

// A reload's first half: systems and exit run, but the library or managed context stays until the new code entered.
void ScriptHost::leave_keeping(Unit& u) {
    {
        const schema::SystemBatch systems;
        (void)remove_unit_systems(sim_, u.info.id);
    }
    if (!u.entered) return;
    u.entered = false;
    if (u.info.kind == UnitKind::Assembly) {
        if (!clr_leave(u.clr)) core::emit(core::Severity::Error, "scripting", u.info.name + ": its managed unit did not leave");
    } else if (u.exit != nullptr) {
        managed_call(u.exit);
    }
    code_left();
}

bool ScriptHost::refuse_reload(Unit& u, std::int64_t ns, std::uint64_t size, const std::string& why, bool reentered, std::string& error) {
    const bool same = ns == u.refused_ns && size == u.refused_size;
    u.backoff = same && u.backoff != 0 ? std::min<core::Nanoseconds>(u.backoff * 2, 32'000'000'000) : 1'000'000'000;
    u.refused_ns = ns;
    u.refused_size = size;
    u.retry_after = core::now() + u.backoff;
    error = "reload of " + u.info.name + " refused" + (reentered ? " after leaving; the previous code was entered again" : "") + "; retry in " +
            std::to_string(u.backoff / 1'000'000'000) + " s: " + why;
    core::emit(core::Severity::Error, "scripting", error);
    return false;
}

void ScriptHost::retry_reload_now(std::uint32_t id) noexcept {
    for (const auto& u : units_)
        if (u->info.id == id) u->retry_after = 0;
}

bool ScriptHost::load_module(std::string_view path, std::string& error) {
    const UnitLoad loading;
    auto u = std::make_unique<Unit>();
    u->info.id = next_id_++;
    u->info.kind = UnitKind::Module;
    u->info.path = std::string(path);
    const std::string_view file = platform::file_name(path);
    u->info.name = std::string(file.substr(0, file.size() - platform::extension(path).size()));
    // Reuse the image opened by run_module_start_gate so static state survives into jage_module_entry.
    if (!take_prepared_module(library_cache_key(path), u->library, u->copy, u->info.stamp_ns, u->info.stamp_size)) {
        // a bare file name is a library the system's linker finds (an installed package's): loaded as it is, never reloaded
        if (platform::parent_path(path).empty()) {
            if (!u->library.open(path, error)) return false;
        } else {
            if (!stamp(path, u->info.stamp_ns, u->info.stamp_size)) {
                error = "no module at " + std::string(path);
                return false;
            }
            u->copy = private_copy(path, error);
            if (u->copy.empty() || !u->library.open(u->copy, error)) return false;
        }
    }
    u->entry = reinterpret_cast<JageModuleEntryFn>(u->library.symbol(JAGE_MODULE_ENTRY_SYMBOL));
    u->exit = reinterpret_cast<JageModuleExitFn>(u->library.symbol(JAGE_MODULE_EXIT_SYMBOL));
    if (u->entry == nullptr) {
        error = u->info.name + " exports no " JAGE_MODULE_ENTRY_SYMBOL;
        return false;
    }
    if (!enter(*u, false, error)) return false;
    infos_.push_back(u->info);
    units_.push_back(std::move(u));
    core::emit(core::Severity::Info, "scripting", "loaded module " + infos_.back().name);
    return true;
}

bool ScriptHost::load_assembly(std::string_view path, std::string& error, const GcProfile* gc) {
    const UnitLoad loading;
    if (platform::detail::refused_library(path, error)) return false;
    core::ProfileStep runtime_step("Start .NET", "Scripting");
    if (!clr_start(gc != nullptr ? *gc : default_gc_profile(), error)) return false;
    runtime_step.finish();
    core::ProfileStep assembly_step("Load the game code", "Scripting");
    auto u = std::make_unique<Unit>();
    u->info.id = next_id_++;
    u->info.kind = UnitKind::Assembly;
    u->info.path = std::string(path);
    const std::string_view file = platform::file_name(path);
    u->info.name = std::string(file.substr(0, file.size() - platform::extension(path).size()));
    if (!stamp(path, u->info.stamp_ns, u->info.stamp_size)) {
        error = "no assembly at " + std::string(path);
        return false;
    }
    own_render_objects();
    // the process's game code for the protocol version, unless a signed manifest or the host set it first (manual 27, "Protocol version")
    const std::string sources = assembly_sources(path);
    const bool named = set_running_code(sources, sources == "untrusted" ? assembly_sources_why(path) : u->info.name, path);
    if (!enter(*u, false, error)) {
        if (named) clear_running_code();
        return false;
    }
    infos_.push_back(u->info);
    units_.push_back(std::move(u));
    core::emit(core::Severity::Info, "scripting", "loaded assembly " + infos_.back().name + " (content " + assembly_content_hash(path) + ", inputs " + assembly_inputs(path) +
                                                      ", sources " + sources + ")");
    return true;
}

bool ScriptHost::load_static(std::string_view name, JageModuleEntryFn entry, JageModuleExitFn exit, std::string& error) {
    const UnitLoad loading;
    if (entry == nullptr) {
        error = "a static unit needs an entry";
        return false;
    }
    auto u = std::make_unique<Unit>();
    u->info.id = next_id_++;
    u->info.kind = UnitKind::Static;
    u->info.name = std::string(name);
    u->entry = entry;
    u->exit = exit;
    if (!enter(*u, false, error)) return false;
    infos_.push_back(u->info);
    units_.push_back(std::move(u));
    return true;
}

bool ScriptHost::load_library(std::string_view path, std::string& error) {
    platform::Library* lib = open_resident_game_library(path, error);
    if (lib == nullptr) return false;
    auto* entry = reinterpret_cast<JageModuleEntryFn>(lib->symbol(JAGE_GAME_ENTRY_SYMBOL));
    auto* exit = reinterpret_cast<JageModuleExitFn>(lib->symbol(JAGE_GAME_EXIT_SYMBOL));
    if (entry == nullptr) {
        error = std::string(path) + " exports no " JAGE_GAME_ENTRY_SYMBOL;
        return false;
    }
    const std::string_view file = platform::file_name(path);
    if (!load_static(file.substr(0, file.size() - platform::extension(path).size()), entry, exit, error)) return false;
    infos_.back().path = units_.back()->info.path = std::string(path);
    core::emit(core::Severity::Info, "scripting", "loaded the game library " + infos_.back().name);
    return true;
}

namespace {
std::string waits_for_debugger(const UnitInfo& i) {
    return i.name + " keeps the code it runs while a debugger is attached: detach it in your code editor, and the new code loads by itself";
}
}  // namespace

bool ScriptHost::reload(std::uint32_t id, std::string& error) {
    const UnitLoad loading;
    const auto it = std::find_if(units_.begin(), units_.end(), [id](const auto& u) { return u->info.id == id; });
    if (it == units_.end()) {
        error = "no unit " + std::to_string(id);
        return false;
    }
    Unit& u = **it;
    if (u.info.kind == UnitKind::Static) {
        error = u.info.name + " is linked statically";
        return false;
    }
    u.reload_waits = u.info.kind == UnitKind::Assembly && debugger_attached();
    if (u.reload_waits) {
        error = waits_for_debugger(u.info);
        return false;
    }
    if (world_.pending_command_count() != 0) world_.playback();
    const core::Nanoseconds t0 = core::now();
    std::int64_t ns = 0;
    std::uint64_t size = 0;
    if (!stamp(u.info.path, ns, size)) {
        error = "no file at " + u.info.path;
        return false;
    }
    // a refused reload waits out its back-off, unless the file changed again
    // a refused reload waits out its back-off quietly: the refusal itself was logged once
    if (u.retry_after != 0 && ns == u.refused_ns && size == u.refused_size && core::now() < u.retry_after) {
        error.clear();
        return false;
    }
    // the schema must be able to change definitions before the old code leaves
    std::string why;
    if (!schema::probe_drain("scripting reload", why)) return refuse_reload(u, ns, size, why, false, error);
    platform::Library next;
    std::string copy;
    JageModuleEntryFn entry = nullptr;
    if (u.info.kind == UnitKind::Module) {
        // the new copy opens before the old one leaves, so a file caught mid-write keeps the running module
        copy = private_copy(u.info.path, error);
        if (copy.empty() || !next.open(copy, error)) {
            remove_private_copy(copy);
            return false;
        }
        entry = reinterpret_cast<JageModuleEntryFn>(next.symbol(JAGE_MODULE_ENTRY_SYMBOL));
        if (entry == nullptr) {
            error = u.info.name + " exports no " JAGE_MODULE_ENTRY_SYMBOL;
            next.close();
            remove_private_copy(copy);
            return false;
        }
    }
    // the old code's migration steps go once the new code was found; the new code registers its own
    if (!schema::remove_migrations(u.steps_owner, why)) {
        next.close();
        remove_private_copy(copy);
        return refuse_reload(u, ns, size, why, false, error);
    }
    const bool old_idle = release_migration_steps(u.steps_owner);
    // the old unit leaves but stays restorable until the new one entered
    leave_keeping(u);
    platform::Library old_library;
    std::string old_copy;
    const JageModuleEntryFn old_entry = u.entry;
    const JageModuleExitFn old_exit = u.exit;
    const std::int32_t old_clr = u.clr;
    if (u.info.kind == UnitKind::Module) {
        old_library = std::move(u.library);
        old_copy = u.copy;
        u.library = std::move(next);
        u.copy = std::move(copy);
        u.entry = entry;
        u.exit = reinterpret_cast<JageModuleExitFn>(u.library.symbol(JAGE_MODULE_EXIT_SYMBOL));
    } else {
        u.clr = 0;
    }
    reset_batch_status();
    const bool ok = enter(u, true, error);
    if (!ok && last_batch_status() == BatchStatus::RefusedByDrain) {
        // the new code goes (removing any steps it registered or keeping it resident), the old enters again from what was kept
        const std::string refusal = error;
        if (!retire_code(u.steps_owner, u.info.name, "refused reload", u.library, u.copy, u.clr, 1))
            u.steps_owner = g_next_steps_owner.fetch_add(1, std::memory_order_relaxed);
        const UnitScope scope(u.info.id, u.info.name, u.steps_owner);
        const RelayoutScope relayout;
        if (u.info.kind == UnitKind::Module) {
            u.library = std::move(old_library);
            u.copy = old_copy;
            u.entry = old_entry;
            u.exit = old_exit;
            const schema::SystemBatch systems;
            u.entered = u.entry != nullptr && managed_call(u.entry, &api(), sim_, JAGE_ENTRY_RELOAD) != 0;
        } else {
            u.clr = old_clr;
            const schema::SystemBatch systems;
            u.entered = clr_reenter(old_clr, sim_, JAGE_ENTRY_RELOAD);
        }
        if (!u.entered) (void)remove_unit_systems(sim_, u.info.id);
        if (!u.entered) core::emit(core::Severity::Error, "scripting", u.info.name + ": the previous code did not enter again after the refused reload");
        u.info.last_reload_ns = core::now() - t0;
        for (UnitInfo& i : infos_)
            if (i.id == id) i = u.info;
        return refuse_reload(u, ns, size, refusal, true, error);
    }
    if (!ok) {
        if (!retire_code(u.steps_owner, u.info.name, "failed reload", u.library, u.copy, u.clr, 1))
            u.steps_owner = g_next_steps_owner.fetch_add(1, std::memory_order_relaxed);
    }
    // the old code goes for good
    if (u.info.kind == UnitKind::Module && !old_idle) {
        keep_resident_library(std::move(old_library));  // an inspector call still runs in it
    } else if (u.info.kind == UnitKind::Module) {
        old_library.close();
        remove_private_copy(old_copy);
    } else if (std::int32_t left = old_clr; left != 0 && !keep_for_debugger(left, false, u.info.name)) {
        bool collected = false;
        std::string e;
        if (!clr_unload(old_clr, collected, e)) core::emit(core::Severity::Error, "scripting", u.info.name + ": " + e);
        u.info.last_unload_collected = collected;
        if (!collected) core::emit(core::Severity::Error, "scripting", u.info.name + ": its collectible context was not collected after unload");
    }
    u.info.stamp_ns = ns;
    u.info.stamp_size = size;
    // the dependencies keep their paths with the stamps this reload saw: a file caught mid-write reloads again when it is complete
    for (Unit::Watched& w : u.dependencies) (void)stamp(w.path, w.ns, w.size);
    u.retry_after = 0;
    u.backoff = 0;
    if (ok) u.dependencies.clear();  // the new context reports what it loaded
    u.info.last_reload_ns = core::now() - t0;
    for (UnitInfo& i : infos_)
        if (i.id == id) i = u.info;
    if (ok) core::emit(core::Severity::Info, "scripting", "reloaded " + u.info.name + " in " + std::to_string(u.info.last_reload_ns / 1000) + " us");
    // the game's code follows a reload of the assembly that set it: the next connection sends the new value (manual 27, "Protocol version")
    if (ok && u.info.kind == UnitKind::Assembly) {
        const std::string sources = assembly_sources(u.info.path);
        (void)reload_running_code(u.info.path, sources, sources == "untrusted" ? assembly_sources_why(u.info.path) : u.info.name);
    }
    return ok;
}

bool ScriptHost::unload(std::uint32_t id, std::string& error) {
    const auto it = std::find_if(units_.begin(), units_.end(), [id](const auto& u) { return u->info.id == id; });
    if (it == units_.end()) {
        error = "no unit " + std::to_string(id);
        return false;
    }
    Unit& u = **it;
    if (!schema::remove_migrations(u.steps_owner, error)) {
        error = u.info.name + " stays loaded: " + error;
        core::emit(core::Severity::Error, "scripting", error);
        return false;
    }
    const bool idle = release_migration_steps(u.steps_owner);
    leave(u);
    if (idle) {
        u.library.close();
        remove_private_copy(u.copy);
    } else {
        keep_resident_library(std::move(u.library));  // an inspector call still runs in it
        u.copy.clear();
    }
    const bool collected = u.info.last_unload_collected;
    units_.erase(it);
    std::erase_if(infos_, [id](const UnitInfo& i) { return i.id == id; });
    if (!collected) {
        error = "the unit's collectible context was not collected";
        return false;
    }
    return true;
}

std::size_t ScriptHost::poll(std::string* error) {
    std::size_t n = 0;
    for (std::size_t i = 0; i < units_.size(); ++i) {
        Unit& u = *units_[i];
        if (u.info.kind == UnitKind::Static) continue;
        std::int64_t ns = 0;
        std::uint64_t size = 0;
        bool changed = stamp(u.info.path, ns, size) && (ns != u.info.stamp_ns || size != u.info.stamp_size);
        if (u.info.kind == UnitKind::Assembly) {
            // gameplay often lives in assemblies beside the entry stub: a rebuild of one of them reloads the game
            std::vector<std::string> loaded;
            if (u.entered && u.clr != 0) clr_dependencies(u.clr, loaded);
            for (const std::string& p : loaded)
                if (std::none_of(u.dependencies.begin(), u.dependencies.end(), [&](const Unit::Watched& w) { return w.path == p; })) {
                    Unit::Watched w{p};
                    if (stamp(p, w.ns, w.size)) u.dependencies.push_back(std::move(w));
                }
            for (const Unit::Watched& w : u.dependencies) {
                std::int64_t dns = 0;
                std::uint64_t dsize = 0;
                if (stamp(w.path, dns, dsize) && (dns != w.ns || dsize != w.size)) changed = true;
            }
        }
        if (!changed && !u.reload_waits) continue;
        if (u.info.kind == UnitKind::Assembly && debugger_attached()) {
            if (!std::exchange(u.reload_waits, true)) core::emit(core::Severity::Warning, "scripting", waits_for_debugger(u.info));
            continue;
        }
        std::string e;
        if (reload(u.info.id, e)) ++n;
        else if (error != nullptr && !e.empty()) *error = e;
    }
    return n;
}

void ScriptHost::begin_frame() { scripting::begin_frame(); }
void ScriptHost::end_frame(float dt) { scripting::end_frame(sim_, dt); }

}  // namespace jage::scripting
