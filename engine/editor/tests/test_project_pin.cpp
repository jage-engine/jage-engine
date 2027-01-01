// Engine pin in project.json, project status/update, engine exec and editor mismatch dialog (manual 28).
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <map>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "jage/build/build.hpp"
#include "jage/build/export_install.hpp"
#include "jage/build/export_lookup.hpp"
#include "jage/build/export_package.hpp"
#include "jage/build/patch.hpp"
#include "jage/core/engine_pin.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/json.hpp"
#include "jage/core/project_json.hpp"
#include "jage/core/sha256.hpp"
#include "jage/core/version.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/file_transaction.hpp"
#include "jage/editor/project_update.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/templates.hpp"
#include "jage/physics/physics.hpp"
#include "jage/physics/project_materials.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/dialog.hpp"
#include "jage/platform/engine_pin.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/project.hpp"
#include "jage/schema/schema.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"

namespace {
namespace ed = jage::editor;
namespace p = jage::platform;
namespace j = jage::core::json;

struct PinTestComponent {
    std::int32_t value = 0;
};

struct PinFailComponent {
    std::int32_t value = 0;
};

bool migrate_pin_test_1_to_2(j::Value& obj, void*) {
    if (const j::Value* old = obj.find("legacy"); old != nullptr && old->is_number()) {
        obj.set("value", j::Value(old->as_int() * 2));
        obj.erase("legacy");
        return true;
    }
    return true;
}

bool migrate_pin_fail_1_to_2(j::Value&, void*) {
    return false;
}

// An update writes the pin of the build that runs it, so a build without one refuses every update.
bool has_engine_pin() {
    const bool present = jage::core::current_engine_pin().present;
    if (!present) std::printf("    skipped: this build has no engine pin\n");
    return present;
}

void ensure_test_components_registered() {
    static const bool registered = [] {
        static const PinTestComponent kDefaultOk{};
        if (jage::schema::find_type("PinTestComponent") == nullptr) {
            jage::schema::Field f;
            f.name = "value";
            f.kind = jage::schema::Kind::I32;
            f.offset = offsetof(PinTestComponent, value);
            f.size = sizeof(std::int32_t);
            f.count = 1;
            jage::schema::Type t;
            t.name = "PinTestComponent";
            t.hash = jage::core::fnv1a64(t.name);
            t.size = sizeof(PinTestComponent);
            t.align = alignof(PinTestComponent);
            t.version = 2;
            t.fields.push_back(std::move(f));
            t.defaults = &kDefaultOk;
            t.trivial = true;
            t.is_component = true;
            (void)jage::schema::register_type(std::move(t));
            (void)jage::schema::register_migration_step("PinTestComponent", 1, &migrate_pin_test_1_to_2, nullptr, 1);
        }

        static const PinFailComponent kDefaultFail{};
        if (jage::schema::find_type("PinFailComponent") == nullptr) {
            jage::schema::Field f;
            f.name = "value";
            f.kind = jage::schema::Kind::I32;
            f.offset = offsetof(PinFailComponent, value);
            f.size = sizeof(std::int32_t);
            f.count = 1;
            jage::schema::Type t;
            t.name = "PinFailComponent";
            t.hash = jage::core::fnv1a64(t.name);
            t.size = sizeof(PinFailComponent);
            t.align = alignof(PinFailComponent);
            t.version = 2;
            t.fields.push_back(std::move(f));
            t.defaults = &kDefaultFail;
            t.trivial = true;
            t.is_component = true;
            (void)jage::schema::register_type(std::move(t));
            (void)jage::schema::register_migration_step("PinFailComponent", 1, &migrate_pin_fail_1_to_2, nullptr, 1);
        }
        return true;
    }();
    (void)registered;
}

bool has(std::string_view text, std::string_view part) {
    return text.find(part) != std::string_view::npos;
}

std::string read_str(const std::string& path) {
    std::string out;
    JAGE_CHECK(p::read_text(path, out));
    return out;
}

void write_engine_pin_into(const std::string& project, const j::Value& engine_val) {
    const std::string pj_path = p::join(project, "project.json");
    std::string text = read_str(pj_path);
    j::Value doc;
    j::ParseError perr;
    JAGE_CHECK(j::parse(text, doc, perr));
    jage::core::set_project_engine(doc, engine_val);
    JAGE_CHECK(p::write_text(pj_path, j::write(doc) + "\n"));
}

std::map<std::string, std::string> snapshot_tree(const std::string& dir, const std::string& rel = {}) {
    std::map<std::string, std::string> out;
    std::vector<p::FileInfo> entries;
    if (!p::list_directory(dir, entries)) return out;
    for (const p::FileInfo& e : entries) {
        if (e.name == "cache") continue;
        const std::string r = rel.empty() ? e.name : rel + "/" + e.name;
        const std::string full = p::join(dir, e.name);
        if (e.directory) {
            for (auto& kv : snapshot_tree(full, r)) out.emplace(std::move(kv));
        } else {
            std::string text;
            JAGE_CHECK(p::read_text(full, text));
            out.emplace(r, std::move(text));
        }
    }
    return out;
}

p::ProcessResult run_cli(std::initializer_list<std::string_view> args, const std::vector<std::pair<std::string, std::string>>& env = {}) {
    std::vector<std::string_view> a(args.begin(), args.end());
    p::ProcessResult r;
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, JAGE_CLI_BINARY, a, r, {}, env));
    return r;
}

void make_fake_installed_engine(const std::string& home, std::string_view commit, std::uint64_t revision,
                                const std::map<std::string, std::int64_t>& derivations, bool write_exec_script) {
    const std::string eng_dir = p::join(p::join(home, std::string(commit)), "engine");
    const std::string share = p::join(eng_dir, "share/jage");
    const std::string bin = p::join(eng_dir, "bin");
    JAGE_CHECK(p::create_directories(share) && p::create_directories(bin));
    j::Object deriv_obj;
    for (const auto& [k, v] : derivations) deriv_obj.emplace_back(k, j::Value(v));
    j::Object id{
        {"format", j::Value("jage-engine")},
        {"version", j::Value(std::string(jage::core::version_name()))},
        {"commit", j::Value(std::string(commit))},
        {"revision", j::Value(revision)},
        {"platform", j::Value("macos")},
        {"system", j::Value("macos-arm64")},
        {"derivations", j::Value(std::move(deriv_obj))},
    };
    JAGE_CHECK(p::write_text(p::join(share, "engine.json"), j::write(j::Value(std::move(id))) + "\n"));
    JAGE_CHECK(p::write_text(p::join(eng_dir, "jage-export.json"), "{}\n") && p::write_text(p::join(eng_dir, "jage-export.sig"), "\n"));
    if (write_exec_script) {
#if !defined(_WIN32)
        const std::string prog = p::installed_engine_program(eng_dir);
        JAGE_CHECK(p::write_text(prog, "#!/bin/sh\nset -eu\nif [ \"${1:-}\" = talk ]; then read line; echo \"answer:$line\"; read rest || true; exit 7; fi\nif [ \"${1:-}\" = replaced ]; then exit 9; fi\necho \"exec-from-" + std::string(commit) + ":$*\"\nexit 0\n"));
        JAGE_CHECK(p::set_executable(prog));
#endif
    }
}

}  // namespace

// Every row of the state table and strict validation of project.json's "engine" member.
JAGE_TEST(project_pin, state_table_and_validation) {
    using jage::core::EnginePin;
    using jage::core::EnginePinCheck;
    using jage::core::EnginePinState;
    using jage::core::evaluate_engine_pin;
    using jage::core::parse_engine_pin;

    // 1. Unpinned
    {
        EnginePin pin;
        const EnginePinCheck c = evaluate_engine_pin(pin, "0.1.0-dev", "aaaa11112222", 2000, "", "", "play");
        JAGE_CHECK(c.state == EnginePinState::Unpinned && c.allowed());
    }
    // 2. Match
    {
        EnginePin pin{"0.1.0-dev", "aaaa11112222", 2000, "", "", true};
        const EnginePinCheck c = evaluate_engine_pin(pin, "0.1.0-dev", "aaaa11112222", 2000, "", "", "play");
        JAGE_CHECK(c.state == EnginePinState::Match && c.allowed());
    }
    // 3. Compatible range holds running version and revision not higher
    {
        EnginePin pin{"0.1.0-dev", "bbbb11112222", 1900, "0.1.0-dev", "0.2.0", true};
        const EnginePinCheck c = evaluate_engine_pin(pin, "0.1.0-dev", "aaaa11112222", 2000, "", "", "play");
        JAGE_CHECK(c.state == EnginePinState::Compatible && c.allowed());
    }
    // 3b. Compatible range does NOT allow a higher revision
    {
        EnginePin pin{"0.1.0-dev", "bbbb11112222", 2500, "0.1.0-dev", "0.2.0", true};
        const EnginePinCheck c = evaluate_engine_pin(pin, "0.1.0-dev", "aaaa11112222", 2000, "", "", "play");
        JAGE_CHECK(c.state == EnginePinState::NewerNotInstalled && !c.allowed() && has(c.message, "this engine is older") && !has(c.message, "jage project update") &&
                   has(c.message, "jage engine install --commit bbbb11112222"));
    }
    // 4. Pinned to another engine installed in home
    {
        EnginePin pin{"0.1.0-dev", "7a8b9c0d1e2f", 1800, "", "", true};
        const EnginePinCheck c = evaluate_engine_pin(pin, "0.1.0-dev", "aaaa11112222", 2000, "/tmp/home/7a8b9c0d1e2f/engine", "7a8b9c0d1e2f", "build");
        JAGE_CHECK(c.state == EnginePinState::MismatchInstalled && !c.allowed() &&
                   has(c.message, "needs JAGE 0.1.0-dev+7a8b9c0d1e2f, this is 0.1.0-dev+aaaa11112222") &&
                   has(c.message, "jage engine exec 7a8b9c0d1e2f build") && has(c.message, "jage project update"));
    }
    // 5. Pinned to newer revision not installed
    {
        EnginePin pin{"0.1.0-dev", "9999aaaabbbb", 2500, "", "", true};
        const EnginePinCheck c = evaluate_engine_pin(pin, "0.1.0-dev", "aaaa11112222", 2000, "", "", "play");
        JAGE_CHECK(c.state == EnginePinState::NewerNotInstalled && !c.allowed() && has(c.message, "this engine is older") && !has(c.message, "jage project update") &&
                   has(c.message, "jage engine install --commit 9999aaaabbbb"));
    }
    // 6. Pinned to older revision not installed
    {
        EnginePin pin{"0.1.0-dev", "111122223333", 1500, "", "", true};
        const EnginePinCheck c = evaluate_engine_pin(pin, "0.1.0-dev", "aaaa11112222", 2000, "", "", "play");
        JAGE_CHECK(c.state == EnginePinState::Older && !c.allowed() && has(c.message, "jage engine install --commit 111122223333") && has(c.message, "jage project update moves the project"));
    }
    // 7. A released version alone names its engine, whatever its commit
    {
        EnginePin pin;
        pin.version = "1.2.0";
        pin.present = true;
        JAGE_CHECK(evaluate_engine_pin(pin, "1.2.0", "aaaa11112222", 2000, "", "", "play").state == EnginePinState::Match);
        JAGE_CHECK(evaluate_engine_pin(pin, "1.2.0", "unknown", 0, "", "", "play").state == EnginePinState::Match);
        const EnginePinCheck c = evaluate_engine_pin(pin, "1.3.0", "aaaa11112222", 2000, "", "", "play");
        JAGE_CHECK(c.state == EnginePinState::Older && has(c.message, "needs JAGE 1.2.0, this is 1.3.0+aaaa11112222") && c.fix == "jage engine install --version 1.2.0");
        // the commit decides where a pin has one
        pin.commit = "bbbb11112222";
        JAGE_CHECK(!evaluate_engine_pin(pin, "1.2.0", "aaaa11112222", 2000, "", "", "play").allowed());
    }
    // 8. The version decides before the revision, which counts the commits of one history and orders the builds of one version alone
    {
        const auto newer = [](std::string_view version, std::uint64_t revision, std::string_view running, std::uint64_t running_revision) {
            return evaluate_engine_pin({std::string(version), "bbbb11112222", revision, "", "", true}, running, "aaaa11112222", running_revision, "", "", "play").newer;
        };
        JAGE_CHECK(!newer("0.1.0-dev", 5474, "0.2.0", 1) && newer("0.2.0", 1, "0.1.0-dev", 5474));
        JAGE_CHECK(newer("0.2.0", 7, "0.2.0", 3) && !newer("0.2.0", 3, "0.2.0", 7));
        JAGE_CHECK(newer("0.2.1", 3, "0.2.0", 9) && newer("0.2.1", 3, "0.2.1-dev", 9) && !newer("0.2.0", 9, "0.2.1-dev", 3));
        JAGE_CHECK(!newer("0.2.0", 7, "0.2.0", 0) && !newer("0.2.0", 0, "0.2.0", 7));
    }

    // Invalid "engine" member refusals name the member
    const std::pair<std::string, std::string> bad_cases[] = {
        {R"({"engine": {"version": "0.1.0", "commit": "abcdef1", "extra": 1}})", "engine.extra"},
        {R"({"engine": {"version": "not-semver", "commit": "abcdef1"}})", "engine.version"},
        {R"({"engine": {"version": "0.1.0", "commit": "NOTHEX!"}})", "engine.commit"},
        {R"({"engine": {"version": "0.1.0", "commit": "abcdef"}})", "engine.commit"},
        {R"({"engine": {"version": "0.1.0-dev"}})", "engine.commit"},
        {R"({"engine": {"version": "0.1.0", "commit": "abcdef1", "revision": -5}})", "engine.revision"},
        {R"({"engine": {"version": "0.1.0", "commit": "abcdef1", "compatible": {"from": "0.2.0", "below": "0.1.0"}}})", "compatible"},
    };
    for (const auto& [src, expected] : bad_cases) {
        j::Value v;
        j::ParseError perr;
        JAGE_CHECK(j::parse(src, v, perr));
        EnginePin parsed;
        std::string err;
        JAGE_CHECK(!parse_engine_pin(v, parsed, err) && has(err, expected));
    }
}

// Launchers read the same cases without an installed engine.
JAGE_TEST(project_pin, every_shared_case_reads_and_opens_as_its_file_says) {
    j::Value cases;
    j::ParseError perr;
    JAGE_CHECK(j::parse(read_str(p::join(JAGE_REPO_ROOT, "engine/core/tests/engine_pin_cases.json")), cases, perr) && cases.type() == j::Type::Array && !cases.as_array().empty());
    for (const j::Value& c : cases.as_array()) {
        const std::string name = c.find("case")->as_string(), reads = c.find("reads")->as_string();
        jage::core::EnginePin pin;
        std::string error, wrong;
        const bool ok = jage::core::parse_engine_pin(*c.find("project"), pin, error);
        if ((ok ? (pin.present ? "pinned" : "unpinned") : "refused") != reads) wrong = "reads another way: " + error;
        if (!ok && !has(error, "'" + c.find("member")->as_string() + "'")) wrong = error;
        if (reads == "pinned") {
            const j::Value* const commit = c.find("install")->find("commit");
            const j::Value* const version = c.find("install")->find("version");
            const std::string want = commit != nullptr ? "--commit " + commit->as_string() : "--version " + version->as_string();
            if (jage::core::engine_pin_install_command(pin) != "jage engine install " + want) wrong = "installs another engine than " + want;
            for (const j::Value& e : c.find("engines")->as_array()) {
                const auto r = jage::core::evaluate_engine_pin(pin, e.find("version")->as_string(), e.find("commit")->as_string(), static_cast<std::uint64_t>(e.find("revision")->as_int()), "", "", "play");
                const std::string_view got = r.state == jage::core::EnginePinState::Match ? "named" : r.allowed() ? "compatible" : "another";
                if (got != e.find("answer")->as_string()) wrong = j::write(e) + " is " + std::string(got);
            }
        }
        if (!wrong.empty()) std::printf("    %s: %s\n", name.c_str(), wrong.c_str());
        JAGE_CHECK(wrong.empty());
    }
}

// jage new writes "engine", project info returns it, and pin check + project status hit their latency targets.
JAGE_TEST(project_pin, new_project_pins_engine_and_timing_bounds) {
    const jage::test::TempDir tmp("pin-new");
    const std::string game = p::join(tmp.path(), "PinnedGame");
    const std::string empty_proj = p::join(tmp.path(), "PinnedEmpty");
    const std::string unpinned = p::join(tmp.path(), "Unpinned");
    std::string error;

    JAGE_CHECK(ed::new_project(game, "PinnedGame", "game", error));
    JAGE_CHECK(ed::new_project(empty_proj, "PinnedEmpty", "empty", error));
    JAGE_CHECK(jage::scene::Project::create(unpinned, "Unpinned", error));

    jage::scene::Project pg, pe, pu;
    JAGE_CHECK(pg.open(game, error) && pe.open(empty_proj, error) && pu.open(unpinned, error));
    const jage::core::EnginePin cur = jage::core::current_engine_pin();
    if (cur.present) {
        JAGE_CHECK(pg.engine().present && pg.engine().commit == cur.commit && pg.engine().revision == cur.revision);
        JAGE_CHECK(pe.engine().present && pe.engine().commit == cur.commit);
    }
    JAGE_CHECK(!pu.engine().present);

    // jage project info returns object for pinned and null for unpinned
    const p::ProcessResult info_pinned = run_cli({"project", "info", game, "--json"});
    JAGE_CHECK(info_pinned.exit_code == 0);
    j::Value ip;
    j::ParseError perr;
    JAGE_CHECK(j::parse(info_pinned.stdout_text, ip, perr));
    if (cur.present) {
        JAGE_CHECK(ip.find("engine") != nullptr && ip.find("engine")->type() == j::Type::Object &&
                   ip.find("engine")->find("commit")->as_string() == cur.commit);
    }
    const p::ProcessResult info_unpinned = run_cli({"project", "info", unpinned, "--json"});
    JAGE_CHECK(info_unpinned.exit_code == 0);
    j::Value iu;
    JAGE_CHECK(j::parse(info_unpinned.stdout_text, iu, perr));
    JAGE_CHECK(iu.find("engine") != nullptr && iu.find("engine")->is_null());

    // Latency targets: pin check < 1 ms, project_status <= 50 ms
    jage::core::EnginePinCheck chk;
    (void)p::check_project_engine_pin(game, "play", false, chk, error);
    bool pin_ok = true;
    (void)jage::test::timing_bound("editor.project_pin check_project_engine_pin", jage::test::Bound::Below, 1.0, "ms", [&] {
        constexpr int kIters = 20;
        const auto t0 = std::chrono::steady_clock::now();
        for (int i = 0; i < kIters; ++i) pin_ok = pin_ok && p::check_project_engine_pin(game, "play", false, chk, error);
        return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count() / kIters;
    });
    JAGE_CHECK(pin_ok);
    bool status_ok = true;
    (void)jage::test::timing_bound("editor.project_pin project_status", jage::test::Bound::AtMost, 50.0, "ms", [&] {
        ed::ProjectStatusReport st;
        const auto t1 = std::chrono::steady_clock::now();
        status_ok = status_ok && ed::project_status(game, st, error);
        return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t1).count();
    });
    JAGE_CHECK(status_ok);
}

// Staged migration ladder, --dry-run zero bytes changed, idempotent 2nd update, failing ladder moves nothing, newer refused.
JAGE_TEST(project_pin, migration_dry_run_idempotence_and_failures) {
    ensure_test_components_registered();
    const jage::test::TempDir tmp("pin-migrate");
    const std::string proj = p::join(tmp.path(), "MigProj");
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(proj, "MigProj", error));

    const std::uint64_t cur_rev = jage::core::build_revision();
    const std::uint64_t older_rev = cur_rev > 10 ? cur_rev - 10 : 1;
    write_engine_pin_into(proj, j::Value(j::Object{
        {"version", j::Value("0.1.0-dev")},
        {"commit", j::Value("111122223333")},
        {"revision", j::Value(older_rev)},
    }));

    // Place a version-1 component in scenes/main/objects/aaaaab.json and register it in scene.json
    const std::string scene_json_path = p::join(proj, "scenes/main/scene.json");
    const std::string objects_dir = p::join(proj, "scenes/main/objects");
    JAGE_CHECK(p::create_directories(objects_dir));
    JAGE_CHECK(p::write_text(p::join(objects_dir, "aaaaab.json"),
                             R"({"id":"aaaaab","name":"MigratedEntity","components":{"PinTestComponent":{"$v":1,"legacy":21}},"children":[]})" "\n"));
    {
        j::Value sj;
        j::ParseError sperr;
        JAGE_CHECK(j::parse(read_str(scene_json_path), sj, sperr));
        sj.set("objects", j::Value(j::Array{j::Value("aaaaab")}));
        sj.set("next_id", j::Value(std::int64_t{2}));
        JAGE_CHECK(p::write_text(scene_json_path, j::write(sj) + "\n"));
    }

    // 1. --dry-run stages, reports scenes/main, and changes NO byte in the project
    const auto before_dry = snapshot_tree(proj);
    ed::ProjectUpdateOptions uo;
    uo.project = proj;
    uo.dry_run = true;
    uo.skip_csharp = true;
    ed::ProjectUpdateReport dry_report;
    bool dry_ok = true;
    (void)jage::test::timing_bound("editor.project_pin project_update dry-run", jage::test::Bound::AtMost, 10.0, "s", [&] {
        const auto td0 = std::chrono::steady_clock::now();
        dry_ok = dry_ok && ed::project_update(uo, dry_report, error);
        return std::chrono::duration<double>(std::chrono::steady_clock::now() - td0).count();
    });
    JAGE_CHECK(dry_ok);
    JAGE_CHECK(dry_report.dry_run && std::find(dry_report.migrated.begin(), dry_report.migrated.end(), "scenes/main") != dry_report.migrated.end());
    JAGE_CHECK(snapshot_tree(proj) == before_dry);
    // Bug: a dry run that could not read source/ to its end took the game's own project file for one it had made
    static int looks = 0, broken = 0;
    JAGE_CHECK(p::create_directories(p::join(proj, "source")) && p::write_text(p::join(proj, "source/Mine.csproj"), "mine") && p::write_text(p::join(proj, "source/Other.txt"), "x"));
    for (broken = 1; broken <= 6; ++broken) {
        looks = 0;
        p::detail::set_listing_fault([](std::string_view folder) { return folder.ends_with("/MigProj/source") && ++looks == broken; });
        (void)ed::project_update(uo, dry_report, error);
        p::detail::set_listing_fault(nullptr);
        JAGE_CHECK(p::exists(p::join(proj, "source/Mine.csproj")));
    }
    // Bug: a project file that could not be read when the dry run began, and could at its end, was removed as one the run had written; the run is refused with its name
    static std::string closed[2];
    static int listed = 0;
    static bool opened = false;
    closed[0] = p::join(proj, "source/Mine.csproj");
    closed[1] = p::join(proj, "Directory.Build.props");
    const std::string beside = p::join(objects_dir, "notes.txt");
    std::string text;
    JAGE_CHECK(!p::exists(closed[1]) && p::write_text(closed[1], "mine") && p::write_text(beside, "x"));
    for (const std::string& f : closed) JAGE_CHECK(p::set_file_mode(f, 0));
    if (p::read_text(closed[0], text)) {
        std::printf("    skipped: this user, or this system, reads past the mode of a file\n");
    } else {
        for (const std::string& unread : {closed[1], closed[0]}) {
            for (const std::string& f : closed) JAGE_CHECK(p::set_file_mode(f, f == unread ? 0 : 0600));
            listed = 0;
            opened = false;
            // the run looks into source/ when it begins and when it ends: the file reads again at its end
            p::detail::set_listing_fault([](std::string_view folder) {
                if (folder.ends_with("/MigProj/source") && ++listed == 2) opened = p::set_file_mode(closed[0], 0600) && p::set_file_mode(closed[1], 0600);
                return false;
            });
            const bool ran = ed::project_update(uo, dry_report, error);
            p::detail::set_listing_fault(nullptr);
            std::printf("    %s\n", error.c_str());
            JAGE_CHECK(!ran && has(error, "cannot read " + unread) && opened);
        }
        for (const std::string& f : closed) JAGE_CHECK(p::read_text(f, text) && text == "mine");
    }
    for (const std::string& f : closed) JAGE_CHECK(!p::exists(f) || p::set_file_mode(f, 0600));
    JAGE_CHECK(p::remove_file(closed[1]) && p::remove_file(beside));
    JAGE_CHECK(p::remove_directory(p::join(proj, "source")) && snapshot_tree(proj) == before_dry);

    // 2. Live update migrates scenes/main and updates project.json engine pin last
    uo.dry_run = false;
    ed::ProjectUpdateReport live_report;
    // Bug: object files a broken-off listing did not name stayed at their old version, or were removed
    JAGE_CHECK(p::write_text(p::join(objects_dir, "notes.txt"), "x"));
    const auto before_cut = snapshot_tree(proj);
    p::detail::set_listing_fault([](std::string_view folder) { return folder.ends_with("/scenes/main/objects"); });
    const bool cut = ed::project_update(uo, live_report, error);
    p::detail::set_listing_fault(nullptr);
    std::printf("    %s\n", error.c_str());
    JAGE_CHECK(!cut && has(error, "to its end") && snapshot_tree(proj) == before_cut && p::remove_file(p::join(objects_dir, "notes.txt")));
    live_report = {};
    JAGE_CHECK(ed::project_update(uo, live_report, error));
    JAGE_CHECK(std::find(live_report.migrated.begin(), live_report.migrated.end(), "scenes/main") != live_report.migrated.end());
    const j::Value rj = live_report.json();
    JAGE_CHECK(rj.find("format")->as_string() == "jage-project-update" && rj.find("version")->as_int() == 1);
    const std::string migrated_obj = read_str(p::join(objects_dir, "aaaaab.json"));
    JAGE_CHECK(has(migrated_obj, "\"$v\": 2") && has(migrated_obj, "\"value\": 42") && !has(migrated_obj, "\"legacy\""));
    jage::scene::Project reopened;
    JAGE_CHECK(reopened.open(proj, error));
    if (jage::core::current_engine_pin().present) {
        JAGE_CHECK(reopened.engine().present && reopened.engine().commit == jage::core::current_engine_pin().commit);
    }

    // 3. Second update changes nothing (idempotent)
    const auto after_first = snapshot_tree(proj);
    ed::ProjectUpdateReport second_report;
    JAGE_CHECK(ed::project_update(uo, second_report, error));
    JAGE_CHECK(second_report.migrated.empty() && snapshot_tree(proj) == after_first);

    // 4. Failing ladder moves nothing and names document + component
    write_engine_pin_into(proj, j::Value(j::Object{
        {"version", j::Value("0.1.0-dev")},
        {"commit", j::Value("111122223333")},
        {"revision", j::Value(older_rev)},
    }));
    JAGE_CHECK(p::write_text(p::join(objects_dir, "aaaaac.json"),
                             R"({"id":"aaaaac","name":"BrokenEntity","components":{"PinFailComponent":{"$v":1,"value":7}},"children":[]})" "\n"));
    {
        j::Value sj;
        j::ParseError sperr;
        JAGE_CHECK(j::parse(read_str(scene_json_path), sj, sperr));
        sj.set("objects", j::Value(j::Array{j::Value("aaaaab"), j::Value("aaaaac")}));
        sj.set("next_id", j::Value(std::int64_t{3}));
        JAGE_CHECK(p::write_text(scene_json_path, j::write(sj) + "\n"));
    }
    const auto before_fail = snapshot_tree(proj);
    ed::ProjectUpdateReport fail_report;
    JAGE_CHECK(!ed::project_update(uo, fail_report, error));
    JAGE_CHECK(has(error, "scenes/main") && has(error, "PinFailComponent"));
    JAGE_CHECK(snapshot_tree(proj) == before_fail);

    // 5. Higher revision is refused before touching any file
    const std::string newer_proj = p::join(tmp.path(), "NewerProj");
    JAGE_CHECK(jage::scene::Project::create(newer_proj, "NewerProj", error));
    write_engine_pin_into(newer_proj, j::Value(j::Object{
        {"version", j::Value(std::string(jage::core::version_name()))},
        {"commit", j::Value("9999aaaabbbb")},
        {"revision", j::Value(cur_rev + 100)},
    }));
    const auto before_newer = snapshot_tree(newer_proj);
    uo.project = newer_proj;
    JAGE_CHECK(!ed::project_update(uo, fail_report, error) && has(error, "a newer engine than this one"));
    JAGE_CHECK(snapshot_tree(newer_proj) == before_newer);
    // a higher version is refused whatever the revision says
    write_engine_pin_into(newer_proj, j::Value(j::Object{{"version", j::Value("99.0.0")}, {"commit", j::Value("9999aaaabbbb")}, {"revision", j::Value(1)}}));
    const auto before_version = snapshot_tree(newer_proj);
    JAGE_CHECK(!ed::project_update(uo, fail_report, error) && has(error, "a newer engine than this one") && snapshot_tree(newer_proj) == before_version);

    // a project of an older version moves, however many commits that engine's history had
    write_engine_pin_into(newer_proj, j::Value(j::Object{{"version", j::Value("0.0.9")}, {"commit", j::Value("9999aaaabbbb")}, {"revision", j::Value(cur_rev + 100)}}));
    JAGE_CHECK(ed::project_update(uo, fail_report, error));

    // 6. A dry run that compiles leaves no folder and no project file behind
    const std::string code_proj = p::join(tmp.path(), "CodeProj");
    JAGE_CHECK(jage::scene::Project::create(code_proj, "CodeProj", error) && p::create_directories(p::join(code_proj, "source")));
    JAGE_CHECK(p::write_text(p::join(code_proj, "source/Game.cs"), "namespace CodeProj { class Broken { int x = \"text\"; } }\n"));
    const auto before_code = snapshot_tree(code_proj);
    const bool had_cache = p::exists(p::join(code_proj, "cache"));
    ed::ProjectUpdateOptions co;
    co.project = code_proj;
    co.dry_run = true;
    ed::ProjectUpdateReport code_report;
    JAGE_CHECK(ed::project_update(co, code_report, error) && code_report.csharp_failed && !code_report.csharp.empty());
    JAGE_CHECK(snapshot_tree(code_proj) == before_code && p::exists(p::join(code_proj, "cache")) == had_cache);
}

// The collider values of scene format 3 live in material documents since: the update writes them with the scenes that name them.
JAGE_TEST(project_pin, an_update_keeps_the_friction_and_restitution_of_every_collider) {
    namespace ph = jage::physics;
    const jage::test::TempDir tmp("pin-materials");
    const std::string proj = p::join(tmp.path(), "Slide");
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(proj, "Slide", error));
    // a project written on Windows: project.json starts with a byte order mark
    const std::string pj = p::join(proj, "project.json");
    JAGE_CHECK(p::write_text(pj, "\xEF\xBB\xBF{\"format\": \"jage-project\", \"version\": 1, \"name\": \"Slide\", \"documents\": [{\"name\": \"main\", \"kind\": \"scene\", \"path\": \"scenes/main\", \"boot\": true}]}\n"));
    const auto entity = [](std::string_view id, std::string_view name, std::string_view rest) {
        return "{\"id\": \"" + std::string(id) + "\", \"stable\": \"a0d10000000" + std::string(id.substr(1)) + "\", \"name\": \"" + std::string(name) + "\", " + std::string(rest) + ", \"children\": []}\n";
    };
    const auto document = [&](const std::string& folder, std::string_view kind, std::string_view objects) {
        return p::create_directories(p::join(proj, folder + "/objects")) &&
               p::write_text(p::join(proj, folder + "/scene.json"), "{\"format\": \"jage-scene\", \"version\": 3, \"name\": \"x\", \"kind\": \"" + std::string(kind) + "\", \"objects\": [" + std::string(objects) + "], \"next_id\": 9}\n");
    };
    JAGE_CHECK(document("scenes/main", "scene", "\"aaaaab\", \"aaaaac\", \"aaaaad\""));
    JAGE_CHECK(p::write_text(p::join(proj, "scenes/main/objects/aaaaab.json"), entity("aaaaab", "Slide", R"("components": {"Collider": {"$v": 1, "friction": 0.8, "restitution": 0.0}})")));
    // an instance that overrides one of the two values of a prefab the project does not list
    JAGE_CHECK(p::write_text(p::join(proj, "scenes/main/objects/aaaaac.json"), entity("aaaaac", "Ball", R"("prefab": {"path": "prefabs/ball", "overrides": {"Collider/friction": 0.9}}, "components": {})")));
    JAGE_CHECK(p::write_text(p::join(proj, "scenes/main/objects/aaaaad.json"), entity("aaaaad", "Floor", R"("components": {"Collider": {"$v": 1}})")));
    JAGE_CHECK(document("prefabs/ball", "prefab", "\"aaaaab\""));
    JAGE_CHECK(p::write_text(p::join(proj, "prefabs/ball/objects/aaaaab.json"), entity("aaaaab", "Ball", R"("components": {"Collider": {"$v": 1, "friction": 0.2, "restitution": 0.6}})")));

    ed::ProjectUpdateOptions uo;
    uo.project = proj;
    uo.dry_run = true;
    uo.skip_csharp = true;
    const auto before = snapshot_tree(proj);
    ed::ProjectUpdateReport dry, live;
    const bool named = has_engine_pin();
    JAGE_CHECK(ed::project_update(uo, dry, error) == named);
    if (!named) return;
    const std::vector<std::string> expected = {"assets/physics/materials/friction-0.2-restitution-0.6.physicsmaterial.json", "assets/physics/materials/friction-0.8-restitution-0.physicsmaterial.json",
                                               "assets/physics/materials/friction-0.9-restitution-0.6.physicsmaterial.json"};
    JAGE_CHECK(dry.materials == expected && snapshot_tree(proj) == before);
    // a dry run before it in the same process takes nothing from the update
    uo.dry_run = false;
    JAGE_CHECK(ed::project_update(uo, live, error) && live.materials == expected && live.migrated == dry.migrated);
    jage::scene::Project project;
    JAGE_CHECK(project.open(proj, error) && project.engine().present);
    const auto values = [&](std::uint64_t id) -> const ph::ProjectMaterial* {
        static std::vector<ph::ProjectMaterial> all;
        all = ph::project_materials(project);
        const auto it = std::find_if(all.begin(), all.end(), [&](const ph::ProjectMaterial& m) { return m.id == id && m.error.empty(); });
        return it != all.end() ? &*it : nullptr;
    };
    const auto names = [&](const std::string& file, float friction, float restitution) {
        const std::uint64_t id = ph::derived_material_id(friction, restitution);
        const ph::ProjectMaterial* m = values(id);
        char hex[17];
        std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(id));
        return has(read_str(p::join(proj, file)), hex) && m != nullptr && m->values.friction == friction && m->values.restitution == restitution;
    };
    JAGE_CHECK(names("scenes/main/objects/aaaaab.json", 0.8f, 0.0f));
    JAGE_CHECK(names("scenes/main/objects/aaaaac.json", 0.9f, 0.6f));
    JAGE_CHECK(names("prefabs/ball/objects/aaaaab.json", 0.2f, 0.6f));
    JAGE_CHECK(!ph::project_needs_material_migration(project));
    const auto after = snapshot_tree(proj);
    ed::ProjectUpdateReport again;
    JAGE_CHECK(ed::project_update(uo, again, error) && again.migrated.empty() && again.materials.empty() && snapshot_tree(proj) == after);
}

// A project of scene format 3 whose update writes the manifest, five materials, six documents and the pin.
std::string make_older_project(const std::string& folder, const std::string& name) {
    const std::string proj = p::join(folder, name);
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(proj, name, error));
    JAGE_CHECK(p::write_text(p::join(proj, "project.json"), "{\"format\": \"jage-project\", \"version\": 1, \"name\": \"" + name + "\", \"documents\": [{\"name\": \"main\", \"kind\": \"scene\", \"path\": \"./scenes/main\", \"boot\": true}]}\n"));
    const auto document = [&](const std::string& at, std::string_view kind, std::initializer_list<std::pair<std::string_view, std::string_view>> entities) {
        std::string objects;
        JAGE_CHECK(p::create_directories(p::join(proj, at + "/objects")));
        for (const auto& [id, rest] : entities) {
            objects += (objects.empty() ? "\"" : ", \"") + std::string(id) + "\"";
            JAGE_CHECK(p::write_text(p::join(proj, at + "/objects/" + std::string(id) + ".json"),
                                     "{\"id\": \"" + std::string(id) + "\", \"stable\": \"" + jage::core::sha256(at + std::string(id)).hex().substr(0, 16) + "\", \"name\": \"E\", " + std::string(rest) + "}\n"));
        }
        JAGE_CHECK(p::write_text(p::join(proj, at + "/scene.json"), "{\"format\": \"jage-scene\", \"version\": 3, \"name\": \"x\", \"kind\": \"" + std::string(kind) + "\", \"objects\": [" + objects + "], \"next_id\": 9}\n"));
    };
    document("prefabs/ball", "prefab", {{"aaaaab", R"("components": {"Collider": {"$v": 1, "friction": 0.8, "restitution": 0.3}}, "children": [])"}});
    document("prefabs/heavy", "prefab", {{"aaaaab", R"("prefab": {"path": "prefabs/ball", "overrides": {}}, "components": {}, "children": [])"}});
    document("prefabs/rough", "prefab", {{"aaaaab", R"("prefab": {"path": "prefabs/heavy", "overrides": {"Collider/friction": 0.6}}, "components": {}, "children": [])"}});
    document("prefabs/pair", "prefab", {{"aaaaab", R"("components": {}, "children": [{"id": "aaaaad", "stable": "a0d1000000000077", "name": "Nested", "prefab": {"path": "prefabs/heavy", "overrides": {}}, "components": {}, "children": []}])"}});
    document("prefabs/boxed", "prefab", {{"aaaaab", R"("prefab": {"path": "prefabs/pair", "overrides": {}}, "components": {}, "children": [])"}});
    document("scenes/main", "scene",
             {{"aaaaab", R"("prefab": {"path": "prefabs/heavy", "overrides": {"Collider/friction": 0.9}}, "components": {}, "children": [])"},
              {"aaaaac", R"("prefab": {"path": "prefabs/pair", "overrides": {"aaaaad/Collider/restitution": 0.7}}, "components": {}, "children": [])"},
              {"aaaaad", R"("prefab": {"path": "prefabs/rough", "overrides": {"Collider/restitution": 0.1}}, "components": {}, "children": [])"},
              {"aaaaae", R"("prefab": {"path": "prefabs/boxed", "overrides": {"aaaaac/Collider/friction": 0.2}}, "components": {}, "children": [])"}});
    return proj;
}

// A variant's root and a nested instance hold no collider of their own: an override that names one value takes the other through them.
JAGE_TEST(project_pin, a_one_sided_override_takes_its_other_value_through_variants_and_nested_prefabs) {
    namespace ph = jage::physics;
    if (!has_engine_pin()) return;
    const jage::test::TempDir tmp("pin-variants");
    const std::string proj = make_older_project(tmp.path(), "Variants");
    std::string error;
    ed::ProjectUpdateOptions uo;
    uo.project = proj;
    uo.skip_csharp = true;
    ed::ProjectUpdateReport r;
    JAGE_CHECK(ed::project_update(uo, r, error));
    // the path the project writes with "./" and the folder below scenes are one document
    JAGE_CHECK(std::ranges::count(r.migrated, "scenes/main") == 1 && std::ranges::count(r.migrated, "./scenes/main") == 0);
    const auto names = [&](const std::string& file, float friction, float restitution) {
        char hex[17];
        std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(ph::derived_material_id(friction, restitution)));
        const std::string text = read_str(p::join(proj, file));
        if (!has(text, hex)) std::printf("    %s: %s\n", file.c_str(), text.c_str());
        return has(text, hex);
    };
    JAGE_CHECK(names("prefabs/ball/objects/aaaaab.json", 0.8f, 0.3f));
    JAGE_CHECK(names("prefabs/rough/objects/aaaaab.json", 0.6f, 0.3f));
    JAGE_CHECK(names("scenes/main/objects/aaaaab.json", 0.9f, 0.3f));
    JAGE_CHECK(names("scenes/main/objects/aaaaac.json", 0.8f, 0.7f));
    JAGE_CHECK(names("scenes/main/objects/aaaaad.json", 0.6f, 0.1f));
    JAGE_CHECK(names("scenes/main/objects/aaaaae.json", 0.2f, 0.3f));
}

// An object file named unlike its object: a save writes the object's own file and removes this one.
void add_misnamed_object(const std::string& proj) {
    JAGE_CHECK(p::write_text(p::join(proj, "scenes/main/objects/misnamed.json"), R"({"id": "aaaaaf", "stable": "a0d10000000000af", "name": "E", "components": {}, "children": []})" "\n"));
}

j::Value older_pin() {
    const std::uint64_t now = jage::core::build_revision();
    return j::Value(j::Object{{"version", j::Value("0.1.0-dev")}, {"commit", j::Value("222233334444")}, {"revision", j::Value(static_cast<std::int64_t>(now > 5 ? now - 5 : 1))}});
}

// An update killed after the new pin is in project.json: at the removal that follows it, or with every file in place before the journal says so.
void kill_update_after_the_pin(const std::string& proj, bool at_removal) {
    ed::ProjectUpdateOptions uo;
    uo.project = proj;
    uo.skip_csharp = true;
    bool pinned = false;
    ed::set_file_fault([&](std::string_view at) {
        const bool here = pinned && (at_removal ? at.starts_with("remove ") : at == "journal");
        if (at == "write project.json") pinned = true;
        return here ? ed::FileFault::Crash : ed::FileFault::None;
    });
    ed::ProjectUpdateReport r;
    std::string error;
    JAGE_CHECK(!ed::project_update(uo, r, error));
    ed::set_file_fault({});
    jage::core::EnginePin pin;
    JAGE_CHECK(p::read_project_engine_pin(proj, pin, error) && jage::core::engine_pin_names(pin, jage::core::version_name(), jage::core::build_commit()));
}

// The pin a killed update wrote already is not the project's: the files go back first, and the pin that comes back with them is judged.
JAGE_TEST(project_pin, a_kill_after_the_new_pin_is_taken_back_before_anything_judges_the_pin) {
    if (!has_engine_pin()) return;
    for (const bool at_removal : {true, false}) {
        const jage::test::TempDir tmp("pin-killed");
        const std::string proj = make_older_project(tmp.path(), "Killed");
        add_misnamed_object(proj);
        write_engine_pin_into(proj, older_pin());
        const auto before = snapshot_tree(proj);
        std::string error;
        ed::ProjectUpdateOptions uo;
        uo.project = proj;
        uo.skip_csharp = true;

        // the editor asks its question; Cancel leaves the project before the update, and the person hears of it
        kill_update_after_the_pin(proj, at_removal);
        JAGE_CHECK(snapshot_tree(proj) != before);
        {
            ed::Session s;
            int asked = 0;
            std::string told;
            s.ask_engine_pin = [&](const jage::core::EnginePinCheck& c) { ++asked; JAGE_CHECK(c.pin.commit == "222233334444"); return ed::Session::EnginePinChoice::Cancel; };
            s.tell_recovered = [&](const std::string& text) { told = text; };
            JAGE_CHECK(!s.open_project(proj, error) && error == "cancelled" && asked == 1 && snapshot_tree(proj) == before);
            JAGE_CHECK(has(told, "Update the project to JAGE") && has(told, "back as before it"));
        }

        // a dry run takes it back, says so and changes nothing else
        kill_update_after_the_pin(proj, at_removal);
        uo.dry_run = true;
        ed::ProjectUpdateReport dry;
        JAGE_CHECK(ed::project_update(uo, dry, error) && dry.recovered.size() == 1 && dry.from.commit == "222233334444" && has(dry.text(), "taken back first: ") && snapshot_tree(proj) == before);
        uo.dry_run = false;

        // a command that reads the files refuses until then, the editor's pin check does not
        kill_update_after_the_pin(proj, at_removal);
        const auto killed = snapshot_tree(proj);
        jage::core::EnginePinCheck chk;
        JAGE_CHECK(!p::check_project_engine_pin(proj, "play", false, chk, error) && has(error, "was not finished when its process ended") && has(error, "jage project update --dry-run") && snapshot_tree(proj) == killed);
        JAGE_CHECK(p::judge_project_engine_pin(proj, "editor", false, chk, error));

        // the next update does the whole of it, the pin with the files
        ed::ProjectUpdateReport again, second;
        JAGE_CHECK(ed::project_update(uo, again, error) && again.recovered.size() == 1 && again.from.commit == "222233334444");
        jage::core::EnginePin pin;
        JAGE_CHECK(p::read_project_engine_pin(proj, pin, error) && jage::core::engine_pin_names(pin, jage::core::version_name(), jage::core::build_commit()));
        JAGE_CHECK(ed::project_update(uo, second, error) && second.migrated.empty() && second.recovered.empty() && p::check_project_engine_pin(proj, "play", false, chk, error));
    }
}

JAGE_TEST(project_pin, a_step_that_does_not_come_back_whole_stops_the_update_and_a_command_waits_for_one_that_runs) {
    if (!has_engine_pin()) return;
    const jage::test::TempDir tmp("pin-stuck");
    const std::string proj = make_older_project(tmp.path(), "Stuck");
    add_misnamed_object(proj);
    std::string error;
    jage::core::EnginePinCheck chk;
    // a scene edited since the kill stays, is named with its kept copy, and no migration starts
    kill_update_after_the_pin(proj, true);
    const std::string file = p::join(proj, "scenes/main/scene.json"), theirs = read_str(file) + "\n";
    JAGE_CHECK(p::write_text(file, theirs));
    ed::Session s;
    const ed::CommandResult stopped = s.run("project.update", j::Value(j::Object{{"project", j::Value(proj)}}));
    JAGE_CHECK(!stopped.ok && has(stopped.error, "the update did not start") && has(stopped.error, "scenes/main/scene.json: ") && has(stopped.error, "its kept copy is in ") && read_str(file) == theirs);
    jage::core::EnginePin pin;
    JAGE_CHECK(p::read_project_engine_pin(proj, pin, error) && !pin.present);

    // while a step runs its files are half way, so a command says to wait, and passes after it
    const std::string running = make_older_project(tmp.path(), "Running");
    bool waits = false;
    ed::set_file_fault([&](std::string_view at) { if (at == "write project.json") waits = !p::check_project_engine_pin(running, "play", false, chk, error) && has(error, "wait for it"); return ed::FileFault::None; });
    ed::ProjectUpdateOptions uo;
    uo.project = running;
    uo.skip_csharp = true;
    ed::ProjectUpdateReport r;
    JAGE_CHECK(ed::project_update(uo, r, error) && waits && p::check_project_engine_pin(running, "play", false, chk, error));
    ed::set_file_fault({});

    // a step that ends within the two seconds a check waits, as a save does, stops nothing
    const std::string saving = p::join(running, "cache/recovery/kept");
    const auto journal = [&](const char* state) { return p::write_text(p::join(saving, "9-9/journal.json"), std::string("{\"state\": \"") + state + "\"}"); };
    JAGE_CHECK(p::create_directories(p::join(saving, "9-9")) && p::create_directories(p::join(saving, "open")) && journal("applying") && p::write_text(p::join(saving, "open/9-9"), ""));
    std::atomic<bool> held = false;
    std::thread step([&] {
        p::FileLock lock;
        (void)lock.acquire(p::join(saving, "running.lock"));
        held = true;
        p::sleep_ns(300'000'000);
        (void)journal("done");
    });
    while (!held) p::sleep_ns(1'000'000);
    JAGE_CHECK(p::check_project_engine_pin(running, "play", false, chk, error));
    step.join();
}

// The pin that comes back may name a newer engine: the refusal is about that one, not about the pin the killed step wrote.
JAGE_TEST(project_pin, a_newer_engines_pin_that_comes_back_refuses_the_update) {
    if (!has_engine_pin()) return;
    const jage::test::TempDir tmp("pin-back-newer");
    const std::string proj = p::join(tmp.path(), "Newer");
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(proj, "Newer", error));
    write_engine_pin_into(proj, j::Value(j::Object{{"version", j::Value(std::string(jage::core::version_name()))}, {"commit", j::Value("222233334444")}, {"revision", j::Value(static_cast<std::int64_t>(jage::core::build_revision() + 100))}}));
    const auto before = snapshot_tree(proj);
    const std::string old_text = before.at("project.json");
    write_engine_pin_into(proj, jage::core::engine_pin_json(jage::core::current_engine_pin()));
    const std::string new_text = read_str(p::join(proj, "project.json"));
    JAGE_CHECK(p::write_text(p::join(proj, "project.json"), old_text));
    ed::FileTransactionHost host;
    host.kept = p::join(proj, "cache/recovery/kept");
    host.root = std::make_shared<const p::ResolvedRoot>(proj);
    ed::FilePlan plan("Name another engine");
    plan.write("project.json", new_text, jage::core::content_hash(old_text));
    bool pinned = false;
    ed::set_file_fault([&](std::string_view at) { if (at == "write project.json") pinned = true; return pinned && at == "journal" ? ed::FileFault::Crash : ed::FileFault::None; });
    ed::FileResult done;
    JAGE_CHECK(ed::FileTransaction::apply(host, plan, done) == nullptr && read_str(p::join(proj, "project.json")) == new_text);
    ed::set_file_fault({});
    ed::ProjectUpdateOptions uo;
    uo.project = proj;
    uo.skip_csharp = true;
    ed::ProjectUpdateReport r;
    JAGE_CHECK(!ed::project_update(uo, r, error) && has(error, "a newer engine than this one") && r.recovered.size() == 1 && snapshot_tree(proj) == before);
}

// The folders every project has are taken as the disk names them, so `Scenes` and a listed `scenes/main` are one place on a disk that ignores case.
JAGE_TEST(project_pin, an_update_takes_the_document_folders_as_the_disk_names_them) {
    if (!has_engine_pin()) return;
    const jage::test::TempDir tmp("pin-case");
    const std::string proj = make_older_project(tmp.path(), "Case");
    if (!p::exists(p::join(proj, "SCENES"))) { std::printf("    this disk tells case apart\n"); return; }
    for (const char* name : {"scenes", "prefabs"}) {
        const std::string capital = std::string(1, static_cast<char>(name[0] - 'a' + 'A')) + (name + 1);
        JAGE_CHECK(p::rename(p::join(proj, name), p::join(proj, "moving")) && p::rename(p::join(proj, "moving"), p::join(proj, capital)));
    }
    ed::ProjectUpdateOptions uo;
    uo.project = proj;
    uo.skip_csharp = true;
    ed::ProjectUpdateReport r;
    std::string error;
    const bool ok = ed::project_update(uo, r, error);
    if (!ok) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(ok && std::ranges::count(r.migrated, "Scenes/main") == 1 && std::ranges::count(r.migrated, "scenes/main") == 0 && std::ranges::count(r.migrated, "Prefabs/ball") == 1);
}

// macOS lists a name with the letters it was made with and finds it composed another way too: that is one document.
JAGE_TEST(project_pin, an_update_takes_a_folder_whose_letters_are_composed_another_way_once) {
    if (!has_engine_pin()) return;
    const jage::test::TempDir tmp("pin-letters");
    const std::string proj = make_older_project(tmp.path(), "Letters"), composed = "scenes/H\xc3\xb6hle", apart = "scenes/Ho\xcc\x88hle";
    JAGE_CHECK(p::rename(p::join(proj, "scenes/main"), p::join(proj, apart)));
    if (!p::is_directory(p::join(proj, composed))) { std::printf("    this disk tells the two forms apart\n"); return; }
    std::string text = read_str(p::join(proj, "project.json"));
    const std::size_t at = text.find("scenes/main");
    JAGE_CHECK(at != std::string::npos && p::write_text(p::join(proj, "project.json"), text.replace(at, 11, composed)));
    ed::ProjectUpdateOptions uo;
    uo.project = proj;
    uo.skip_csharp = true;
    ed::ProjectUpdateReport r;
    std::string error;
    const bool ok = ed::project_update(uo, r, error);
    if (!ok) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(ok && std::ranges::count(r.migrated, apart) == 1 && std::ranges::count(r.migrated, composed) == 0);
}

// The files, their removals and the pin go in as one step: whatever stops it, the project is the one before, and the next run finishes it.
JAGE_TEST(project_pin, an_update_that_stops_between_two_files_leaves_the_project_before_it_and_the_next_one_completes) {
    if (!has_engine_pin()) return;
    const jage::test::TempDir tmp("pin-stops");
    const std::string proj = make_older_project(tmp.path(), "Stops");
    add_misnamed_object(proj);
    std::string error;
    ed::ProjectUpdateOptions uo;
    uo.project = proj;
    uo.skip_csharp = true;
    const auto restore = [&](const std::map<std::string, std::string>& tree) {
        for (const auto& [name, text] : snapshot_tree(proj)) if (!tree.contains(name)) JAGE_CHECK(p::remove_file(p::join(proj, name)));
        for (const auto& [name, text] : tree) JAGE_CHECK(p::write_text(p::join(proj, name), text));
    };
    const auto before = snapshot_tree(proj);
    std::vector<std::string> changes;
    ed::set_file_fault([&](std::string_view at) { if (at.starts_with("write ") || at.starts_with("remove ")) changes.emplace_back(at); return ed::FileFault::None; });
    ed::ProjectUpdateReport r;
    JAGE_CHECK(ed::project_update(uo, r, error));
    ed::set_file_fault({});
    const auto after = snapshot_tree(proj);
    // the removal comes after the pin, so the last stop is between the two
    JAGE_CHECK(changes.size() > 10 && std::ranges::count(changes, "write project.json") == 1 && changes.back() == "remove scenes/main/objects/misnamed.json" && after != before);
    const auto pin_at = static_cast<std::size_t>(std::ranges::find(changes, "write project.json") - changes.begin());
    for (const ed::FileFault kind : {ed::FileFault::Fail, ed::FileFault::Crash})
        for (const std::size_t stop : {std::size_t{1}, changes.size() / 2, pin_at, changes.size() - 1}) {
            restore(before);
            std::size_t at_change = 0;
            ed::set_file_fault([&](std::string_view at) { return (at.starts_with("write ") || at.starts_with("remove ")) && at_change++ == stop ? kind : ed::FileFault::None; });
            ed::ProjectUpdateReport stopped, again;
            JAGE_CHECK(!ed::project_update(uo, stopped, error));
            ed::set_file_fault({});
            const auto left = snapshot_tree(proj);
            JAGE_CHECK(kind == ed::FileFault::Fail ? left == before : left != before);
            JAGE_CHECK(ed::project_update(uo, again, error) && snapshot_tree(proj) == after);
            JAGE_CHECK((kind == ed::FileFault::Crash) == !again.recovered.empty());
        }
    // another editor saves a scene, or the project's settings, after the update read them: their file stays and nothing else moves
    auto with_manifest = before;
    with_manifest["assets.manifest.json"] = R"({"version": 1, "default_licence": "proprietary", "entries": [], "shelves": []})";
    for (const auto& [file, base] : {std::pair{"scenes/main/scene.json", before}, {"scenes/main/objects/aaaaab.json", before}, {"project.json", before}, {"assets.manifest.json", with_manifest}, {"assets.manifest.json", before}}) {
        restore(base);
        const bool stood = base.contains(file);
        const std::string at = p::join(proj, file), theirs = with_manifest.at(file) + "\n";
        uo.staged = [&] { JAGE_CHECK(p::write_text(at, theirs)); };
        auto want = base;
        want[file] = theirs;
        ed::ProjectUpdateReport late;
        JAGE_CHECK(!ed::project_update(uo, late, error) && has(error, std::string(file) + (stood ? ": was edited in the meantime" : ": already exists")) && snapshot_tree(proj) == want);
    }
}

// The pin says that this engine reads the project, so a document of a newer one refuses it, due for a migration or not.
JAGE_TEST(project_pin, an_update_refuses_a_document_of_a_newer_engine_that_needs_no_migration) {
    if (!has_engine_pin()) return;
    ensure_test_components_registered();
    const jage::test::TempDir tmp("pin-newer-doc");
    const std::string proj = p::join(tmp.path(), "Ahead");
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(proj, "Ahead", error) && p::create_directories(p::join(proj, "scenes/main/objects")));
    const auto scene = [&](std::uint32_t version) {
        return p::write_text(p::join(proj, "scenes/main/scene.json"), "{\"format\": \"jage-scene\", \"version\": " + std::to_string(version) + ", \"name\": \"main\", \"kind\": \"scene\", \"objects\": [\"aaaaab\"], \"next_id\": 9}\n");
    };
    JAGE_CHECK(p::write_text(p::join(proj, "scenes/main/objects/aaaaab.json"), R"({"id": "aaaaab", "stable": "a0d10000000000ab", "name": "E", "components": {"PinTestComponent": {"$v": 99, "value": 1}}, "children": []})" "\n"));
    ed::ProjectUpdateOptions uo;
    uo.project = proj;
    uo.skip_csharp = true;
    ed::ProjectUpdateReport r;
    JAGE_CHECK(scene(jage::scene::kSceneFormatVersion));
    auto before = snapshot_tree(proj);
    JAGE_CHECK(!ed::project_update(uo, r, error) && has(error, "document scenes/main: written by a newer engine: component PinTestComponent version 99") && snapshot_tree(proj) == before);
    JAGE_CHECK(p::write_text(p::join(proj, "scenes/main/objects/aaaaab.json"), R"({"id": "aaaaab", "stable": "a0d10000000000ab", "name": "E", "components": {}, "children": []})" "\n") && scene(99));
    before = snapshot_tree(proj);
    JAGE_CHECK(!ed::project_update(uo, r, error) && has(error, "jage-scene version 99") && snapshot_tree(proj) == before);
}

// What an update cannot carry over stops it with the project as it was: a migration of its own command, an object that does not load, a folder outside.
JAGE_TEST(project_pin, an_update_that_would_lose_something_moves_nothing) {
    if (!has_engine_pin()) return;
    const jage::test::TempDir tmp("pin-refuse");
    std::string error;
    ed::ProjectUpdateOptions uo;
    uo.skip_csharp = true;
    const auto made = [&](const std::string& name, const std::string& members) {
        const std::string proj = p::join(tmp.path(), name);
        JAGE_CHECK(jage::scene::Project::create(proj, name, error));
        JAGE_CHECK(p::write_text(p::join(proj, "project.json"), "{\"version\": 1, \"name\": \"" + name + "\", " + members + "}\n"));
        JAGE_CHECK(p::create_directories(p::join(proj, "scenes/main/objects")));
        JAGE_CHECK(p::write_text(p::join(proj, "scenes/main/scene.json"), R"({"format": "jage-scene", "version": 2, "name": "main", "kind": "scene", "objects": [], "next_id": 9})" "\n"));
        return proj;
    };
    const auto refused = [&](const std::string& proj, std::string_view why) {
        const auto before = snapshot_tree(tmp.path());
        uo.project = proj;
        ed::ProjectUpdateReport r;
        const bool ok = !ed::project_update(uo, r, error) && has(error, why) && snapshot_tree(tmp.path()) == before;
        if (!ok) std::printf("    expected \"%s\": %s\n", std::string(why).c_str(), error.c_str());
        return ok;
    };
    JAGE_CHECK(refused(made("Rows", R"("packages": [{"name": "kit", "path": "../kit"}])"), "jage package migrate --project"));
    const std::string broken = made("Broken", R"("documents": [])");
    JAGE_CHECK(p::write_text(p::join(broken, "scenes/main/objects/aaaaab.json"), R"({"name": "without an id", "components": {}, "children": []})" "\n"));
    JAGE_CHECK(refused(broken, "entity without id"));

    // the folder beside the project holds an older scene, which an update of the project never touches
    const std::string beside = made("Beside", R"("documents": [])");
    JAGE_CHECK(refused(made("Outside", R"("documents": [{"name": "main", "kind": "scene", "path": "../Beside/scenes/main"}])"), "document main"));
    JAGE_CHECK(has(read_str(p::join(beside, "scenes/main/scene.json")), "\"version\": 2"));

    // one distance of a zone, whose other the ladder cannot know: taken from the prefab, else a refusal
    const std::string zones = made("Zones", R"("documents": [])");
    const std::string instance = p::join(zones, "scenes/main/objects/aaaaab.json");
    JAGE_CHECK(p::write_text(instance, R"({"id": "aaaaab", "stable": "a0d10000000000ab", "name": "Cave", "prefab": {"path": "prefabs/cave", "overrides": {"ReverbZone/min_distance": 4.0}}, "components": {}, "children": []})" "\n"));
    JAGE_CHECK(refused(zones, "names only its min_distance"));
    JAGE_CHECK(p::create_directories(p::join(zones, "prefabs/cave/objects")));
    JAGE_CHECK(p::write_text(p::join(zones, "prefabs/cave/scene.json"), R"({"format": "jage-scene", "version": 2, "name": "cave", "kind": "prefab", "objects": ["aaaaab"], "next_id": 2})" "\n"));
    JAGE_CHECK(p::write_text(p::join(zones, "prefabs/cave/objects/aaaaab.json"),
                             R"({"id": "aaaaab", "stable": "a0d10000000000bb", "name": "Cave", "components": {"ReverbZone": {"$v": 1, "min_distance": 8.0, "max_distance": 20.0}}, "children": []})" "\n"));
    ed::ProjectUpdateReport r;
    uo.project = zones;
    JAGE_CHECK(ed::project_update(uo, r, error) && r.notes.size() == 1);
    const std::string cave = read_str(instance);
    JAGE_CHECK(has(cave, "\"AudioZone/radius\": 20") && has(cave, "\"AudioZone/blend\": 16"));

    // the prefab is a variant of the one with the zone
    const std::string variants = made("ZoneVariants", R"("documents": [])");
    const std::string inside = p::join(variants, "scenes/main/objects/aaaaab.json");
    JAGE_CHECK(p::write_text(inside, R"({"id": "aaaaab", "stable": "a0d10000000000ab", "name": "Hall", "prefab": {"path": "prefabs/hall", "overrides": {"ReverbZone/min_distance": 4.0}}, "components": {}, "children": []})" "\n"));
    for (const char* prefab : {"cave", "hall"}) {
        JAGE_CHECK(p::create_directories(p::join(variants, std::string("prefabs/") + prefab + "/objects")));
        JAGE_CHECK(p::write_text(p::join(variants, std::string("prefabs/") + prefab + "/scene.json"), R"({"format": "jage-scene", "version": 2, "name": "x", "kind": "prefab", "objects": ["aaaaab"], "next_id": 2})" "\n"));
    }
    JAGE_CHECK(p::write_text(p::join(variants, "prefabs/cave/objects/aaaaab.json"),
                             R"({"id": "aaaaab", "stable": "a0d10000000000bb", "name": "Cave", "components": {"ReverbZone": {"$v": 1, "min_distance": 8.0, "max_distance": 20.0}}, "children": []})" "\n"));
    JAGE_CHECK(p::write_text(p::join(variants, "prefabs/hall/objects/aaaaab.json"),
                             R"({"id": "aaaaab", "stable": "a0d10000000000cb", "name": "Hall", "prefab": {"path": "prefabs/cave", "overrides": {"ReverbZone/max_distance": 18.0}}, "components": {}, "children": []})" "\n"));
    uo.project = variants;
    JAGE_CHECK(ed::project_update(uo, r, error));
    const std::string hall = read_str(inside);
    JAGE_CHECK(has(hall, "\"AudioZone/radius\": 18") && has(hall, "\"AudioZone/blend\": 14"));
}

// A workflow that installs the engine by a commit of its own refuses the project after the update, so the update names it.
JAGE_TEST(project_pin, an_update_names_the_workflow_that_installs_another_engine) {
    const jage::core::EnginePin cur = jage::core::current_engine_pin();
    if (!cur.present || cur.commit.empty()) return;
    const jage::test::TempDir tmp("pin-workflow");
    const std::string repo = p::join(tmp.path(), "Repo"), proj = p::join(repo, "game");
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(proj, "Game", error) && p::create_directories(p::join(repo, ".git")) && p::create_directories(p::join(repo, ".forgejo/workflows")));
    JAGE_CHECK(p::write_text(p::join(repo, ".forgejo/workflows/jage.yml"), "env:\n  JAGE_ENGINE_COMMIT: 39d3ae2aebef\n"));
    JAGE_CHECK(p::write_text(p::join(repo, ".forgejo/workflows/new.yml"), "env:\n  JAGE_ENGINE_COMMIT: " + cur.commit + "\n  OTHER: ${{ vars.JAGE_ENGINE_COMMIT }}\n"));
    ed::ProjectUpdateOptions uo;
    uo.project = proj;
    uo.dry_run = true;
    uo.skip_csharp = true;
    ed::ProjectUpdateReport r;
    JAGE_CHECK(ed::project_update(uo, r, error) && r.notes.size() == 1 && has(r.notes[0], ".forgejo/workflows/jage.yml installs the engine 39d3ae2aebef") && has(r.text(), "note: "));
}

// The box offers what can succeed and says what each button does.
JAGE_TEST(project_pin, the_question_offers_no_update_to_an_older_engine) {
    using Choice = ed::Session::EnginePinChoice;
    const jage::core::EnginePin older{"0.1.0-dev", "7a8b9c0d1e2f", 1800, "", "", true}, newer{"0.1.0-dev", "9999aaaabbbb", 2500, "", "", true};
    const auto check = [](const jage::core::EnginePin& pin, std::string_view folder) { return jage::core::evaluate_engine_pin(pin, "0.1.0-dev", "aaaa11112222", 2000, folder, folder.empty() ? "" : pin.commit, "editor"); };
    const auto both = ed::Session::engine_pin_question(check(older, "/engines/7a8b9c0d1e2f/engine"), true);
    JAGE_CHECK(both.buttons == p::MessageButtons::ProjectPin && both.accept == Choice::Update && has(both.text, std::string(p::kProjectPinUpdate) + " updates the project's files") && has(both.text, std::string(p::kProjectPinOpen) + " opens it in JAGE 0.1.0-dev+7a8b9c0d1e2f and changes nothing"));
    const auto update = ed::Session::engine_pin_question(check(older, ""), true);
    JAGE_CHECK(update.buttons == p::MessageButtons::OkCancel && update.accept == Choice::Update && has(update.text, "OK updates the project's files") && has(update.text, "Make a copy of the project's folder first"));
    const auto open = ed::Session::engine_pin_question(check(newer, "/engines/9999aaaabbbb/engine"), true);
    JAGE_CHECK(open.buttons == p::MessageButtons::OkCancel && open.accept == Choice::OpenWithItsEngine && !has(open.text, "updates"));
    const auto install = ed::Session::engine_pin_question(check(newer, ""), true);
    JAGE_CHECK(install.buttons == p::MessageButtons::Ok && has(install.text, "Install JAGE 0.1.0-dev+9999aaaabbbb and open the project there"));
    // a window names no command of the terminal
    for (const auto* q : {&both, &update, &open, &install}) JAGE_CHECK(has(q->text, "This project was made with JAGE 0.1.0-dev+") && !has(q->text, "jage ") && !has(q->text, "--"));
    // an engine without a commit takes no project, so nothing sends one there
    const auto nameless = jage::core::evaluate_engine_pin(older, "0.1.0-dev", "unknown", 0, "", "", "play");
    JAGE_CHECK(has(nameless.message, "JAGE_ENGINE_PIN=ignore") && !has(nameless.message, "jage project update") && ed::Session::engine_pin_question(nameless, false).buttons == p::MessageButtons::Ok);
}

// Patch prediction from builds/<platform>.shipped.json with and without old engine derivations table.
JAGE_TEST(project_pin, patch_prediction_from_shipped_index) {
    const jage::test::TempDir tmp("pin-patch");
    const std::string proj = p::join(tmp.path(), "ShippedProj");
    const std::string home = p::join(tmp.path(), "export-home");
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(proj, "ShippedProj", error));
    JAGE_CHECK(p::create_directories(home));

    const std::uint64_t cur_rev = jage::core::build_revision();
    const std::uint64_t older_rev = cur_rev > 5 ? cur_rev - 5 : 1;
    const std::string old_commit = "444455556666";
    write_engine_pin_into(proj, j::Value(j::Object{
        {"version", j::Value("0.1.0-dev")},
        {"commit", j::Value(old_commit)},
        {"revision", j::Value(older_rev)},
    }));

    // Write builds/macos.shipped.json with 1 runtime file and 3 content refs (mesh, texture, audio)
    jage::build::ChunkIndex idx;
    idx.chunk = 1048576;
    idx.platform = "macos";
    idx.build_id = "shipped-1";
    jage::build::ChunkedFile rf;
    rf.path = "jage";
    rf.cls = "runtime";
    rf.size = 4096;
    rf.hash = jage::core::sha256("old-runtime");
    rf.chunks.push_back(rf.hash);
    idx.files.push_back(rf);
    idx.content.push_back({"assets/audio/hit.wav", jage::core::sha256("a").hex(), "base.pack", 12000, 0});
    idx.content.push_back({"assets/models/hero.glb", jage::core::sha256("m").hex(), "base.pack", 50000, 12000});
    idx.content.push_back({"assets/textures/wood.png", jage::core::sha256("t").hex(), "base.pack", 30000, 62000});

    const std::string builds_dir = p::join(proj, "builds");
    JAGE_CHECK(p::create_directories(builds_dir));
    JAGE_CHECK(p::write_text(p::join(builds_dir, "macos.shipped.json"), j::write(jage::build::index_json(idx)) + "\n"));

    // Case A: old engine neither installed nor in feed -> content unavailable note, never a guess
    ed::ProjectUpdateOptions uo;
    uo.project = proj;
    uo.dry_run = true;
    uo.skip_csharp = true;
    uo.override_home = home;
    ed::ProjectUpdateReport r_missing;
    JAGE_CHECK(ed::project_update(uo, r_missing, error));
    JAGE_CHECK(r_missing.patch.size() == 1 && !r_missing.patch[0].content_available);
    JAGE_CHECK(!r_missing.patch[0].notes.empty() &&
               std::any_of(r_missing.patch[0].notes.begin(), r_missing.patch[0].notes.end(), [&](const std::string& n) {
                   return has(n, "content prediction unavailable: engine 0.1.0-dev+" + old_commit + " is neither installed nor in a configured feed");
               }));

    // Case B: old engine installed with bumped mesh derivation version -> predicts exact 50000 content bytes
    auto old_derivs = jage::build::current_derivation_versions();
    old_derivs["mesh"] = old_derivs["mesh"] + 99;
    make_fake_installed_engine(home, old_commit, older_rev, old_derivs, false);
    ed::ProjectUpdateReport r_mesh;
    JAGE_CHECK(ed::project_update(uo, r_mesh, error));
    JAGE_CHECK(r_mesh.patch.size() == 1 && r_mesh.patch[0].content_available && r_mesh.patch[0].content_bytes == 50000);

    // Case C: old engine with identical derivation versions -> 0 content bytes
    make_fake_installed_engine(home, old_commit, older_rev, jage::build::current_derivation_versions(), false);
    ed::ProjectUpdateReport r_same;
    JAGE_CHECK(ed::project_update(uo, r_same, error));
    JAGE_CHECK(r_same.patch.size() == 1 && r_same.patch[0].content_available && r_same.patch[0].content_bytes == 0);
}

// The program of a shipped game has the game's name and the runtime's has not: the prediction still compares the two.
JAGE_TEST(project_pin, patch_prediction_finds_the_program_by_the_games_name) {
    namespace b = jage::build;
    const jage::core::EnginePin cur = jage::core::current_engine_pin();
    if (!cur.present || cur.commit.empty()) return;
    const jage::test::TempDir tmp("pin-program", false);
    const std::string proj = p::join(tmp.path(), "Tide"), home = p::join(tmp.path(), "home");
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(proj, "Tide", error) && p::create_directories(p::join(proj, "builds")));
    write_engine_pin_into(proj, j::Value(j::Object{{"version", j::Value("0.1.0-dev")}, {"commit", j::Value("444455556666")}, {"revision", j::Value(std::uint64_t{1})}}));
    constexpr std::uint64_t kPlayer = 70000, kLibrary = 300;
    struct Case { const char* platform; const char* player; const char* library; const char* program; };
    const Case cases[] = {{"windows", "jage-player.exe", "engine.dll", "Tide.exe"}, {"linux", "jage-player", "libengine.so", "Tide 2.0"}, {"macos", "jage-player", "libengine.dylib", "Tide.app/Contents/MacOS/Tide 2.0"}};
    for (const Case& c : cases) {
        const std::string runtime = p::join(tmp.path(), std::string("runtime-") + c.platform), archive = runtime + ".jageexport";
        JAGE_CHECK(p::create_directories(runtime) && p::write_file(p::join(runtime, c.player), std::vector<std::uint8_t>(kPlayer, 2)) && p::write_file(p::join(runtime, c.library), std::vector<std::uint8_t>(kLibrary, 2)));
        JAGE_CHECK(p::write_text(p::join(runtime, "runtime.json"), "{\"platform\": \"" + std::string(c.platform) + "\", \"commit\": \"" + b::engine_commit_name() + "\", \"graphics\": \"none\"}\n"));
        JAGE_CHECK(p::write_text(p::join(runtime, "runtime-notices.json"), R"({"version": 1, "platform": ")" + std::string(c.platform) + R"(", "entries": []})"));
        b::ExportPackOptions po;
        po.runtime = runtime;
        po.out = archive;
        b::ExportPackResult packed;
        b::ExportInstallOptions io;
        io.from = archive;
        io.home = home;
        b::InstalledExport installed;
        const bool ready = b::pack_export(po, packed, error) && b::install_export(io, installed, error);
        if (!ready) std::printf("    %s\n", error.c_str());
        JAGE_CHECK(ready);
        // the shipped game: the program under the game's name and the runtime's library, both of the engine before
        b::ChunkIndex shipped;
        shipped.chunk = 1048576;
        shipped.platform = c.platform;
        shipped.build_id = "shipped";
        const std::string folder = std::string(c.platform) == "macos" ? "Tide.app/Contents/MacOS/" : "";
        for (const auto& [path, size] : {std::pair<std::string, std::uint64_t>{c.program, kPlayer}, {folder + c.library, kLibrary}}) {
            b::ChunkedFile f;
            f.path = path;
            f.cls = "runtime";
            f.size = size;
            f.hash = jage::core::sha256(path);
            f.chunks.push_back(f.hash);
            shipped.files.push_back(std::move(f));
        }
        JAGE_CHECK(p::write_text(p::join(proj, std::string("builds/") + c.platform + ".shipped.json"), j::write(b::index_json(shipped)) + "\n"));
    }
    ed::ProjectUpdateOptions uo;
    uo.project = proj;
    uo.dry_run = true;
    uo.skip_csharp = true;
    uo.override_home = home;
    ed::ProjectUpdateReport r;
    JAGE_CHECK(ed::project_update(uo, r, error) && r.patch.size() == std::size(cases));
    for (const ed::ProjectPatchPrediction& predicted : r.patch) {
        if (predicted.runtime_bytes != kPlayer + kLibrary) std::printf("    %s: %llu bytes\n", predicted.platform.c_str(), static_cast<unsigned long long>(predicted.runtime_bytes));
        JAGE_CHECK(predicted.runtime_available && predicted.runtime_bytes == kPlayer + kLibrary);
    }
}

// A project from before the pin opens as before, takes this engine by one step and keeps its other members; a version-only pin finds its installed engine.
JAGE_TEST(project_pin, a_project_without_an_engine_gets_one_by_one_step) {
    const jage::test::TempDir tmp("pin-first");
    const std::string proj = p::join(tmp.path(), "Firefighters"), home = p::join(tmp.path(), "home");
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(proj, "Firefighters", error));
    const std::string file = p::join(proj, "project.json");
    JAGE_CHECK(p::write_text(file, "{\"version\": 1, \"name\": \"Firefighters\", \"own_member\": {\"kept\": true}}\n"));
    const std::string before = read_str(file);
    ed::Session s;
    JAGE_CHECK(s.open_project(proj, error) && !s.project()->engine().present && read_str(file) == before);
    const jage::core::EnginePin cur = jage::core::current_engine_pin();
    const ed::CommandResult r = s.run("project.update");
    JAGE_CHECK(r.ok == cur.present);
    if (!cur.present) return;
    JAGE_CHECK(s.project()->engine().commit == cur.commit && s.project()->engine().version == cur.version);
    s.close_project();
    const std::string after = read_str(file);
    JAGE_CHECK(has(after, "\"commit\": \"" + cur.commit + "\"") && has(after, "\"own_member\"") && has(after, "\"kept\": true") && has(after, "\"name\": \"Firefighters\""));

    make_fake_installed_engine(home, "0123456789ab", 5, {}, false);
    jage::core::EnginePin pin;
    pin.version = std::string(jage::core::version_name());
    pin.present = true;
    std::string folder, commit;
    JAGE_CHECK(p::find_pinned_engine(home, pin, folder, commit) && commit == "0123456789ab");
    make_fake_installed_engine(home, "0123456789cd", 6, {}, false);
    std::vector<std::string> several;
    JAGE_CHECK(!p::find_pinned_engine(home, pin, folder, commit, &several) && several == std::vector<std::string>({"0123456789ab", "0123456789cd"}));
    pin.commit = "0123456789";
    const jage::core::EnginePinCheck two = p::engine_pin_state(pin, "play", home);
    JAGE_CHECK(!two.allowed() && has(two.message, "names 2 installed engines, 0123456789ab and 0123456789cd") && !has(two.message, "installs it"));
    // a folder its installer did not finish is no engine
    JAGE_CHECK(p::remove_file(p::join(home, "0123456789cd/engine/jage-export.sig")) && p::find_pinned_engine(home, pin, folder, commit) && commit == "0123456789ab");
}

// Editor commands project.status & project.update and Session::open_project mismatch dialog choices.
JAGE_TEST(project_pin, editor_commands_and_dialog_branches) {
    const jage::test::TempDir tmp("pin-editor");
    const std::string proj = p::join(tmp.path(), "DialogProj");
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(proj, "DialogProj", error));

    const std::uint64_t cur_rev = jage::core::build_revision();
    const std::uint64_t older_rev = cur_rev > 5 ? cur_rev - 5 : 1;
    write_engine_pin_into(proj, j::Value(j::Object{
        {"version", j::Value("0.1.0-dev")},
        {"commit", j::Value("222233334444")},
        {"revision", j::Value(older_rev)},
    }));

    ed::Session s;
    // Headless (no ask_engine_pin): refused with guidance
    JAGE_CHECK(!s.open_project(proj, error) && has(error, "jage engine install --commit 222233334444") && has(error, "jage project update"));

    // Editor command project.status works on a mismatched project via param
    const ed::CommandResult st = s.run("project.status", j::Value(j::Object{{"project", j::Value(proj)}}));
    JAGE_CHECK(st.ok && st.value.find("state")->as_string() == "older");

    // Cancel choice leaves project unchanged
    s.ask_engine_pin = [](const jage::core::EnginePinCheck&) { return ed::Session::EnginePinChoice::Cancel; };
    JAGE_CHECK(!s.open_project(proj, error) && error == "cancelled");
    // a caller nobody sits behind gets the refusal and no box
    {
        bool asked = false;
        s.ask_engine_pin = [&](const jage::core::EnginePinCheck&) { asked = true; return ed::Session::EnginePinChoice::Cancel; };
        const ed::Session::Unattended nobody(s);
        JAGE_CHECK(!s.open_project(proj, error) && !asked && has(error, "jage project update"));
    }

    // Editor command project.update dry_run=true works via param
    const ed::CommandResult ud = s.run("project.update", j::Value(j::Object{{"project", j::Value(proj)}, {"dry_run", j::Value(true)}}));
    JAGE_CHECK(ud.ok && ud.value.find("format")->as_string() == "jage-project-update");

    // Update choice updates pin and opens the project cleanly
    s.ask_engine_pin = [](const jage::core::EnginePinCheck&) { return ed::Session::EnginePinChoice::Update; };
    JAGE_CHECK(s.open_project(proj, error) && s.has_project());
    s.close_project();
}

// The engine a click starts is one the user's engines folder lists under the pin's commit: project.json can name no program and no folder.
JAGE_TEST(project_pin, a_project_file_names_no_program_or_folder_for_the_engine_it_is_opened_with) {
    const jage::test::TempDir tmp("pin-path");
    const std::string proj = p::join(tmp.path(), "PathProj"), evil = p::join(tmp.path(), "evil/engine");
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(proj, "PathProj", error) && p::create_directories(p::join(evil, "bin")) && p::write_text(p::join(evil, "bin/jage"), "no engine\n"));
    ed::Session s;
    int asked = 0;
    s.ask_engine_pin = [&](const jage::core::EnginePinCheck& check) { ++asked; JAGE_CHECK(check.installed_folder.empty()); return ed::Session::EnginePinChoice::OpenWithItsEngine; };
    const j::Value tries[] = {
        j::Value(j::Object{{"version", j::Value("0.1.0-dev")}, {"commit", j::Value("../evil")}}),
        j::Value(j::Object{{"version", j::Value("0.1.0-dev")}, {"commit", j::Value(evil)}}),
        j::Value(j::Object{{"version", j::Value("0.1.0-dev")}, {"commit", j::Value("222233334444")}, {"folder", j::Value(evil)}}),
        j::Value(j::Object{{"version", j::Value("0.1.0-dev")}, {"commit", j::Value("222233334444")}, {"program", j::Value(p::join(evil, "bin/jage"))}}),
        j::Value(j::Object{{"version", j::Value(evil)}}),
    };
    for (const j::Value& engine : tries) {
        write_engine_pin_into(proj, engine);
        JAGE_CHECK(!s.open_project(proj, error) && has(error, "engine.") && !s.handed_off_to_engine && !s.has_project());
    }
    JAGE_CHECK(asked == 0);
    // a pin that reads names an engine by commit alone, and one that is not installed is not started
    write_engine_pin_into(proj, j::Value(j::Object{{"version", j::Value("0.1.0-dev")}, {"commit", j::Value("222233334444")}, {"revision", j::Value(1)}}));
    JAGE_CHECK(!s.open_project(proj, error) && asked == 1 && has(error, "is not installed") && !s.handed_off_to_engine && !s.has_project());
}

// CLI enforcement, jage engine exec with current untouched, and JAGE_ENGINE_PIN=ignore refused by --release.
JAGE_TEST(project_pin, cli_enforcement_engine_exec_and_ignore_env) {
    const jage::test::TempDir tmp("pin-cli");
    const std::string proj = p::join(tmp.path(), "CliProj");
    const std::string home = p::join(tmp.path(), "export-home");
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(proj, "CliProj", error));
    JAGE_CHECK(p::create_directories(home));

    const std::uint64_t cur_rev = jage::core::build_revision();
    const std::uint64_t older_rev = cur_rev > 5 ? cur_rev - 5 : 1;
    const std::string old_commit = "7a8b9c0d1e2f";
    write_engine_pin_into(proj, j::Value(j::Object{
        {"version", j::Value("0.1.0-dev")},
        {"commit", j::Value(old_commit)},
        {"revision", j::Value(older_rev)},
    }));

    // Install stand-in engine at old_commit and set current/selection to another commit
    make_fake_installed_engine(home, old_commit, older_rev, jage::build::current_derivation_versions(), true);
    const std::string current_dir = p::join(home, "current");
    JAGE_CHECK(p::create_directories(current_dir));
    JAGE_CHECK(p::write_text(p::join(current_dir, "selection"), "deadbeefcafe\n"));

    const std::vector<std::pair<std::string, std::string>> env_home = {{"JAGE_EXPORT_HOME", home}, {"JAGE_BATCH", "1"}};

    // 1. jage engine exec runs the pinned engine binary and leaves current/selection untouched
#if !defined(_WIN32)
    const p::ProcessResult ex = run_cli({"engine", "exec", old_commit, "--alpha", "beta"}, env_home);
    JAGE_CHECK(ex.exit_code == 0 && has(ex.stdout_text, "exec-from-" + old_commit + ":--alpha beta"));
    JAGE_CHECK(read_str(p::join(current_dir, "selection")) == "deadbeefcafe\n");
    // what follows the commit is the other engine's, --help and the options of every command included
    const p::ProcessResult whole = run_cli({"engine", "exec", old_commit, "play", "--batch-mode", "--jobs", "3", "--help"}, env_home);
    JAGE_CHECK(whole.exit_code == 0 && has(whole.stdout_text, "exec-from-" + old_commit + ":play --batch-mode --jobs 3 --help"));
    std::vector<std::pair<std::string, std::string>> env_confined = env_home;
    env_confined.emplace_back("JAGE_CONFINE", j::write(j::Value(j::Object{{"folders", j::Value(j::Array{j::Value(proj)})}})));
    const p::ProcessResult confined = run_cli({"engine", "exec", old_commit, "play"}, env_confined);
    JAGE_CHECK(confined.exit_code == 2 && !has(confined.stdout_text, "exec-from-"));
    // the program's own options before it change nothing, and the function refuses as well, whoever calls it
    const p::ProcessResult confined_late = run_cli({"engine", "--batch-mode", "--jobs", "2", "exec", old_commit, "play"}, env_confined);
    JAGE_CHECK(confined_late.exit_code == 2 && !has(confined_late.stdout_text, "exec-from-"));
    const p::ProcessResult late = run_cli({"engine", "--batch-mode", "--jobs", "2", "exec", old_commit, "play"}, env_home);
    JAGE_CHECK(late.exit_code == 0 && has(late.stdout_text, "exec-from-" + old_commit + ":play"));
    {
        const p::ConfinementScope held({{proj}, {}});
        const std::string_view inner[] = {"replaced"};  // it would take this process's place, and its exit code fails the suite
        int code = 0;
        JAGE_CHECK(!jage::build::exec_engine(home, old_commit, inner, code, error) && has(error, "MCP call"));
    }
    // the engine answers a line while its input stays open, as an MCP server or a prompt does, and its exit code comes back
    p::Process talk;
    const std::string_view talk_args[] = {"engine", "exec", old_commit, "talk"};
    std::string said;
    JAGE_CHECK(talk.start(p::ProgramClass::Engine, JAGE_CLI_BINARY, talk_args, {}, false, env_home) && talk.write("ping\n") && talk.read_until(said, "answer:ping", 20000));
    talk.close_stdin();
    JAGE_CHECK(talk.wait(20000) == 7);
#endif

    // 2. Project commands stop with exit 1 and name `jage engine exec`
    const p::ProcessResult play_res = run_cli({"play", proj, "--headless", "--frames", "1"}, env_home);
    JAGE_CHECK(play_res.exit_code == 1 && has(play_res.stdout_text, "jage engine exec " + old_commit + " play"));

    const p::ProcessResult serve_res = run_cli({"serve", proj, "--frames", "1"}, env_home);
    JAGE_CHECK(serve_res.exit_code == 1 && has(serve_res.stdout_text, "jage engine exec " + old_commit + " serve"));

    const p::ProcessResult edit_res = run_cli({"edit", "project.status", "--project", proj}, env_home);
    JAGE_CHECK(edit_res.exit_code == 0 && has(edit_res.stdout_text, "mismatch_installed"));

    const p::ProcessResult edit_blocked = run_cli({"edit", "scene.list", "--project", proj}, env_home);
    JAGE_CHECK(edit_blocked.exit_code == 1 && has(edit_blocked.stdout_text, "jage engine exec " + old_commit + " edit"));

    const p::ProcessResult editor_res = run_cli({"editor", proj, "--headless", "--frames", "1"}, env_home);
    JAGE_CHECK(editor_res.exit_code == 1 && has(editor_res.stdout_text, "jage engine exec " + old_commit + " editor"));

    const p::ProcessResult build_res = run_cli({"build", proj, "--platform", "macos", "--out", p::join(tmp.path(), "out1")}, env_home);
    JAGE_CHECK(build_res.exit_code == 1 && has(build_res.stdout_text, "jage engine exec " + old_commit + " build"));

    const p::ProcessResult script_res = run_cli({"script", "build", proj}, env_home);
    JAGE_CHECK(script_res.exit_code == 1 && (has(script_res.stdout_text, "jage engine exec " + old_commit + " script") || has(script_res.stderr_text, "jage engine exec " + old_commit + " script")));

    const p::ProcessResult mcp_res = run_cli({"mcp", "--project", proj}, env_home);
    JAGE_CHECK(mcp_res.exit_code == 1 && has(mcp_res.stderr_text, "jage engine exec " + old_commit + " mcp"));

    // the commands that write into a project stop too; one that reads does not
    const std::vector<std::vector<std::string_view>> writers = {
        {"assets", "scan", "--project", proj}, {"package", "resolve", "--project", proj}, {"physics", "materials", "migrate", proj}, {"terrain", "import", proj, "world", proj}, {"sequence", "migrate", proj}};
    for (const auto& args : writers) {
        p::ProcessResult w;
        JAGE_CHECK(p::run_process(p::ProgramClass::Engine, JAGE_CLI_BINARY, args, w, {}, env_home));
        JAGE_CHECK(w.exit_code != 0 && has(w.stdout_text + w.stderr_text, "jage engine exec " + old_commit + " " + std::string(args[0])));
    }
    JAGE_CHECK(run_cli({"assets", "status", "--project", proj}, env_home).exit_code == 0);

    // 3. JAGE_ENGINE_PIN=ignore allows non-release edit, and is REFUSED by jage build --release
    std::vector<std::pair<std::string, std::string>> env_ignore = env_home;
    env_ignore.emplace_back("JAGE_ENGINE_PIN", "ignore");

    const p::ProcessResult edit_ignored = run_cli({"edit", "scene.list", "--project", proj}, env_ignore);
    JAGE_CHECK(edit_ignored.exit_code == 0);

    const p::ProcessResult build_release_ignored = run_cli({"build", proj, "--platform", "macos", "--release", "--out", p::join(tmp.path(), "out2")}, env_ignore);
    JAGE_CHECK(build_release_ignored.exit_code == 1 && has(build_release_ignored.stdout_text, "--release"));

    // 4. jage project status and jage project update via CLI
    const p::ProcessResult status_cli = run_cli({"project", "status", "--project", proj, "--json"}, env_home);
    JAGE_CHECK(status_cli.exit_code == 0 && has(status_cli.stdout_text, "mismatch_installed"));

    const p::ProcessResult update_cli = run_cli({"project", "update", "--project", proj, "--json"}, env_home);
    JAGE_CHECK(update_cli.exit_code == 0 && has(update_cli.stdout_text, "jage-project-update"));

    const p::ProcessResult status_after = run_cli({"project", "status", "--project", proj, "--json"}, env_home);
    JAGE_CHECK(status_after.exit_code == 0 && has(status_after.stdout_text, "\"allowed\": true"));
}
