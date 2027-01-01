// CLI commands and the test-scene probe of the asset database.
#include <algorithm>
#include <atomic>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <system_error>

#include "jage/assets/http.hpp"
#include "jage/assets/assets.hpp"
#include "jage/assets/cache_server.hpp"
#include "jage/assets/level_meshes.hpp"
#include "jage/core/command.hpp"
#include "jage/core/sha256.hpp"
#include "jage/core/probes.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/engine_pin.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/secret.hpp"
#include "jage/platform/termination.hpp"
#include "jage/platform/thread.hpp"

namespace jage::assets {
namespace {

// --project, or for scan, status and prune the folder after them, or the current one
std::string project_arg(std::span<const std::string_view> args) {
    for (std::size_t i = 0; i + 1 < args.size(); ++i) if (args[i] == "--project") return std::string(args[i + 1]);
    if (args.size() > 1 && (args[0] == "scan" || args[0] == "status" || args[0] == "prune") && !args[1].starts_with("--")) return std::string(args[1]);
    return platform::current_directory();
}

}  // namespace

constinit core::Registry<AssetsVerb> assets_verb_registry{"assets verbs", "assets", [](const AssetsVerb& v) noexcept { return v.name; }};

constinit core::Registry<ImportCheck> import_checks{"import checks", "assets", [](const ImportCheck& c) noexcept { return c.name; }};

int assets_command(std::span<const std::string_view> args) {
    if (args.empty()) { std::printf("usage: jage assets <scan [<dir>] [--verify]|status [<dir>]|prune [<dir>]|id <path>|legacy <id>|resource <key>|why <id>|importers> [--project <dir>]\n       jage assets derive <project> [--world <name>] [--platform <name>] [--shaders] [--threads <n>] [--max-seconds <n>] [--json]\n"); return 2; }
    const std::string_view sub = args[0];
    if (const AssetsVerb* verb = assets_verb_registry.find(sub); verb != nullptr) return verb->fn(args.subspan(1));
    if (sub == "importers") {
        for (const Importer& i : importers()) { std::printf("%-10s v%u %s:", i.name.c_str(), i.version, std::string(kind_name(i.kind)).c_str()); for (const std::string& e : i.extensions) std::printf(" %s", e.c_str()); if (i.extensions.empty()) std::printf(" every other extension"); std::printf("\n"); }
        return 0;
    }
    const std::string project = project_arg(args);
    if (!platform::exists(platform::join(project, "project.json"))) {
        std::printf("%s is not a JAGE project (no project.json)\n", project.c_str());
        return 1;
    }
    if (std::string error; (sub == "scan" || sub == "prune") && !platform::check_project_engine_pin(project, "assets " + std::string(sub), error)) {
        std::printf("%s\n", error.c_str());
        return 1;
    }
    Database db(project);
    if (!db.open()) { std::printf("cannot open the project at %s\n", std::string(db.root()).c_str()); return 1; }
    const bool started = jobs::started();
    if (!started) jobs::start();
    int code = 0;
    if (sub == "scan" || sub == "status") {
        // status reads: it lists nothing and writes neither the manifest nor the index
        if (sub == "status") db.set_listing(Listing::Refuse);
        // --verify reads and hashes every source: the one answer to a changed file under a restored stamp (manual 10)
        const bool verify = std::find(args.begin(), args.end(), std::string_view("--verify")) != args.end();
        if (verify && sub != "scan") { std::printf("--verify belongs to jage assets scan\n"); if (!started) jobs::stop(); return 2; }
        db.scan(verify ? ScanMode::Verify : ScanMode::Unsure);
        if (verify) std::printf("%llu sources hashed, %zu imported again\n", static_cast<unsigned long long>(db.sources_hashed()), db.imports_run());
        std::size_t imported = 0, failed = 0;
        for (const AssetRecord& r : db.records()) { if (r.imported) ++imported; if (!r.imported || std::any_of(db.issues().begin(), db.issues().end(), [&](const Issue& i) { return i.id == r.id; })) ++failed; }
        std::printf("%zu assets, %zu imported, %zu with issues, %zu manifest entries\n", db.records().size(), imported, failed, db.manifest().entries().size());
        if (sub == "scan") std::printf("%zu reimported for missing intermediates\n", db.imports_repaired());
        if (db.imports_restored() > 0) std::printf("%zu imports ran, %zu came from the cache server\n", db.imports_run(), db.imports_restored());
        if (db.subassets_restored() > 0) std::printf("restored the sub-asset lists of %zu manifest entries from the cache\n", db.subassets_restored());
        for (const Issue& i : db.issues()) std::printf("  issue %s: %s\n", i.path.c_str(), i.reason.c_str());
        if (sub == "scan") for (const AssetRecord& r : db.records()) {
            if (r.kind != Kind::Model || !r.imported) continue;
            const std::string levels = level_meshes_text(r);
            if (!levels.empty()) std::printf("  levels %s: %s (one plant each: jage edit vegetation.levels)\n", r.path.c_str(), levels.c_str());
        }
        std::vector<std::string> warnings;
        for (const ImportCheck& check : import_checks.all()) check.check(db, warnings);
        for (const std::string& warning : warnings) std::printf("  warning %s\n", warning.c_str());
        const std::size_t stale = db.stale_entries().size();
        if (stale > 0) std::printf("%zu stale manifest %s left (run jage assets prune)\n", stale, stale == 1 ? "entry" : "entries");
        // references saved against a sub-asset name a re-import changed: they bind through the alias until re-pointed
        for (const AliasedReference& a : aliased_references(db)) std::printf("  aliased reference %s: %s of %s is %s now\n", a.document.c_str(), a.old_name.c_str(), a.asset.c_str(), a.new_name.c_str());
        // references to an id a record gave up for its manifest entry's: they reach nothing until re-pointed
        for (const StaleReference& r : stale_references(db)) std::printf("  issue %s\n", stale_reference_text(r).c_str());
        if (sub == "status") {
            const auto tools = db.tools();
            for (const AssetRecord& r : db.records()) {
                const ToolFile tool = tool_file_of(*tools, r.path);
                const std::string note = tool ? " (" + tool.kind->name + ": opens with the module " + tool.package->name + (tool.package->held ? ")" : ", which is not in this engine)")
                                         : !r.imported ? " (placeholder)" : tracked_by_fallback(r.path) ? " (raw data: no importer for its extension)" : "";
                std::printf("  %s %-8s %s%s\n", r.id.str().c_str(), std::string(kind_name(r.kind)).c_str(), r.path.c_str(), note.c_str());
            }
            const std::vector<std::string> unlisted = db.unlisted_sources();
            for (const std::string& u : unlisted) std::printf("  unlisted %s\n", u.c_str());
            if (!unlisted.empty()) code = 1;
        } else {
            // what the scan could not read stays unlisted, and a build refuses it: the scan names it
            for (const std::string& u : db.unlisted_sources()) { std::printf("  unreadable %s: could not be read in this scan\n", u.c_str()); code = 1; }
            if (!db.save()) { std::printf("cannot save the manifest or index\n"); code = 1; }
            else if (code == 1) std::printf("the readable sources are listed and the manifest is saved; run the scan again, make the unreadable files readable or name them in assets/.ignore\n");
        }
    } else if (sub == "prune") {
        db.scan();
        const std::size_t n = db.prune();
        std::printf("pruned %zu entries\n", n);
        for (const std::string& u : db.unlisted_sources()) { std::printf("  unreadable %s: could not be read in this scan\n", u.c_str()); code = 1; }
        if (!db.save()) code = 1;
        else if (code == 1) std::printf("the readable sources are listed and the manifest is saved; run the scan again, make the unreadable files readable or name them in assets/.ignore\n");
    } else if (sub == "id" && args.size() > 1) {
        const auto r = db.find_path(args[1]);
        if (r == nullptr) { std::printf("not in the database (run jage assets scan)\n"); code = 1; }
        else std::printf("%s\n", r->id.str().c_str());
    } else if (sub == "legacy" && args.size() > 1) {
        const ManifestEntry* e = db.manifest().find_legacy(args[1]);
        if (e == nullptr) { std::printf("no entry carries the legacy id %s\n", std::string(args[1]).c_str()); code = 1; }
        else std::printf("%s %s\n", e->id.str().c_str(), e->path.c_str());
    } else if (sub == "resource" && args.size() > 1) {
        const std::vector<const ManifestEntry*> found = db.manifest().find_resources(args[1]);
        for (const ManifestEntry* e : found) std::printf("%s %s\n", e->id.str().c_str(), e->path.c_str());
        if (found.empty()) { std::printf("no asset below a Resources folder has the key %s\n", std::string(args[1]).c_str()); code = 1; }
    } else if (sub == "why" && args.size() > 1) {
        const AssetId id = AssetId::parse(args[1]);
        if (!id.valid()) { std::printf("invalid asset id %s (expected 16 hex digits)\n", std::string(args[1]).c_str()); code = 2; }
        else {
            const std::vector<AssetReference> refs = find_asset_references(db, id);
            for (const AssetReference& r : refs) std::printf("  %-8s %s: %s\n", r.kind.c_str(), r.file.c_str(), r.location.c_str());
            if (refs.empty()) { std::printf("no references found for %s\n", id.str().c_str()); code = 1; }
        }
    } else {
        std::printf("unknown assets subcommand\n");
        code = 2;
    }
    if (!started) jobs::stop();
    return code;
}

namespace {

// "512M", "50G", "2T" or plain bytes
bool parse_size(std::string_view text, std::uint64_t& out) { return parse_byte_size(text, out); }

// a whole number of milliseconds, at least 1
bool parse_milliseconds(std::string_view text, int& out) {
    int n = 0;
    const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), n);
    if (ec != std::errc() || end != text.data() + text.size() || n < 1) return false;
    out = n;
    return true;
}

int cmd_cache_server(std::span<const std::string_view> args) {
    CacheServerConfig config;
    const platform::WipeOnExit wipe_bundle(config.tls_pkcs12), wipe_password(config.tls_password);
    config.directory = platform::join(platform::engine_cache_directory(), "cache-server");
    std::uint16_t port = 7447;
    std::string bind = "127.0.0.1", token_file, tls_file, tls_password_env = "JAGE_CACHE_TLS_PASSWORD";
    bool once = false;
    auto value = [&](std::size_t& i) { return i + 1 < args.size() ? std::string(args[++i]) : std::string(); };
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string_view a = args[i];
        if (a == "--generate-token") { std::printf("%s\n", generate_cache_token().c_str()); return 0; }
        else if (a == "--dir") config.directory = value(i);
        else if (a == "--library") config.library = value(i);
        else if (a == "--port") port = static_cast<std::uint16_t>(std::atoi(value(i).c_str()));
        else if (a == "--bind") bind = value(i);
        else if (a == "--max-size") { if (!parse_size(value(i), config.max_bytes)) { std::printf("--max-size takes bytes or a number with K, M, G or T\n"); return 2; } }
        else if (a == "--head-timeout") { if (!parse_milliseconds(value(i), config.head_timeout_ms)) { std::printf("--head-timeout takes milliseconds, at least 1\n"); return 2; } }
        else if (a == "--idle-timeout") { if (!parse_milliseconds(value(i), config.idle_timeout_ms)) { std::printf("--idle-timeout takes milliseconds, at least 1\n"); return 2; } }
        else if (a == "--token-file") token_file = value(i);
        else if (a == "--tls-p12") tls_file = value(i);
        else if (a == "--tls-password-env") tls_password_env = value(i);
        else if (a == "--s3-endpoint") config.s3.endpoint = value(i);
        else if (a == "--s3-bucket") config.s3.bucket = value(i);
        else if (a == "--s3-region") config.s3.region = value(i);
        else if (a == "--s3-prefix") config.s3.prefix = value(i);
        else if (a == "--s3-pin") config.s3.tls_pin = normalize_fingerprint(value(i));
        else if (a == "--s3-virtual-hosted") config.s3.path_style = false;
        else if (a == "--open") config.open = true;
        else if (a == "--once") once = true;  // serve one request (tests)
        else { std::printf("unknown option %s\n", platform::shown_argument(a).c_str()); return 2; }
    }
    std::string error;
    if (!token_file.empty()) {
        if (!read_token_file(token_file, config.tokens, error)) { std::printf("%s\n", error.c_str()); return 1; }
    }
    if (!tls_file.empty()) {
        // the bundle holds the service's private key: one without a password is refused before it is read
        if (!platform::get_env(tls_password_env, config.tls_password) || config.tls_password.empty()) {
            std::printf("--tls-p12: the password variable (--tls-password-env, by default JAGE_CACHE_TLS_PASSWORD) is unset or empty: a bundle is read only with its password\n");
            return 2;
        }
        if (!platform::read_file(tls_file, config.tls_pkcs12)) { std::printf("cannot read the TLS bundle %s\n", tls_file.c_str()); return 1; }
    }
    if (config.s3.configured()) {
        (void)platform::get_env("JAGE_S3_ACCESS_KEY", config.s3.access_key);
        (void)platform::get_env("JAGE_S3_SECRET_KEY", config.s3.secret_key);
        (void)platform::get_env("JAGE_S3_SESSION_TOKEN", config.s3.session_token);
        if (config.s3.access_key.empty() || config.s3.secret_key.empty()) { std::printf("the S3 store needs JAGE_S3_ACCESS_KEY and JAGE_S3_SECRET_KEY in the environment\n"); return 1; }
    } else if (!config.s3.endpoint.empty() || !config.s3.bucket.empty()) {
        std::printf("the S3 store needs --s3-endpoint and --s3-bucket\n");
        return 2;
    }
    std::atomic<bool> stop{false};
    const platform::TerminationStop on_termination(stop);  // Ctrl+C ends serve, so the server's destructor deletes its TLS key
    CacheServer server;
    const bool started = server.start(config, bind, port, error);
    platform::wipe(config.tls_pkcs12);
    platform::wipe(config.tls_password);
    if (!started) { std::printf("%s\n", error.c_str()); return 1; }
    std::printf("cache server on %s:%u (%s%s) serving %s%s%s%s\n", bind.c_str(), server.port(), server.secure() ? "https" : "http", config.open ? (std::any_of(config.tokens.begin(), config.tokens.end(), [](const CacheToken& t) { return t.write; }) ? ", open for reading, writes with a token" : ", open for reading, read-only") : config.tokens.empty() ? ", open" : ", tokens", config.directory.c_str(), config.s3.configured() ? ", bucket " : "", config.s3.bucket.c_str(), config.library.empty() ? "" : ", library");
    std::fflush(stdout);
    server.serve(stop, once);
    return 0;
}

bool probe_database_round_trip() {
    platform::ScopedTempDir temp("assets-probe");
    const std::string& root = temp.path();
    if (!platform::create_directories(platform::join(root, "assets/docs"))) return false;
    if (!platform::write_text(platform::join(root, "assets/docs/level.json"), "{\"type\":\"scene\"}")) return false;
    bool ok = false;
    {
        Database db(root);
        if (db.open()) {
            db.scan();
            const auto r = db.find_path("docs/level.json");
            ok = r != nullptr && r->imported && r->kind == Kind::Document && db.save();
        }
    }
    if (ok) {
        Database db2(root);
        ok = db2.open();
        if (ok) { db2.scan(); const auto r = db2.find_path("docs/level.json"); ok = r != nullptr && r->imported && db2.take_events().empty() == false ? true : ok; }
    }
    return ok;
}

// A cache server on loopback with a token: an upload comes back byte for byte, a request without the token does not.
bool probe_cache_server_round_trip() {
    platform::ScopedTempDir temp("cache-probe");
    const std::string& root = temp.path();
    constexpr int kProbeBudgetMs = 60000;  // the longest stall measured on the shared runner is about 11 s
    CacheServerConfig config;
    config.directory = platform::join(root, "cache");
    config.tokens = {{"probe-token-0123456789", true}};
    config.workers = 4;
    config.head_timeout_ms = kProbeBudgetMs;
    config.idle_timeout_ms = kProbeBudgetMs;
    CacheServer server;
    std::string error;
    if (!server.start(config, "127.0.0.1", 0, error)) return false;
    struct Run { CacheServer* server; const std::atomic<bool>* stop; };
    std::atomic<bool> stop{false};
    Run run{&server, &stop};
    platform::ThreadHandle thread;
    if (!platform::start_thread_with_stack(platform::ThreadKind::Work, platform::kJobWorkerStackBytes, [](void* arg) { auto* r = static_cast<Run*>(arg); r->server->serve(*r->stop); }, &run, thread)) return false;
    const std::string url = "http://127.0.0.1:" + std::to_string(server.port()) + "/d/" + core::sha256(std::string_view("probe")).hex();
    const std::vector<std::uint8_t> payload = {1, 2, 3, 4};
    http::Options with_token;
    with_token.bearer = "probe-token-0123456789";
    with_token.timeout_ms = kProbeBudgetMs;
    http::Response put, get, denied;
    const bool ok = http::request("PUT", url, payload, put, with_token) && put.status == 201 && http::request("GET", url, {}, get, with_token) && get.status == 200 && get.body == payload && http::request("GET", url, {}, denied, kProbeBudgetMs) && denied.status == 401;
    stop.store(true);
    platform::join_thread(thread);
    return ok;
}

}  // namespace
}  // namespace jage::assets

JAGE_COMMAND("assets", "assets", "a project's asset database: scan and prune list new sources and save the manifest (scan --verify hashes every source), status reads and names unlisted sources, id, legacy id, Resources key, reference trace and importers; derive fills the derivation cache with everything the project or one world needs on a platform, so that opening it derives nothing (--shaders: the shader programs alone, with nothing written below the project)", "<scan [<dir>] [--verify]|status [<dir>]|prune [<dir>]|id <path>|legacy <id>|resource <key>|why <id>|importers> [--project <dir>] | derive <project> [--world <name>] [--platform <name>] [--shaders] [--threads <n>] [--max-seconds <n>] [--json] [--progress]", &jage::assets::assets_command, None,
             {.values = "world platform threads max-seconds", .paths = "project", .flags = "verify shaders json progress"});
JAGE_COMMAND("cache-server", "assets", "serve a content-addressed derivation cache with tokens, https, a size-bounded store and an S3 bucket behind it, and in library mode the shared asset library", "[--dir <dir>] [--max-size 50G] [--token-file <file>] [--tls-p12 <file> [--tls-password-env <name>]] [--s3-endpoint <url> --s3-bucket <name> "
             "[--s3-region <r>] [--s3-prefix <p>] [--s3-pin <sha256>] [--s3-virtual-hosted]] [--library <dir>] [--port 7447] [--bind 127.0.0.1] [--head-timeout <ms>] [--idle-timeout <ms>] [--open] [--once] "
             "[--generate-token]", &jage::assets::cmd_cache_server, None,
             {.values = "max-size tls-password-env s3-endpoint s3-bucket s3-region s3-prefix s3-pin port bind head-timeout idle-timeout",
              .paths = "dir token-file tls-p12 library",
              .flags = "s3-virtual-hosted open once generate-token"});
JAGE_TEST_SCENE_PROBE("database-round-trip", "assets", &jage::assets::probe_database_round_trip);
JAGE_TEST_SCENE_PROBE("cache-server-round-trip", "assets", &jage::assets::probe_cache_server_round_trip);
