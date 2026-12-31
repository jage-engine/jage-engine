// jage kv, save, journal and content, and the persistence probes (manual 33).
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "jage/build/build.hpp"
#include "jage/build/player_key.hpp"
#include "jage/core/command.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/probes.hpp"
#include "jage/persist/client_content.hpp"
#include "jage/persist/journal.hpp"
#include "jage/persist/kv.hpp"
#include "jage/persist/records.hpp"
#include "jage/persist/saves.hpp"
#include "jage/persist/updater.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/secret.hpp"
#include "jage/platform/time.hpp"
#include "jage/schema/schema.hpp"
#include "jage/scripting/host.hpp"
#include "jage/sim/sim.hpp"

namespace jage::persist {
namespace {

using core::json::Object;
using core::json::Value;

struct Args {
    std::vector<std::string_view> positional;
    std::vector<std::pair<std::string_view, std::string_view>> options;
    std::vector<std::string_view> flags;
    std::string error;
    Args(std::span<const std::string_view> a, std::initializer_list<std::string_view> flag_names) {
        for (std::size_t i = 0; i < a.size(); ++i) {
            if (a[i] == "--") { positional.insert(positional.end(), a.begin() + static_cast<std::ptrdiff_t>(i) + 1, a.end()); return; }  // a bare -- ends the options
            if (!a[i].starts_with("--")) { positional.push_back(a[i]); continue; }
            if (std::find(flag_names.begin(), flag_names.end(), a[i]) != flag_names.end()) { flags.push_back(a[i]); continue; }
            if (i + 1 >= a.size() || a[i + 1] == "--") { error = platform::shown_argument(a[i]) + " needs a value"; return; }
            options.emplace_back(a[i], a[i + 1]);
            ++i;
        }
    }
    [[nodiscard]] std::string_view value(std::string_view name, std::string_view fallback = {}) const {
        for (const auto& [k, v] : options) if (k == name) return v;
        return fallback;
    }
    [[nodiscard]] std::vector<std::string_view> values(std::string_view name) const {
        std::vector<std::string_view> out;
        for (const auto& [k, v] : options) if (k == name) out.push_back(v);
        return out;
    }
    [[nodiscard]] bool flag(std::string_view name) const { return std::find(flags.begin(), flags.end(), name) != flags.end(); }
    [[nodiscard]] std::string_view at(std::size_t i) const { return i < positional.size() ? positional[i] : std::string_view(); }
};

int fail(std::string_view message, int code = 2) {
    std::fprintf(stderr, "%.*s\n", static_cast<int>(message.size()), message.data());
    return code;
}

void print_json(const Value& v) { std::printf("%s\n", core::json::write(v).c_str()); }

// --- kv ---------------------------------------------------------------------------------------------------------------------

int cmd_kv(std::span<const std::string_view> argv) {
    const Args a(argv, {"--read-only"});
    if (!a.error.empty()) return fail("kv: " + a.error);
    const std::string_view op = a.at(0), dir = a.at(1);
    if (op.empty() || dir.empty()) return fail("usage: jage kv stats|verify|check|list|get|put|erase|compact <store> [key] [value] [--read-only] [--format 1|2]");
    // beside a running server that holds the store: its files read without the lock, the durable state
    if (a.flag("--read-only")) {
        if (op != "list" && op != "get") return fail("kv: --read-only reads with list or get");
        std::vector<std::pair<std::string, std::string>> entries;
        std::uint64_t sequence = 0;
        std::string error;
        // a fold that rotates the log during the read fails it: read again
        bool read = false;
        for (int attempt = 0; attempt < 3 && !read; ++attempt) read = read_store(dir, a.at(2), entries, sequence, error);
        if (!read) return fail("kv " + std::string(op) + ": " + error, 1);
        if (op == "list") {
            for (const auto& [k, v] : entries) std::printf("%s\n", k.c_str());
            return 0;
        }
        const auto it = std::find_if(entries.begin(), entries.end(), [&](const auto& e) { return e.first == a.at(2); });
        if (it == entries.end()) return fail("kv get: no key " + std::string(a.at(2)) + " in the store's files", 1);
        const std::string shown = readable_text(it->second);
        std::fwrite(shown.data(), 1, shown.size(), stdout);
        std::printf("\n");
        return 0;
    }
    if (op == "verify" || op == "check") {
        KvStats s;
        std::vector<std::string> findings;
        std::string error;
        if (!verify_store(dir, s, findings, error)) return fail("kv " + std::string(op) + ": " + error, 1);
        std::printf("store %.*s: %llu keys, %llu value bytes, sequence %llu, log %llu bytes, snapshot %llu bytes, %llu segments\n", static_cast<int>(dir.size()), dir.data(), static_cast<unsigned long long>(s.keys),
                    static_cast<unsigned long long>(s.value_bytes), static_cast<unsigned long long>(s.sequence), static_cast<unsigned long long>(s.log_bytes), static_cast<unsigned long long>(s.snapshot_bytes),
                    static_cast<unsigned long long>(s.segments));
        for (const std::string& f : findings) std::printf("%s\n", f.c_str());
        return 0;
    }
    int format = 0;
    if (!a.values("--format").empty()) {
        if (op != "compact") return fail("kv: --format applies to compact only");
        const std::string_view fv = a.value("--format");
        if (fv == "1") format = 1;
        else if (fv == "2") format = 2;
        else return fail("kv compact: --format takes 1 or 2");
    }
    KvStore store;
    std::string error;
    if (!store.open(dir, error)) return fail("kv: " + error, 1);
    if (op == "stats") {
        const KvStats s = store.stats();
        print_json(Value(Object{{"keys", Value(s.keys)}, {"value_bytes", Value(s.value_bytes)}, {"sequence", Value(s.sequence)}, {"log_bytes", Value(s.log_bytes)},
                                {"snapshot_bytes", Value(s.snapshot_bytes)}, {"segments", Value(s.segments)}, {"last_fold_written_bytes", Value(s.last_fold_written_bytes)},
                                {"last_fold_rotate_ns", Value(s.last_fold_rotate_ns)}, {"last_fold_plan_ns", Value(s.last_fold_plan_ns)},
                                {"recovered_tail_bytes", Value(s.recovered_tail_bytes)}}));
        return 0;
    }
    if (op == "list") {
        for (const std::string& k : store.keys(a.at(2))) std::printf("%s\n", k.c_str());
        return 0;
    }
    if (op == "get") {
        std::string v;
        if (!store.get(a.at(2), v)) return fail("kv get: no key " + std::string(a.at(2)), 1);
        const std::string shown = readable_text(v);
        std::fwrite(shown.data(), 1, shown.size(), stdout);
        std::printf("\n");
        return 0;
    }
    if (op == "put") return store.put(a.at(2), a.at(3), error) ? 0 : fail("kv put: " + error, 1);
    if (op == "erase") return store.erase(a.at(2), error) ? 0 : fail("kv erase: " + error, 1);
    if (op == "compact") return store.compact_format(format, error) ? 0 : fail("kv compact: " + error, 1);
    return fail("kv: unknown operation " + std::string(op));
}

// --- save -------------------------------------------------------------------------------------------------------------------

// Checks one save (a slot or a record) against this build; the reason when it does not load.
bool check_save(std::string_view text, std::string& why, std::uint32_t& migrated, std::vector<MigrationStep>& steps) {
    Value v;
    core::json::ParseError pe;
    if (!core::json::parse(text, v, pe)) { why = "no JSON: " + pe.message; return false; }
    const Value* f = v.find("format");
    std::vector<EntityRecord> records;
    if (f != nullptr && f->as_string() == "jage-slot") {
        SavePayload p;
        SlotInfo info;
        if (!SaveSystem::decode(text, p, info, why)) return false;
        records = std::move(p.entities);
    } else {
        EntityRecord r;
        if (!parse_record(v, r, why)) return false;
        records.push_back(std::move(r));
    }
    for (EntityRecord& r : records) {
        MigrationReport report;
        if (!migrate_record(r, report)) { why = report.issues.empty() ? "does not migrate" : report.issues.front(); return false; }
        migrated += report.migrated;
        steps.insert(steps.end(), report.steps.begin(), report.steps.end());
    }
    return true;
}

int cmd_save(std::span<const std::string_view> argv) {
    const Args a(argv, {"--write"});
    if (!a.error.empty()) return fail("save: " + a.error);
    const std::string_view op = a.at(0), path = a.at(1), assembly = a.value("--assembly");
    if (op.empty() || path.empty()) return fail("usage: jage save check <folder of saves | store> [--assembly <dll>] | jage save show <store> <key> | jage save migrate <store> [--assembly <dll>] [--write]");
    ecs::World script_world;
    sim::Simulation script_sim(script_world, 60);
    std::unique_ptr<scripting::ScriptHost> script_host;
    if (!assembly.empty()) {
        if (op != "check" && op != "migrate") return fail("save " + std::string(op) + ": --assembly applies to check and migrate only");
        if (!scripting::clr_available()) return fail("save: --assembly requires CoreCLR, which this build does not include", 1);
        schema::set_owner_thread();
        script_host = std::make_unique<scripting::ScriptHost>(script_world, script_sim);
        std::string load_error;
        if (!script_host->load_assembly(assembly, load_error)) return fail("save: " + load_error, 1);
    }
    if (op == "check") {
        std::uint64_t checked = 0, refused = 0;
        std::uint32_t migrated = 0;
        auto one = [&](const std::string& name, std::string_view text) {
            std::string why;
            std::vector<MigrationStep> steps;
            ++checked;
            if (!check_save(text, why, migrated, steps)) { ++refused; std::printf("REFUSED %s: %s\n", name.c_str(), why.c_str()); }
            else for (const MigrationStep& s : steps)
                std::printf("MIGRATED %s: %s %u->%u\n", name.c_str(), s.type.c_str(), s.from, s.to);
        };
        if (platform::exists(platform::join(path, "log.kv")) || platform::exists(platform::join(path, "data.kv"))) {
            KvStore store;
            std::string error;
            if (!store.open(path, error)) return fail("save check: " + error, 1);
            store.scan("", [&](const std::string& k, const std::string& v) {
                if (k.starts_with("character/") || k.starts_with("world/") || (k.starts_with("save/") && !k.ends_with("/previous"))) one(k, v);
            });
        } else {
            std::vector<platform::FileInfo> files;
            if (!platform::list_directory(path, files)) return fail("save check: " + std::string(path) + " is no folder or store", 1);
            for (const platform::FileInfo& f : files) {
                if (f.directory || platform::extension(f.name) != ".json") continue;
                std::string text;
                if (!platform::read_text(platform::join(path, f.name), text)) { ++refused; continue; }
                one(f.name, text);
            }
        }
        std::printf("%llu saves checked, %llu refused, %u components migrated\n", static_cast<unsigned long long>(checked), static_cast<unsigned long long>(refused), migrated);
        return refused == 0 ? 0 : 1;
    }
    KvStore store;
    std::string error;
    if (!store.open(path, error)) return fail("save: " + error, 1);
    if (op == "show") {
        std::string text;
        if (!store.get(a.at(2), text)) return fail("save show: no key " + std::string(a.at(2)), 1);
        std::printf("%s\n", readable_text(text).c_str());
        return 0;
    }
    if (op == "migrate") {
        KvBatch batch;
        std::uint64_t migrated = 0, refused = 0;
        const auto each = [&](const std::string& k, const std::string& text) {
            EntityRecord r;
            MigrationReport report;
            std::string why;
            if (!parse_record_text(text, r, why) || !migrate_record(r, report)) { ++refused; std::printf("REFUSED %s: %s\n", k.c_str(), why.empty() ? report.issues.front().c_str() : why.c_str()); return; }
            if (report.migrated == 0 && report.retired == 0) return;
            ++migrated;
            for (const MigrationStep& s : report.steps)
                std::printf("MIGRATED %s: %s %u->%u\n", k.c_str(), s.type.c_str(), s.from, s.to);
            batch.put(k, record_text(r));
        };
        store.scan("character/", each);
        store.scan("world/", each);
        if (a.flag("--write") && !store.commit(batch, error)) return fail("save migrate: " + error, 1);
        std::printf("%llu records migrated%s, %llu refused\n", static_cast<unsigned long long>(migrated), a.flag("--write") ? " and written" : " (dry run: --write stores them)", static_cast<unsigned long long>(refused));
        return refused == 0 ? 0 : 1;
    }
    return fail("save: unknown operation " + std::string(op));
}

// --- journal ----------------------------------------------------------------------------------------------------------------

int cmd_journal(std::span<const std::string_view> argv) {
    const Args a(argv, {});
    if (!a.error.empty()) return fail("journal: " + a.error);
    const std::string_view op = a.at(0), dir = a.at(1);
    if (op.empty() || dir.empty()) return fail("usage: jage journal chunks|show|append <store> [chunk] [edit.json]");
    KvStore store;
    std::string error;
    if (!store.open(dir, error)) return fail("journal: " + error, 1);
    Journal j(store);
    if (op == "chunks") {
        for (const std::string& c : j.chunks()) std::printf("%s %llu edits, %llu bytes\n", c.c_str(), static_cast<unsigned long long>(j.sequence(c)), static_cast<unsigned long long>(j.bytes(c)));
        return 0;
    }
    if (op == "show") {
        for (const Edit& e : j.edits(a.at(2))) print_json(edit_json(e));
        return 0;
    }
    if (op == "append") {
        std::string text;
        Value v;
        core::json::ParseError pe;
        if (!platform::read_text(a.at(2), text) || !core::json::parse(text, v, pe)) return fail("journal append: " + std::string(a.at(2)) + " is no JSON edit", 1);
        Edit e;
        if (!parse_edit(v, e, error)) return fail("journal append: " + error, 1);
        stamp_edit(e);
        if (!j.append(e, error)) return fail("journal append: " + error, 1);
        print_json(edit_json(e));
        return 0;
    }
    return fail("journal: unknown operation " + std::string(op));
}

// --- content ----------------------------------------------------------------------------------------------------------------

int cmd_content(std::span<const std::string_view> argv) {
    const Args a(argv, {"--fetch"});
    if (!a.error.empty()) return fail("content: " + a.error);
    const std::string_view op = a.at(0);
    std::string error;
    if (op == "plan") {
        UpdaterOptions o;
        o.base = std::string(a.value("--base"));
        o.content_root = o.base;
        o.trusted_key = std::string(a.value("--trusted-key"));
        if (o.trusted_key.empty()) o.trusted_key = build::trusted_manifest_key(o.base);
        o.cache = std::string(a.value("--cache", platform::join(platform::engine_cache_directory(), "plan-cache")));
        if (a.flag("--fetch") && a.value("--cache").empty()) return fail("content plan: --fetch measures a fetch into the cache --cache <dir> names (an empty folder for a cold fetch)");
        o.platform = std::string(a.value("--platform", build::host_platform()));
        o.mount = false;
        Updater u(o);
        UpdatePlan plan;
        const std::int64_t t0 = platform::monotonic_ns();
        if (!u.check(a.value("--origin"), plan, error)) return fail("content plan: " + error, 1);
        const double check_ms = static_cast<double>(platform::monotonic_ns() - t0) / 1e6;
        std::printf("from %s to %s: %zu changed, %zu added, %zu removed, %zu packages to fetch (%llu bytes)%s; manifest %zu bytes, checked in %.1f ms\n", plan.from_build.substr(0, 12).c_str(),
                    plan.to_build.substr(0, 12).c_str(), plan.changed.size(), plan.added.size(), plan.removed.size(), plan.fetch.size(), static_cast<unsigned long long>(plan.fetch_bytes),
                    plan.up_to_date ? ", up to date" : "", plan.manifest_text.size(), check_ms);
        if (!a.flag("--fetch")) return 0;
        // the fetch into the hash cache, every package checked by its hash: what a server or a client pays for this patch
        const std::size_t packages = plan.fetch.size();
        const std::uint64_t bytes = plan.fetch_bytes;
        const std::int64_t t1 = platform::monotonic_ns();
        if (!u.download(plan, error)) return fail("content plan: " + error, 1);
        const double fetch_ms = static_cast<double>(platform::monotonic_ns() - t1) / 1e6;
        std::printf("fetched %zu packages, %llu bytes in %.1f ms (%.1f MB/s); peak resident %llu bytes\n", packages, static_cast<unsigned long long>(bytes), fetch_ms,
                    fetch_ms > 0 ? static_cast<double>(bytes) / 1e3 / fetch_ms : 0.0, static_cast<unsigned long long>(platform::peak_resident_bytes()));
        return 0;
    }
    if (op == "release") {
        // the release a build runs with its kept patch: what a client starts with
        ClientContentOptions o;
        o.base = std::string(a.value("--base"));
        o.trusted_key = std::string(a.value("--trusted-key"));
        if (o.trusted_key.empty()) o.trusted_key = build::trusted_manifest_key(o.base);
        o.cache = std::string(a.value("--cache"));
        if (o.cache.empty()) return fail("content release: --cache <dir> names the content cache whose kept patch the build runs (a client's <user cache>/JAGE/content/<project>-<world>)");
        o.world = std::string(a.value("--world", "world"));
        o.content_root = platform::join(platform::temp_directory(), "jage-release-root");
        if (o.base.empty()) return fail("content release: --base <build> is required", 1);
        const build::ContentMounter mount = build::content_mounter();
        if (mount == nullptr) return fail("content release: this jage cannot open builds (the build library is not linked; run it with an editor or game binary)", 1);
        const std::shared_ptr<void> content = mount(o.base, o.trusted_key, o.content_root, error);
        if (content == nullptr) return fail("content release: " + error, 1);
        ClientContent c(o);
        if (!c.open(error)) return fail("content release: " + error, 1);
        std::printf("%s\n", core::json::write(c.status()).c_str());
        return 0;
    }
    return fail("usage: jage content plan --base <dir> --origin <o>, or release --base <build> --cache <dir> [--world <name>]");
}

bool probe_kv() {
    platform::ScopedTempDir dir_temp("probe-kv");
    const std::string& dir = dir_temp.path();
    std::string error;
    {
        KvStore s;
        if (!s.open(dir, error) || !s.put("a", "1", error) || !s.put("b", "2", error)) return false;
    }
    std::vector<std::uint8_t> log;
    if (!platform::read_file(platform::join(dir, "log.kv"), log)) return false;
    log.resize(log.size() - 3);  // the last commit torn by a crash
    if (!platform::write_file(platform::join(dir, "log.kv"), log)) return false;
    KvStore s;
    std::string v;
    const bool ok = s.open(dir, error) && s.get("a", v) && v == "1" && !s.contains("b") && s.stats().recovered_tail_bytes != 0;
    s.close();
    return ok;
}

bool probe_records() {
    EntityRecord r;
    std::string error;
    if (!parse_record_text(R"({"format":"jage-save","version":1,"key":"character/1","prefab":"harbour.ship","stable":"0","saved":0,"build":"","components":[{"type":"HarbourCargo","v":1,"value":{"tons":7,"gold":40}}]})", r, error)) return false;
    MigrationReport report;
    if (!migrate_record(r, report) || report.migrated != 1) return false;
    const Value* goods = r.components[0].value.find("goods");
    return goods != nullptr && goods->as_array()[0].as_int() == 7 && r.components[0].version == 2;
}

}  // namespace
}  // namespace jage::persist

JAGE_COMMAND("kv", "persist", "the durable key-value store: stats, verify, check, list, get, put, erase, compact [--format 1|2]; list and get with --read-only read a running server's store from its files without the lock",
             "stats|verify|check|list|get|put|erase|compact <store> [key] [value] [--read-only] [--format 1|2]", &jage::persist::cmd_kv, None,
             {.values = "format", .flags = "read-only"});
JAGE_COMMAND("save", "persist", "saves against this build: check a folder of shipped saves or a store (character/ and world/; --assembly loads a game assembly's C# types and migrations), show a record, migrate a store's records",
             "check <folder|store> [--assembly <dll>] | show <store> <key> | migrate <store> [--assembly <dll>] [--write]", &jage::persist::cmd_save, Runs,
             {.paths = "assembly", .flags = "write"});
JAGE_COMMAND("journal", "persist", "the override journal per chunk in a store: chunks, show, append", "chunks|show|append <store> [chunk] [edit.json]", &jage::persist::cmd_journal, None);
JAGE_COMMAND("content", "persist", "a content patch's plan against a build's content (plan; --fetch also downloads it and measures the fetch), and the release a build runs with its kept patch: build, sequence, world version, each chunk's release (release)",
             "plan --base <dir> --origin <o> [--trusted-key <hex>] [--cache <dir>] [--platform <name>] [--fetch] | release --base <build> --cache <dir> [--world <name>] [--trusted-key <hex>]", &jage::persist::cmd_content, None,
             {.values = "trusted-key platform world", .paths = "base origin cache", .flags = "fetch"});
JAGE_TEST_SCENE_PROBE("persist/kv", "persist", &jage::persist::probe_kv);
JAGE_TEST_SCENE_PROBE("persist/records", "persist", &jage::persist::probe_records);
