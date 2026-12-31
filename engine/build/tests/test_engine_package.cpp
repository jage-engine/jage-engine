// Engine packages (manual 01, "Engine packages"): pack, install side by side, use, verify, remove, every refusal. The installs are stand-ins the test writes.
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <span>
#include <string>
#include <vector>

#include "package_internal.hpp"
#include "jage/build/build.hpp"
#include "jage/build/engine_app.hpp"
#include "jage/build/export_install.hpp"
#include "jage/build/export_package.hpp"
#include "jage/build/feed.hpp"
#include "jage/build/zip.hpp"
#include "jage/core/sha256.hpp"
#include "jage/core/version.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/operations.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/test/test.hpp"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace b = jage::build;
namespace p = jage::platform;

namespace {

bool has(const std::string& text, std::string_view part) { return text.find(part) != std::string::npos; }

#if defined(_WIN32)
const std::string kExe = ".exe";
#else
const std::string kExe;
#endif

// the launcher a shell finds in <home>/current/bin
std::string launcher_of(const std::string& home) { return p::join(home, "current/bin/jage" + kExe); }

bool put_program(const char* from, const std::string& to) {
    std::vector<std::uint8_t> bytes;
    return p::read_file(from, bytes) && p::create_directories(p::parent_path(to)) && p::write_file(to, bytes) && p::set_executable(to);
}

std::string dev_seed(std::string_view access) { return jage::core::sha256("JAGE development export package key of the " + std::string(access) + " class; published in the engine source").hex(); }

std::vector<std::uint8_t> bytes_of(const std::string& path) {
    std::vector<std::uint8_t> out;
    JAGE_CHECK(p::read_file(path, out));
    return out;
}

// what cmake --install writes, in small: the binary, the identity, a runtime, the SDK with its dot files
std::string make_install(const std::string& dir, const std::string& commit, const std::string& system = std::string(jage::core::build_platform())) {
    (void)p::remove_directory(dir);
    const std::string platform_name = system.substr(0, system.find('-'));
    JAGE_CHECK(p::create_directories(p::join(dir, "bin")) && p::create_directories(p::join(dir, "share/jage/templates/game")) && p::create_directories(p::join(dir, "player/runtime")));
    JAGE_CHECK(p::create_directories(p::join(dir, "dotnet/sdk/10.0.401")));
    JAGE_CHECK(p::write_text(p::join(dir, "bin/jage"), std::string(90000, 's') + commit) && p::set_executable(p::join(dir, "bin/jage")));
    JAGE_CHECK(put_program(JAGE_LAUNCHER, p::join(dir, "bin/jage-launcher" + kExe)));
    JAGE_CHECK(p::write_text(p::join(dir, std::string(b::kEngineIdentity)), R"({"format": "jage-engine", "version": ")" + b::engine_version_name() + R"(", "commit": ")" + commit + R"(", "platform": ")" + platform_name +
                                                                             R"(", "system": ")" + system + R"(", "profile": "editor")" +
                                                                             (commit.find("-m") == commit.npos ? "" : R"(, "modules": [{"name": "sea", "version": "1.0.0", "commit": "aaaaaaaaaaaa"}])") + "}\n"));
    JAGE_CHECK(p::write_text(p::join(dir, "share/jage/templates/game/project.json"), "{\"name\": \"Game\"}\n"));
    JAGE_CHECK(p::write_text(p::join(dir, "player/runtime/runtime.json"), "{\"platform\": \"" + platform_name + "\", \"commit\": \"" + commit + "\", \"graphics\": \"metal\"}\n"));
    JAGE_CHECK(p::write_text(p::join(dir, "dotnet/dotnet"), std::string(40000, 'd')) && p::set_executable(p::join(dir, "dotnet/dotnet")));
    JAGE_CHECK(p::write_text(p::join(dir, "dotnet/sdk/10.0.401/.version"), "10.0.401\n"));
    return dir;
}

std::string pack_error(const b::EnginePackOptions& o) {
    b::ExportPackResult r;
    std::string error;
    JAGE_CHECK(!b::pack_engine(o, r, error));
    return error;
}

std::string install_error(const std::string& from, const std::string& home, const std::vector<std::string>& components = {}) {
    b::EngineInstallOptions o;
    o.from = from;
    o.home = home;
    o.components = components;
    b::InstalledEngine x;
    std::string error;
    JAGE_CHECK(!b::install_engine(o, x, error));
    return error;
}

struct DirGuard {
    std::string dir;
    explicit DirGuard(std::string d) : dir(std::move(d)) { (void)p::remove_directory(dir); }
    ~DirGuard() { (void)p::remove_directory(dir); }
    DirGuard(const DirGuard&) = delete;
    DirGuard& operator=(const DirGuard&) = delete;
};

bool check_step(bool ok, const std::string& error = {}) {
    if (!ok && !error.empty()) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(ok);
    return ok;
}

// the archive's entries, changed by `change`, written as another archive; returns false without running `change` when reading fails
bool rezip(const std::string& from, const std::string& to, const std::function<void(std::vector<b::ZipEntry>&)>& change) {
    auto tree = std::make_shared<b::ZipTree>();
    std::string error;
    if (!check_step(tree->open(from, "", error), error)) return false;
    std::vector<b::ZipEntry> entries;
    for (const std::string& n : tree->names()) {
        b::ZipEntry e{n, {}, n != b::kArchiveNames.manifest && n != b::kArchiveNames.signature};
        if (!check_step(tree->read(n, e.data), "cannot read " + n + " from " + from)) return false;
        entries.push_back(std::move(e));
    }
    tree.reset();
    change(entries);
    std::vector<std::uint8_t> zip;
    return check_step(b::write_zip(entries, zip, error) && p::write_file(to, zip), error);
}

b::ZipEntry* find_entry(std::vector<b::ZipEntry>& entries, std::string_view name) {
    for (b::ZipEntry& e : entries) if (e.name == name) return &e;
    JAGE_CHECK(false);
    return nullptr;
}

void resign(std::vector<b::ZipEntry>& entries, std::string_view from, std::string_view to) {
    b::ZipEntry* m = find_entry(entries, b::kArchiveNames.manifest);
    b::ZipEntry* sig_entry = find_entry(entries, b::kArchiveNames.signature);
    if (m == nullptr || sig_entry == nullptr) return;
    std::string text(m->data.begin(), m->data.end());
    const std::size_t at = text.find(from);
    JAGE_CHECK(at != std::string::npos);
    if (at != std::string::npos) text.replace(at, from.size(), to);
    m->data.assign(text.begin(), text.end());
    b::SigningKey key;
    if (!check_step(b::SigningKey::from_hex(dev_seed("public"), key))) return;
    const std::size_t named = text.find("\"class\": \"");
    const std::string access = named == std::string::npos ? std::string() : text.substr(named + 10, text.find('"', named + 10) - named - 10);
    const std::string sig = key.sign_hex(m->data) + " " + access + "\n";
    sig_entry->data.assign(sig.begin(), sig.end());
}

std::string current_of(const std::string& home) {
    std::string folder, error;
    return b::current_engine_folder(home, folder, error) && !folder.empty() ? p::resolved_path(folder) : std::string();
}

#if !defined(_WIN32)
std::atomic<int> resolve_faults{0};
// every thread's first attempt of each resolution answers as macOS 26 does at the instant of a switch
bool first_attempt_misses() {
    static thread_local unsigned attempt = 0;
    if ((attempt++ & 1u) != 0) return false;
    resolve_faults.fetch_add(1);
    return true;
}
#endif

}  // namespace

// a release built on a rented machine signs its package with a key made for that build, whose public half the engine carries
JAGE_TEST(engine_package, the_key_of_one_build_verifies_that_engines_own_manifest_and_nothing_else) {
    const jage::test::TempDir work("engine-build-key", false);
    b::EnginePackOptions po;
    po.root = make_install(p::join(work.path(), "install"), "a1b2c3d4e5f6");
    po.out = p::join(work.path(), "engine.jageexport");
    po.signing_key = dev_seed("public");
    b::ExportPackResult packed;
    std::string error, signing;
    if (!check_step(b::pack_engine(po, packed, error), error)) return;
    b::ZipTree tree;
    std::vector<std::uint8_t> bytes;
    if (!check_step(tree.open(po.out, "", error) && tree.read(b::kArchiveNames.manifest, bytes), error)) return;
    const std::string text(bytes.begin(), bytes.end());
    b::SigningKey own, other;
    if (!check_step(b::SigningKey::from_hex(std::string(64, '1'), own) && b::SigningKey::from_hex(std::string(64, '2'), other))) return;
    const std::string sig = b::detail::signature_text(own, bytes, "public");
    b::ExportManifest m;
    JAGE_CHECK(b::detail::read_own_manifest(own.public_hex(), "a1b2c3d4e5f6", text, sig, m, signing) && signing == "build" && m.engine_commit == "a1b2c3d4e5f6" && !m.files.empty());
    // an engine without such a key, another key, another engine, another class and a changed manifest
    JAGE_CHECK(b::engine_build_key().empty() && !b::detail::read_own_manifest(b::engine_build_key(), "a1b2c3d4e5f6", text, sig, m, signing));
    JAGE_CHECK(!b::detail::read_own_manifest(other.public_hex(), "a1b2c3d4e5f6", text, sig, m, signing));
    JAGE_CHECK(!b::detail::read_own_manifest(own.public_hex(), "0f9e8d7c6b5a", text, sig, m, signing));
    JAGE_CHECK(!b::detail::read_own_manifest(own.public_hex(), "a1b2c3d4e5f6", text, b::detail::signature_text(own, bytes, "licensed"), m, signing));
    JAGE_CHECK(!b::detail::read_own_manifest(own.public_hex(), "a1b2c3d4e5f6", text + " ", sig, m, signing) && m.files.empty());
}

JAGE_TEST(engine_package, an_installed_engine_packs_to_the_same_bytes_installs_beside_another_commit_and_use_switches_between_them) {
    const jage::test::TempDir dir_tmp_1("engine-package", false);
    const std::string& dir = dir_tmp_1.path();
    DirGuard cleanup(dir);
    const std::string first = make_install(p::join(dir, "first"), "a1b2c3d4e5f6"), second = make_install(p::join(dir, "second"), "0f9e8d7c6b5a");
    const std::string home = p::join(dir, "home");
    b::EnginePackOptions po;
    po.root = first;
    po.out = p::join(dir, "a/engine.jageexport");
    po.signing_key = dev_seed("public");
    b::ExportPackResult one, two;
    std::string error;
    if (!check_step(b::pack_engine(po, one, error), error)) return;
    // the manifest: kind engine, the identity's commit and system, its components, the SDK's dot file, the execute bits
    const b::ExportManifest& m = one.manifest;
    JAGE_CHECK(m.kind == "engine" && m.engine_commit == "a1b2c3d4e5f6" && m.system == jage::core::build_platform() && m.compatible_from.empty() && m.graphics == "metal");
    JAGE_CHECK((m.components == std::vector<std::string>{"dotnet", "engine", "player"}) && (m.hosts == std::vector<std::string>{b::host_platform()}) && one.signing == "development");
    std::vector<std::string> paths;
    for (const b::ExportFile& f : m.files) paths.push_back(f.path + ":" + f.component + (f.executable ? ":x" : ""));
    const std::string x = b::host_platform() == "windows" ? "" : ":x";
    JAGE_CHECK((paths == std::vector<std::string>{"engine/bin/jage:engine" + x, "engine/bin/jage-launcher" + kExe + ":engine" + x, "engine/dotnet/dotnet:dotnet" + x, "engine/dotnet/sdk/10.0.401/.version:dotnet", "engine/player/runtime/runtime.json:player",
                                                  "engine/share/jage/engine.json:engine", "engine/share/jage/templates/game/project.json:engine"}));
    // packed twice, the same bytes
    po.out = p::join(dir, "b/engine.jageexport");
    if (!check_step(b::pack_engine(po, two, error), error)) return;
    JAGE_CHECK(bytes_of(one.archive) == bytes_of(two.archive));

    // installed: below the home by commit, the manifest at its root, the execute bits kept, made current as the first engine
    b::EngineInstallOptions io;
    io.from = one.archive;
    io.home = home;
    b::InstalledEngine a;
    if (!check_step(b::install_engine(io, a, error), error)) return;
    JAGE_CHECK(a.folder == p::join(p::join(home, "a1b2c3d4e5f6"), "engine") && a.current && !a.running);
    JAGE_CHECK(bytes_of(p::join(a.folder, "bin/jage")) == bytes_of(p::join(first, "bin/jage")) && p::exists(p::join(a.folder, std::string(b::kArchiveNames.manifest))));
    JAGE_CHECK(p::exists(p::join(a.folder, "dotnet/sdk/10.0.401/.version")) && (b::host_platform() == "windows" || p::is_executable(p::join(a.folder, "bin/jage"))));
    JAGE_CHECK(current_of(home) == p::resolved_path(a.folder) && p::exists(launcher_of(home)) && bytes_of(launcher_of(home)) == bytes_of(JAGE_LAUNCHER));
    // a second commit beside it from a feed: the current engine stays until use switches
    b::EnginePackOptions feed_pack = po;
    feed_pack.out.clear();
    feed_pack.feed = p::join(dir, "feed");
    feed_pack.root = second;
    if (!check_step(b::pack_engine(feed_pack, two, error), error)) return;
    JAGE_CHECK(p::file_name(two.archive) == "engine-" + std::string(jage::core::build_platform()) + "-" + b::engine_version_name() + "+0f9e8d7c6b5a.jageexport");
    io.from = feed_pack.feed;
    b::InstalledEngine c;
    if (!check_step(b::install_engine(io, c, error), error)) return;
    JAGE_CHECK(c.manifest.engine_commit == "0f9e8d7c6b5a" && !c.current && current_of(home) == p::resolved_path(a.folder));
    std::vector<b::InstalledEngine> list;
    std::vector<std::string> problems;
    if (!check_step(b::list_engines(home, list, problems, error) && list.size() == 2, error)) return;
    JAGE_CHECK(problems.empty() && list[0].manifest.engine_commit == "0f9e8d7c6b5a" && !list[0].current && list[1].current && (list[1].components == std::vector<std::string>{"dotnet", "engine", "player"}));
    b::InstalledEngine used;
    JAGE_CHECK(b::use_engine(home, "0f9e", used, error) && used.current && current_of(home) == p::resolved_path(c.folder));
    JAGE_CHECK(b::use_engine(home, "a1b2c3d4e5f6", used, error) && current_of(home) == p::resolved_path(a.folder));
    JAGE_CHECK(!b::use_engine(home, "ffff", used, error) && has(error, "no engine of commit ffff is installed"));
    // the feed: the newest engine for this system, or the one a commit names; --keep 1 leaves one
    feed_pack.root = first;
    if (!check_step(b::pack_engine(feed_pack, two, error), error)) return;
    std::vector<b::FeedEntry> feed;
    const auto full_packages = [&] { return std::count_if(feed.begin(), feed.end(), [](const b::FeedEntry& e) { return e.kind == "engine" && e.part.empty() && e.platform == jage::core::build_platform(); }); };
    if (!check_step(b::read_feed(feed_pack.feed, feed, error) && full_packages() == 2, error)) return;
    io.commit = "0f9e8d";
    JAGE_CHECK(b::install_engine(io, c, error) && c.manifest.engine_commit == "0f9e8d7c6b5a");
    io.commit = "ab";
    JAGE_CHECK(!b::install_engine(io, c, error) && has(error, "has no engine package for " + std::string(jage::core::build_platform()) + " of commit ab"));
    // a pin of the full commit names the 12 digits the index and the home carry; another full commit does not
    io.commit = "0f9e8d7c6b5a0123456789abcdef0123456789ab";
    JAGE_CHECK(b::install_engine(io, c, error) && c.manifest.engine_commit == "0f9e8d7c6b5a" && b::use_engine(home, io.commit, used, error) && used.manifest.engine_commit == "0f9e8d7c6b5a");
    io.commit = "0f9e8d7c6b5b0123456789abcdef0123456789ab";
    JAGE_CHECK(!b::install_engine(io, c, error) && has(error, "of commit 0f9e8d7c6b5b0123456789abcdef0123456789ab") && !b::use_engine(home, io.commit, used, error));
    // a longer pin is lower-case hex of at most 40 digits
    JAGE_CHECK(!b::use_engine(home, "0f9e8d7c6b5azz", used, error) && !b::use_engine(home, "0f9e8d7c6b5a0123456789abcdef0123456789ab0", used, error));
    JAGE_CHECK(b::use_engine(home, "a1b2c3d4e5f6", used, error) && current_of(home) == p::resolved_path(a.folder));
    io.commit.clear();
    feed_pack.keep = 1;
    feed_pack.root = second;
    const bool released = b::engine_version_name().find('-') == std::string::npos;  // a feed keeps every release, and an engine built on a release tag packs one
    if (!check_step(b::pack_engine(feed_pack, two, error) && b::read_feed(feed_pack.feed, feed, error) && full_packages() == (released ? 2 : 1), error)) return;
    JAGE_CHECK(released || std::all_of(feed.begin(), feed.end(), [](const b::FeedEntry& e) { return e.engine_commit == "0f9e8d7c6b5a"; }));

    // removed: the current one takes its selection with it, the launcher stays
    bool was_current = false;
    JAGE_CHECK(b::remove_engine(home, "a1b2", was_current, error) && was_current && !p::exists(a.folder) && current_of(home).empty() && !p::exists(p::join(home, "current/selected")));
    JAGE_CHECK(p::exists(launcher_of(home)));
    JAGE_CHECK(b::remove_engine(home, "0f9e", was_current, error) && !was_current && b::list_engines(home, list, problems, error) && list.empty());
}

// A home deep enough that the SDK's files pass 260 characters: install, use (the selection and the launcher) and remove work there, Windows included.
JAGE_TEST(engine_package, a_commit_finds_the_engine_without_modules_and_its_whole_name_the_one_with_them) {
    const jage::test::TempDir dir_tmp_1("engine-package-modules", false);
    const std::string& dir = dir_tmp_1.path();
    DirGuard cleanup(dir);
    const std::string plain = "a1b2c3d4e5f6", modules = plain + "-m0123456789ab", full = plain + "0123456789abcdef0123456789ab", home = p::join(dir, "home"), feed = p::join(dir, "feed");
    b::EnginePackOptions po;
    po.feed = feed;
    po.signing_key = dev_seed("public");
    std::string error;
    b::EngineInstallOptions io;
    io.from = feed;
    io.home = home;
    b::InstalledEngine x;
    bool was_current = false;
    // each alone in feed and home is not found by the other's name
    for (const std::string& only : {plain, modules}) {
        b::ExportPackResult packed;
        (void)p::remove_directory(feed);
        po.root = make_install(p::join(dir, only), only);
        const std::string& other = only == plain ? modules : plain;
        if (!check_step(b::pack_engine(po, packed, error), error)) return;
        for (const std::string& pin : {other, other.substr(0, other == plain ? 8 : 18), other == plain ? full : full + "-m0123456789ab"}) {
            io.commit = pin;
            JAGE_CHECK(!b::install_engine(io, x, error) && has(error, "of commit " + pin));
        }
        io.commit = only;
        if (!check_step(b::install_engine(io, x, error) && x.manifest.engine_commit == only, error)) return;
        JAGE_CHECK(!b::use_engine(home, other, x, error) && !b::remove_engine(home, other.substr(0, other == plain ? 8 : 18), was_current, error));
        JAGE_CHECK(b::remove_engine(home, only, was_current, error));
    }
    // both side by side: each name takes its own, and a shortened commit that both begin with is refused with both
    b::ExportPackResult packed;
    po.root = p::join(dir, plain);
    if (!check_step(b::pack_engine(po, packed, error), error)) return;
    const std::pair<std::string, std::string> pins[] = {{plain, plain}, {full, plain}, {modules.substr(0, 18), modules}, {full + "-m0123456789ab", modules}};
    for (const auto& [pin, named] : pins) {
        io.commit = pin;
        JAGE_CHECK(b::install_engine(io, x, error) && x.manifest.engine_commit == named);
    }
    for (const auto& [pin, named] : pins) JAGE_CHECK(b::use_engine(home, pin, x, error) && x.manifest.engine_commit == named);
    io.commit = plain.substr(0, 8);
    const std::string both = "engines: " + plain + " and " + modules;
    JAGE_CHECK(!b::install_engine(io, x, error) && has(error, both));
    JAGE_CHECK(!b::use_engine(home, io.commit, x, error) && has(error, both) && !b::remove_engine(home, io.commit, was_current, error) && has(error, both));
    // the engine with modules is current and the feed's newer one has none: no update
    b::EngineUpdateOptions uo;
    uo.home = home;
    uo.sources.push_back(b::FeedSource{"night", feed, {}, {}});
    b::EngineUpdateResult updated;
    if (!check_step(b::update_engine(uo, updated, error), error)) return;
    JAGE_CHECK(!updated.updated && current_of(home) == p::resolved_path(p::join(p::join(home, modules), "engine")));
    JAGE_CHECK(b::remove_engine(home, plain, was_current, error) && !was_current && b::use_engine(home, modules, x, error));
}

JAGE_TEST(engine_package, an_engine_installs_is_used_and_removed_below_a_home_path_beyond_260_characters) {
    const jage::test::TempDir dir_tmp_2("engine-long-home", false);
    const std::string& dir = dir_tmp_2.path();
    DirGuard cleanup(dir);
    std::string home = dir;
    for (int i = 0; i < 5; ++i) home = p::join(home, "a-home-folder-name-of-fifty-characters-for-max-path-" + std::to_string(i));
    b::EnginePackOptions po;
    po.root = make_install(p::join(dir, "first"), "a1b2c3d4e5f6");
    po.out = p::join(dir, "a.jageexport");
    po.signing_key = dev_seed("public");
    b::ExportPackResult one, two;
    std::string error;
    if (!check_step(b::pack_engine(po, one, error), error)) return;
    po.root = make_install(p::join(dir, "second"), "0f9e8d7c6b5a");
    po.out = p::join(dir, "b.jageexport");
    if (!check_step(b::pack_engine(po, two, error), error)) return;
    b::EngineInstallOptions io;
    io.from = one.archive;
    io.home = home;
    b::InstalledEngine a, c, used;
    if (!check_step(b::install_engine(io, a, error), error)) return;
    JAGE_CHECK(a.current && p::join(a.folder, "dotnet/sdk/10.0.401/.version").size() > 300 && p::exists(p::join(a.folder, "dotnet/sdk/10.0.401/.version")));
    io.from = two.archive;
    if (!check_step(b::install_engine(io, c, error), error)) return;
    JAGE_CHECK(!c.current);
    JAGE_CHECK(b::use_engine(home, "0f9e", used, error) && current_of(home) == p::resolved_path(c.folder) && p::exists(launcher_of(home)));
    bool was_current = false;
    JAGE_CHECK(b::remove_engine(home, "0f9e", was_current, error) && was_current && !p::exists(c.folder) && current_of(home).empty());
    JAGE_CHECK(b::remove_engine(home, "a1b2", was_current, error) && !was_current && !p::exists(a.folder));
    JAGE_CHECK(p::remove_directory(dir) && !p::exists(dir));
}

JAGE_TEST(engine_package, a_changed_or_added_file_a_foreign_key_another_system_or_kind_and_a_build_tree_are_refused_and_verify_names_each_file) {
    const jage::test::TempDir dir_tmp_3("engine-refusals", false);
    const std::string& dir = dir_tmp_3.path();
    DirGuard cleanup(dir);
    const std::string install = make_install(p::join(dir, "install"), "a1b2c3d4e5f6"), home = p::join(dir, "home");
    b::EnginePackOptions po;
    po.root = install;
    po.out = p::join(dir, "good.jageexport");
    po.signing_key = dev_seed("public");
    b::ExportPackResult good;
    std::string error;
    if (!check_step(b::pack_engine(po, good, error), error)) return;
    const std::string bad = p::join(dir, "bad.jageexport");
    // at pack: a build tree, a folder without the identity, an engine built outside a checkout, a vendor class
    JAGE_CHECK(p::create_directories(p::join(dir, "tree")) && p::write_text(p::join(dir, "tree/CMakeCache.txt"), "CMAKE_BUILD_TYPE:STRING=RelWithDebInfo\n"));
    b::EnginePackOptions o = po;
    o.root = p::join(dir, "tree");
    JAGE_CHECK(has(pack_error(o), "is a build tree: pack the folder cmake --install writes"));
    o.root = p::join(dir, "nothing");
    JAGE_CHECK(p::create_directories(o.root) && has(pack_error(o), "is no installed engine: it holds no share/jage/engine.json"));
    o.root = make_install(p::join(dir, "unknown"), "unknown");
    JAGE_CHECK(has(pack_error(o), "names no commit (unknown, built outside a checkout)"));
    o.root = install;
    o.access = "nda:acme";
    JAGE_CHECK(has(pack_error(o), "an engine package is of the class public or licensed"));
    // at install: a changed byte, an added entry, a changed manifest, another system, its identity of another commit
    if (!rezip(good.archive, bad, [](std::vector<b::ZipEntry>& e) {
            if (b::ZipEntry* f = find_entry(e, "engine/bin/jage"); f != nullptr && f->data.size() > 10) f->data[10] ^= 1;
        })) return;
    JAGE_CHECK(has(install_error(bad, home), "does not match its signed manifest: engine/bin/jage does not match the manifest"));
    if (!rezip(good.archive, bad, [](std::vector<b::ZipEntry>& e) { e.push_back(b::ZipEntry{"engine/bin/extra.dylib", {1, 2}, false}); })) return;
    JAGE_CHECK(has(install_error(bad, home), "engine/bin/extra.dylib is not in the manifest"));
    if (!rezip(good.archive, bad, [](std::vector<b::ZipEntry>& e) {
            if (b::ZipEntry* m = find_entry(e, b::kArchiveNames.manifest); m != nullptr && !m->data.empty()) m->data.back() = ' ';
        })) return;
    JAGE_CHECK(has(install_error(bad, home), "does not verify with the key of class public"));
    const std::string system(jage::core::build_platform());
    if (!rezip(good.archive, bad, [&](std::vector<b::ZipEntry>& e) { resign(e, "\"system\": \"" + system + "\"", "\"system\": \"" + b::host_platform() + "-riscv\""); })) return;
    JAGE_CHECK(has(install_error(bad, home), "the engine package is for " + b::host_platform() + "-riscv, this machine runs " + system));
    if (!rezip(good.archive, bad, [](std::vector<b::ZipEntry>& e) { resign(e, "\"commit\": \"a1b2c3d4e5f6\"", "\"commit\": \"a1b2c3d4e5f7\""); })) return;
    JAGE_CHECK(has(install_error(bad, home), "holds no share/jage/engine.json naming its commit a1b2c3d4e5f7"));
    if (!rezip(good.archive, bad, [](std::vector<b::ZipEntry>& e) { resign(e, "\"commit\": \"a1b2c3d4e5f6\"", "\"commit\": \"a1b2c3d4e5f6\", \"compatible\": {\"from\": \"0.1.0\", \"below\": \"0.2.0\"}"); })) return;
    JAGE_CHECK(has(install_error(bad, home), "states a range for an engine package"));
    JAGE_CHECK(has(install_error(good.archive, home, {"docs"}), "the engine package has no component docs; it has dotnet, engine, player"));
    // the kinds do not cross: an engine package is no export package
    b::ExportInstallOptions eo;
    eo.from = good.archive;
    eo.home = home;
    b::InstalledExport ex;
    JAGE_CHECK(!b::install_export(eo, ex, error) && has(error, "this is an engine package of " + system + ": install it with jage engine install"));

    // without the SDK: the component dotnet is not written, and the install verifies without it; the engine itself is always among them
    b::EngineInstallOptions io;
    io.from = good.archive;
    io.home = home;
    io.components = {"player"};
    b::InstalledEngine x;
    if (!check_step(b::install_engine(io, x, error), error)) return;
    JAGE_CHECK(!p::exists(p::join(x.folder, "dotnet")) && (x.components == std::vector<std::string>{"engine", "player"}));
    std::vector<std::string> mismatches;
    JAGE_CHECK(b::verify_engine(home, "a1b2c3d4e5f6", x, mismatches, error) && mismatches.empty() && (x.components == std::vector<std::string>{"engine", "player"}));
    // a changed byte, an added file, a removed file of the installed engine: verify names each
    const std::string runtime_json = p::join(x.folder, "player/runtime/runtime.json");
    std::vector<std::uint8_t> bytes = bytes_of(runtime_json);
    if (!check_step(bytes.size() > 2, "installed runtime.json missing or too short")) return;
    bytes[2] ^= 1;
    JAGE_CHECK(p::write_file(runtime_json, bytes) && p::write_text(p::join(x.folder, "bin/libextra.dylib"), "added") && p::remove_file(p::join(x.folder, "share/jage/templates/game/project.json")));
    JAGE_CHECK(b::verify_engine(home, "a1b2", x, mismatches, error));
    std::sort(mismatches.begin(), mismatches.end());
    JAGE_CHECK((mismatches == std::vector<std::string>{"engine/bin/libextra.dylib is not in the manifest", "engine/player/runtime/runtime.json does not match the manifest",
                                                       "engine/share/jage/templates/game/project.json is missing"}));
    // the folder of another commit's engine, and an archive checked as an install checks it
    const std::string installed = x.folder;
    JAGE_CHECK(!b::verify_engine_folder(installed, "0f9e8d7c6b5a", x, mismatches, error) && has(error, "is commit a1b2c3d4e5f6, this jage was built from 0f9e8d7c6b5a"));
    JAGE_CHECK(b::verify_engine_archive(good.archive, x, mismatches, error) && mismatches.empty() && x.manifest.engine_commit == "a1b2c3d4e5f6");
    if (!rezip(good.archive, bad, [](std::vector<b::ZipEntry>& e) {
            if (b::ZipEntry* f = find_entry(e, "engine/dotnet/dotnet"); f != nullptr && !f->data.empty()) f->data[0] ^= 1;
        })) return;
    JAGE_CHECK(b::verify_engine_archive(bad, x, mismatches, error) && (mismatches == std::vector<std::string>{"engine/dotnet/dotnet does not match the manifest"}));
    // the test runs from a build tree, which no package installed: nothing to verify against, and installs go ahead
    bool packaged = true;
    JAGE_CHECK(b::verify_running_engine(x, mismatches, packaged, error) && !packaged && x.folder == b::engine_root_directory());
}

JAGE_TEST(engine_package, a_switch_replaces_the_selection_in_one_rename_so_a_reader_never_misses_the_engine) {
    const jage::test::TempDir tmp("engine-relink", false);
    DirGuard cleanup(tmp.path());
    const std::string& dir = tmp.path();
    const std::string home = p::join(dir, "home");
    b::EnginePackOptions po;
    po.signing_key = dev_seed("public");
    b::ExportPackResult r;
    b::EngineInstallOptions io;
    io.home = home;
    b::InstalledEngine x;
    std::string error;
    for (const char* commit : {"a1b2c3d4e5f6", "0f9e8d7c6b5a"}) {
        po.root = make_install(p::join(dir, commit), commit);
        po.out = p::join(dir, std::string(commit) + ".jageexport");
        io.from = po.out;
        if (!check_step(b::pack_engine(po, r, error) && b::install_engine(io, x, error), error)) return;
    }
    // a reader that resolves the selected engine's jage all the while, as the launcher does
    std::atomic<bool> stop{false};
    std::atomic<int> reads{0}, misses{0};
    const auto through = [&] {
        std::string folder, why;
        return b::current_engine_folder(home, folder, why) && !folder.empty() ? p::resolved_path(p::join(folder, "bin/jage")) : std::string();
    };
    const std::string first = p::resolved_path(p::join(home, "a1b2c3d4e5f6/engine/bin/jage")), second = p::resolved_path(p::join(home, "0f9e8d7c6b5a/engine/bin/jage"));
    if (!check_step(!first.empty() && !second.empty(), "the installed engines have no bin/jage")) return;
#if !defined(_WIN32)
    p::detail::set_resolve_fault(&first_attempt_misses);
#else
    const p::detail::ReplaceCounts before = p::detail::replace_counts();
#endif
    jage::test::Thread reader([&] {
        while (!stop.load()) {
            const std::string at = through();
            if (at != first && at != second) misses.fetch_add(1);
            reads.fetch_add(1);
        }
    });
    int switched = 0;
    for (int i = 0; i < 1000; ++i) switched += b::use_engine(home, i % 2 == 0 ? "0f9e8d7c6b5a" : "a1b2c3d4e5f6", x, error) ? 1 : 0;
    stop = true;
    reader.join();
#if !defined(_WIN32)
    p::detail::set_resolve_fault(nullptr);
    std::printf("    %d lookups answered EINVAL on purpose\n", resolve_faults.load());
    JAGE_CHECK(resolve_faults.load() > 0);
#endif
    std::printf("    %d switches, %d reads, %d misses\n", switched, reads.load(), misses.load());
#if defined(_WIN32)
    const p::detail::ReplaceCounts counts = p::detail::replace_counts();
    std::printf("    %llu reads of the selection tried again, %llu replaces by fallback rename\n", static_cast<unsigned long long>(counts.read_retries - before.read_retries),
                static_cast<unsigned long long>(counts.rename_fallbacks - before.rename_fallbacks));
#endif
    JAGE_CHECK(switched == 1000 && reads.load() > 0 && misses.load() == 0 && current_of(home) == p::resolved_path(p::join(home, "a1b2c3d4e5f6/engine")));
    // while another engine operation holds the home's lock, use and remove are refused with its note and change nothing
    p::FileLock held;
    JAGE_CHECK(held.acquire(p::join(home, "locks/engine.lock")) && held.write_note("engine update, process 1"));
    bool was_current = false;
    JAGE_CHECK(!b::use_engine(home, "0f9e8d7c6b5a", x, error) && has(error, "another engine operation runs in") && has(error, "engine update, process 1"));
    JAGE_CHECK(!b::remove_engine(home, "0f9e8d7c6b5a", was_current, error) && has(error, "another engine operation runs in"));
    held.release();
    JAGE_CHECK(current_of(home) == p::resolved_path(p::join(home, "a1b2c3d4e5f6/engine")) && b::use_engine(home, "0f9e8d7c6b5a", x, error));
}

// The launcher <home>/current/bin/jage starts the engine the selection names, from that engine's own folder, with every argument, both streams and the
// exit code; a selection it cannot use is one line naming the home and jage engine use, and exit 2.
JAGE_TEST(engine_package, the_launcher_starts_the_selected_engine_with_its_arguments_and_exit_code_and_refuses_a_bad_selection) {
    const jage::test::TempDir tmp("engine-launcher", false);
    DirGuard cleanup(tmp.path());
    const std::string& home = tmp.path();
    const std::string real = p::join(home, "a1b2c3d4e5f6/engine"), launcher = launcher_of(home), selection = p::join(home, "current/selected");
    JAGE_CHECK(put_program(JAGE_STANDIN_ENGINE, p::join(real, "bin/jage" + kExe)) && put_program(JAGE_LAUNCHER, launcher));
    JAGE_CHECK(p::write_text(selection, "a1b2c3d4e5f6/engine\n"));
    p::ProcessResult res;
    const std::string_view root_args[] = {"root"};
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, launcher, root_args, res) && res.exit_code == 0);
    std::string root = res.stdout_text;
    while (!root.empty() && (root.back() == '\n' || root.back() == '\r')) root.pop_back();
    std::printf("    root %s\n", root.c_str());
    JAGE_CHECK(p::normalize(root) == p::normalize(p::resolved_path(real)));
#if defined(_WIN32)
    const int code = 300;
#else
    const int code = 300 & 0xff;
#endif
    const std::string_view args[] = {"args", "300", "two words", "", "a\"quote", "back\\slash\\", "\xc3\xbc\xe2\x82\xac"};
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, launcher, args, res));
    std::printf("    exit %d: %s    stderr: %s", res.exit_code, res.stdout_text.c_str(), res.stderr_text.c_str());
    JAGE_CHECK(res.exit_code == code && has(res.stdout_text, "[args][300][two words][][a\"quote][back\\slash\\][\xc3\xbc\xe2\x82\xac]") && has(res.stderr_text, "[stderr 300]"));
    const std::string_view argv0_args[] = {"argv0"};
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, launcher, argv0_args, res) && res.exit_code == 0);
    std::printf("    argv[0] %s", res.stdout_text.c_str());
#if defined(_WIN32)
    JAGE_CHECK(has(res.stdout_text, "a1b2c3d4e5f6"));
#else
    JAGE_CHECK(res.stdout_text == launcher + "\n");
#endif
    // one line on stderr naming the home and jage engine use, exit 2, nothing started
    const std::string home_name(p::file_name(home));
    const auto refused = [&](const char* what) {
        JAGE_CHECK(p::run_process(p::ProgramClass::Engine, launcher, root_args, res));
        std::printf("    %s: launcher exit %d, stderr %s", what, res.exit_code, res.stderr_text.c_str());
        const std::size_t lines = static_cast<std::size_t>(std::count(res.stderr_text.begin(), res.stderr_text.end(), '\n'));
        return res.exit_code == 2 && res.stdout_text.empty() && lines == 1 && has(res.stderr_text, home_name) && has(res.stderr_text, "jage engine use");
    };
    // a selection that names no engine folder of the home, or one through a link out of it: refused by both readers
    const jage::test::TempDir outside("engine-launcher-outside", false);
    JAGE_CHECK(put_program(JAGE_STANDIN_ENGINE, p::join(outside.path(), "engine/bin/jage" + kExe)) && p::create_directory_link(outside.path(), p::join(home, "0f9e8d7c6b5a")));
    for (const char* bad : {"../x/engine\n", "a1b2c3d4e5f6\n", "ffff/engine\n", "0f9e8d7c6b5a/engine\n", "A1B2/engine\n", "a1b2c3d4e5f6/engine\nmore\n"}) {
        JAGE_CHECK(p::write_text(selection, bad) && refused(bad));
        std::string folder, error;
        const bool read = b::current_engine_folder(home, folder, error);
        std::printf("      library: %s\n", error.c_str());
        JAGE_CHECK(!read && folder.empty() && has(error, "/current/selected is refused: "));
    }
    // selected as a link, or with a second name, to a good selection outside current: refused by both readers, which never follow it
    const std::string good = p::join(outside.path(), "selected");
    JAGE_CHECK(p::write_text(good, "a1b2c3d4e5f6/engine\n") && p::remove_file(selection));
    std::string folder, error;
#if defined(_WIN32)
    const auto wide = [](const std::string& s) {
        std::wstring w(s.size(), L'\0');
        const int n = ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), static_cast<int>(w.size()));
        w.resize(static_cast<std::size_t>(n > 0 ? n : 0));
        return w;
    };
    JAGE_CHECK(::CreateHardLinkW(wide(selection).c_str(), wide(good).c_str(), nullptr) != 0 && refused("a second name of a selection outside current"));
#else
    JAGE_CHECK(::symlink(good.c_str(), selection.c_str()) == 0 && refused("a link to a selection outside current"));
    JAGE_CHECK(!b::current_engine_folder(home, folder, error) && folder.empty() && has(error, "/current/selected is refused: "));
    JAGE_CHECK(p::remove_file(selection) && ::link(good.c_str(), selection.c_str()) == 0 && refused("a second name of a selection outside current"));
#endif
    JAGE_CHECK(!b::current_engine_folder(home, folder, error) && folder.empty() && has(error, "/current/selected is refused: "));
    JAGE_CHECK(p::remove_file(selection) && p::write_text(selection, "a1b2c3d4e5f6/engine\n"));
#if defined(__APPLE__)
    // macOS starts the engine by its path after the checks, so a folder on the way that others may write is refused, named in the line
    const std::string commit_folder = p::join(home, "a1b2c3d4e5f6");
    JAGE_CHECK(::chmod(commit_folder.c_str(), 0775) == 0);
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, launcher, root_args, res));
    std::printf("    group-writable commit folder: launcher exit %d, stderr %s", res.exit_code, res.stderr_text.c_str());
    JAGE_CHECK(res.exit_code == 2 && res.stdout_text.empty() && has(res.stderr_text, "a1b2c3d4e5f6") && has(res.stderr_text, "written by"));
    JAGE_CHECK(::chmod(commit_folder.c_str(), 0755) == 0 && p::run_process(p::ProgramClass::Engine, launcher, root_args, res) && res.exit_code == 0);
#endif
    // none current: the launcher says so and starts nothing
    JAGE_CHECK(p::remove_file(selection) && refused("none current"));
    JAGE_CHECK(b::current_engine_folder(home, folder, error) && folder.empty() && error.empty());
    JAGE_CHECK(p::remove_link(p::join(home, "0f9e8d7c6b5a")));
}

// On macOS and Linux the launcher becomes the engine (exec, the same process); on Windows the engine is its child in a job, killed with it.
JAGE_TEST(engine_package, the_launcher_is_the_engine_on_posix_and_takes_the_engine_with_it_when_it_is_killed_on_windows) {
    const jage::test::TempDir tmp("engine-launcher-pid", false);
    DirGuard cleanup(tmp.path());
    const std::string& home = tmp.path();
    JAGE_CHECK(put_program(JAGE_STANDIN_ENGINE, p::join(home, "a1b2c3d4e5f6/engine/bin/jage" + kExe)) && put_program(JAGE_LAUNCHER, launcher_of(home)));
    JAGE_CHECK(p::write_text(p::join(home, "current/selected"), "a1b2c3d4e5f6/engine\n"));
    p::Process child;
    const std::string_view args[] = {"pid-wait"};
    JAGE_CHECK(child.start(p::ProgramClass::Engine, launcher_of(home), args));
    std::string out;
    JAGE_CHECK(child.read_until(out, "\n", 30000));
    const auto engine = static_cast<std::uint32_t>(std::strtoul(out.c_str(), nullptr, 10));
    std::printf("    launcher %u, engine %u\n", child.pid(), engine);
#if defined(_WIN32)
    JAGE_CHECK(engine != 0 && engine != child.pid() && p::process_alive(engine));
    child.kill();
    (void)child.wait(30000);
    bool gone = false;
    for (int i = 0; i < 100 && !gone; ++i) {
        gone = !p::process_alive(engine);
        if (!gone) p::sleep_ns(100'000'000);
    }
    std::printf("    engine gone after the launcher was killed: %d\n", gone ? 1 : 0);
    JAGE_CHECK(gone);
#else
    JAGE_CHECK(engine == child.pid());
    JAGE_CHECK(child.write("\n") && child.wait(30000) == 0);
#endif
}

// An engine started through the launcher runs from its own folder, so it keeps its root and folder when use selects another engine meanwhile.
JAGE_TEST(engine_package, an_engine_started_through_the_launcher_keeps_its_root_and_folder_when_use_selects_another_engine) {
    const jage::test::TempDir tmp("engine-held-root", false);
    DirGuard cleanup(tmp.path());
    const std::string& home = tmp.path();
    const std::string first = p::join(home, "a1b2c3d4e5f6/engine"), second = p::join(home, "0f9e8d7c6b5a/engine"), selection = p::join(home, "current/selected");
    for (const std::string& real : {first, second}) JAGE_CHECK(put_program(JAGE_STANDIN_ENGINE, p::join(real, "bin/jage" + kExe)));
    JAGE_CHECK(put_program(JAGE_LAUNCHER, launcher_of(home)) && p::write_text(selection, "a1b2c3d4e5f6/engine\n"));
    // the engine asks once, the selection names the other engine, the engine asks again
    p::Process child;
    const std::string_view args[] = {"root-twice"};
    JAGE_CHECK(child.start(p::ProgramClass::Engine, launcher_of(home), args));
    std::string out;
    JAGE_CHECK(child.read_until(out, "\n", 30000));
    JAGE_CHECK(p::write_text(selection, "0f9e8d7c6b5a/engine\n"));
    std::string folder, error;
    JAGE_CHECK(b::current_engine_folder(home, folder, error) && p::resolved_path(folder) == p::resolved_path(second));
    JAGE_CHECK(child.write("\n"));
    while (child.read(out, 1000)) {}
    JAGE_CHECK(child.wait(30000) == 0);
    std::vector<std::string> lines;
    for (std::size_t start = 0; start < out.size();) {
        const std::size_t end = std::min(out.find('\n', start), out.size());
        std::string l = out.substr(start, end - start);
        while (!l.empty() && l.back() == '\r') l.pop_back();
        if (!l.empty()) lines.push_back(p::normalize(l));
        start = end + 1;
    }
    for (const std::string& l : lines) std::printf("    %s\n", l.c_str());
    const std::string want = p::normalize(p::resolved_path(first));
    JAGE_CHECK(lines.size() == 2 && lines[0] == lines[1] && lines[0] == want + "|" + want + "/bin");
}

// use replaces the launcher while it runs (on Windows a running program's file is renamed aside first and deleted once it is free).
JAGE_TEST(engine_package, use_replaces_a_running_launcher_and_a_later_use_deletes_the_one_set_aside) {
    const jage::test::TempDir tmp("engine-launcher-replace", false);
    DirGuard cleanup(tmp.path());
    const std::string& dir = tmp.path();
    const std::string home = p::join(dir, "home");
    b::EnginePackOptions po;
    po.signing_key = dev_seed("public");
    b::ExportPackResult r;
    b::EngineInstallOptions io;
    io.home = home;
    b::InstalledEngine x;
    std::string error;
    for (const char* commit : {"a1b2c3d4e5f6", "0f9e8d7c6b5a"}) {
        po.root = make_install(p::join(dir, commit), commit);
        // the second engine ships a launcher of other bytes
        if (std::string_view(commit) == "0f9e8d7c6b5a") {
            std::vector<std::uint8_t> other = bytes_of(p::join(po.root, "bin/jage-launcher" + kExe));
            other.push_back(0);
            JAGE_CHECK(p::write_file(p::join(po.root, "bin/jage-launcher" + kExe), other) && p::set_executable(p::join(po.root, "bin/jage-launcher" + kExe)));
        }
        po.out = p::join(dir, std::string(commit) + ".jageexport");
        io.from = po.out;
        if (!check_step(b::pack_engine(po, r, error) && b::install_engine(io, x, error), error)) return;
    }
    const std::string first = p::join(home, "a1b2c3d4e5f6/engine"), second = p::join(home, "0f9e8d7c6b5a/engine"), launcher = launcher_of(home);
    JAGE_CHECK(current_of(home) == p::resolved_path(first) && bytes_of(launcher) == bytes_of(p::join(first, "bin/jage-launcher" + kExe)));
    JAGE_CHECK(put_program(JAGE_STANDIN_ENGINE, p::join(first, "bin/jage" + kExe)));
    p::Process child;
    const std::string_view args[] = {"pid-wait"};
    JAGE_CHECK(child.start(p::ProgramClass::Engine, launcher, args));
    std::string out;
    JAGE_CHECK(child.read_until(out, "\n", 30000));
    JAGE_CHECK(b::use_engine(home, "0f9e", x, error));
    std::printf("    use while the launcher runs: %s\n", error.c_str());
    JAGE_CHECK(current_of(home) == p::resolved_path(second) && bytes_of(launcher) == bytes_of(p::join(second, "bin/jage-launcher" + kExe)));
    JAGE_CHECK(child.write("\n") && child.wait(30000) == 0);
    JAGE_CHECK(b::use_engine(home, "a1b2", x, error) && bytes_of(launcher) == bytes_of(p::join(first, "bin/jage-launcher" + kExe)));
    std::vector<p::FileInfo> left;
    JAGE_CHECK(p::list_directory(p::parent_path(launcher), left));
    for (const p::FileInfo& e : left) std::printf("    current/bin: %s\n", e.name.c_str());
    std::sort(left.begin(), left.end(), [](const p::FileInfo& a, const p::FileInfo& b) { return a.name < b.name; });
    JAGE_CHECK(left.size() == 1 && left[0].name == "jage" + kExe);
}

// An earlier engine's current link: readers read it and write nothing; writers migrate it through .current.next-<pid> and finish a dead one's
// migration; a link to no engine of the home is refused until use replaces it (manual 01, "A home of an earlier engine").
JAGE_TEST(engine_package, a_current_link_of_an_earlier_engine_becomes_the_selection_and_is_removed) {
    const jage::test::TempDir tmp("engine-migrate", false);
    DirGuard cleanup(tmp.path());
    const std::string& dir = tmp.path();
    const std::string home = p::join(dir, "home");
    b::EnginePackOptions po;
    po.signing_key = dev_seed("public");
    b::ExportPackResult r;
    b::EngineInstallOptions io;
    io.home = home;
    b::InstalledEngine x;
    std::string error;
    for (const char* commit : {"a1b2c3d4e5f6", "0f9e8d7c6b5a"}) {
        po.root = make_install(p::join(dir, commit), commit);
        po.out = p::join(dir, std::string(commit) + ".jageexport");
        io.from = po.out;
        if (!check_step(b::pack_engine(po, r, error) && b::install_engine(io, x, error), error)) return;
    }
    const std::string current = p::join(home, "current"), first = p::join(home, "a1b2c3d4e5f6/engine"), second = p::join(home, "0f9e8d7c6b5a/engine");
    // as an earlier engine left it: current a link to the second engine, no selection, no launcher
    const auto earlier = [&](const std::string& target) { return p::remove_directory(current) && !p::exists(current) && p::create_directory_link(target, current) && p::is_link(current); };
    JAGE_CHECK(earlier("0f9e8d7c6b5a/engine"));
    std::vector<b::InstalledEngine> list;
    std::vector<std::string> problems;
    JAGE_CHECK(b::list_engines(home, list, problems, error) && list.size() == 2 && list[0].manifest.engine_commit == "0f9e8d7c6b5a" && list[0].current && !list[1].current);
    JAGE_CHECK(current_of(home) == p::resolved_path(second) && p::is_link(current));
    // writers keep the selection the link stood for: remove of another engine, and its install again without --use
    bool was_current = true;
    io.from = p::join(dir, "a1b2c3d4e5f6.jageexport");
    JAGE_CHECK(b::remove_engine(home, "a1b2", was_current, error) && !was_current && b::install_engine(io, x, error) && !x.current);
    std::string text;
    JAGE_CHECK(!p::is_link(current) && p::is_directory(current) && p::read_text(p::join(current, "selected"), text) && text == "0f9e8d7c6b5a/engine\n" && p::exists(launcher_of(home)));
    JAGE_CHECK(current_of(home) == p::resolved_path(second));
    // a junction an earlier engine made with the full path is read the same way, and remove of another engine migrates it
    JAGE_CHECK(earlier(p::resolved_path(first)) && current_of(home) == p::resolved_path(first) && p::is_link(current));
    JAGE_CHECK(b::remove_engine(home, "0f9e", was_current, error) && !was_current && !p::is_link(current) && current_of(home) == p::resolved_path(first));
    io.from = p::join(dir, "0f9e8d7c6b5a.jageexport");
    JAGE_CHECK(b::install_engine(io, x, error) && !x.current);
    // a process that died after the link went and before its folder was renamed into place: readers take the folder, a writer renames it
    const std::string next = p::join(home, ".current.next-4000000");
    JAGE_CHECK(p::remove_directory(current) && p::create_directories(p::join(next, "bin")) && p::write_text(p::join(next, "selected"), "0f9e8d7c6b5a/engine\n"));
    JAGE_CHECK(put_program(JAGE_LAUNCHER, p::join(next, "bin/jage" + kExe)));
    JAGE_CHECK(current_of(home) == p::resolved_path(second) && b::list_engines(home, list, problems, error) && !p::exists(current));
    JAGE_CHECK(std::find_if(list.begin(), list.end(), [](const b::InstalledEngine& e) { return e.current; }) != list.end() &&
               std::find_if(list.begin(), list.end(), [](const b::InstalledEngine& e) { return e.current; })->manifest.engine_commit == "0f9e8d7c6b5a");
    // Bug: a writer that could not rename that folder deleted it, the home's only selection; here its parent refuses the rename, on Windows a file held
    // open, and the writer selects nothing itself
    io.from = p::join(dir, "a1b2c3d4e5f6.jageexport");
    JAGE_CHECK(p::write_text(p::join(next, "zheld"), "x"));
    {
#if defined(_WIN32)
        const std::ifstream held(p::join(next, "zheld"));
#else
        JAGE_CHECK(::chmod(home.c_str(), 0555) == 0);
#endif
        (void)b::install_engine(io, x, error);
    }
#if !defined(_WIN32)
    JAGE_CHECK(::chmod(home.c_str(), 0755) == 0);
#endif
    JAGE_CHECK(current_of(home) == p::resolved_path(second));
    JAGE_CHECK(b::remove_engine(home, "a1b2", was_current, error) && !was_current && p::is_directory(current) && !p::exists(next) && current_of(home) == p::resolved_path(second) && p::exists(launcher_of(home)));
    io.from = p::join(dir, "a1b2c3d4e5f6.jageexport");
    JAGE_CHECK(b::install_engine(io, x, error) && !x.current);
    // a link to no engine of the home: refused with its reason, update and install say it, use replaces it
    JAGE_CHECK(earlier(dir));
    std::string folder;
    JAGE_CHECK(!b::current_engine_folder(home, folder, error) && has(error, "of an earlier engine points at") && p::is_link(current));
    std::printf("    %s\n", error.c_str());
    b::EngineUpdateOptions uo;
    uo.home = home;
    b::EngineUpdateResult res;
    JAGE_CHECK(!b::update_engine(uo, res, error) && has(error, "of an earlier engine points at"));
    io.from = p::join(dir, "a1b2c3d4e5f6.jageexport");
    JAGE_CHECK(!b::install_engine(io, x, error) && has(error, "jage engine install --use, or jage engine use <commit>, writes it again"));
    JAGE_CHECK(b::use_engine(home, "a1b2", x, error) && x.current && !p::is_link(current) && current_of(home) == p::resolved_path(first));
    JAGE_CHECK(p::exists(dir) && p::exists(p::join(dir, "a1b2c3d4e5f6.jageexport")));
    // Bug: a second look at the home that broke off took the folder with its only selection for a leftover, and it was removed
    static int looks = 0, broken = 0;
    for (broken = 1; broken <= 6; ++broken) {
        JAGE_CHECK((!p::exists(current) || p::remove_directory(current)) && p::create_directories(next) && p::write_text(p::join(next, "selected"), "0f9e8d7c6b5a/engine\n"));
        looks = 0;
        p::detail::set_listing_fault([](std::string_view at) { return at.ends_with("/home") && ++looks == broken; });
        (void)b::update_engine(uo, res, error);
        p::detail::set_listing_fault(nullptr);
        JAGE_CHECK(current_of(home) == p::resolved_path(second));
        if (p::exists(next)) JAGE_CHECK(p::remove_directory(next));
    }
    // Bug: engines a broken-off listing did not name passed for removed ones
    p::detail::set_listing_fault([](std::string_view at) { return at.ends_with("/home"); });
    const bool listed = b::list_engines(home, list, problems, error);
    p::detail::set_listing_fault(nullptr);
    JAGE_CHECK(!listed && has(error, "the installed engines are not known"));
}

// jage engine install --progress run as an operation of the group engine: the child takes the engine lock itself, so a holder in another
// process refuses it by its last record, and once that lock is free the install from a folder feed answers with the engine's object.
JAGE_TEST(engine_package, engine_install_with_progress_runs_as_an_operation_that_takes_the_engine_lock_in_its_child) {
    jage::test::TempDir dir("jage-engine-operation");
    const std::string home = dir.child("home"), locks = p::join(home, "locks");
    std::string had_home;
    const bool had = p::get_env("JAGE_EXPORT_HOME", had_home);
    JAGE_CHECK(p::set_env("JAGE_EXPORT_HOME", home));
    b::EnginePackOptions po;
    po.root = make_install(dir.child("engine"), "a1b2c3d4e5f6");
    po.feed = dir.child("feed");
    po.signing_key = dev_seed("public");
    b::ExportPackResult packed;
    std::string error;
    JAGE_CHECK(b::pack_engine(po, packed, error));
    p::Operations ops(locks);
    std::vector<std::string> logged;
    ops.log = [&](jage::core::Severity, std::string_view, std::string_view line) { logged.emplace_back(line); };
    const p::OperationDesc install{"Install engine a1b2c3d4e5f6", p::ProgramClass::Engine, JAGE_CLI_BINARY, {"engine", "install", "--from", po.feed}, "engine"};
    // a terminal run of this process holds the lock: the child refuses, naming it
    JAGE_CHECK(p::create_directories(locks));
    p::FileLock held;
    JAGE_CHECK(held.acquire(p::join(locks, "engine.lock")) && held.write_note("engine install, process " + std::to_string(p::current_process_id())));
    p::OperationState o;
    std::uint64_t id = ops.start(install, error);
    JAGE_CHECK(id != 0 && ops.wait(id, 60000, o) && o.stage == p::OperationState::Stage::Failed);
    JAGE_CHECK(has(o.error, "engine install failed: another engine operation runs in ") && has(o.error, "process " + std::to_string(p::current_process_id())));
    JAGE_CHECK(!p::exists(p::join(home, "a1b2c3d4e5f6")));
    held.release();
    id = ops.start(install, error);
    JAGE_CHECK(id != 0 && ops.wait(id, 60000, o) && o.stage == p::OperationState::Stage::Succeeded && o.exit_code == 0);
    JAGE_CHECK(o.step.starts_with("install from "));
    const jage::core::json::Value* commit = o.result.find("commit");
    const jage::core::json::Value* folder = o.result.find("folder");
    JAGE_CHECK(commit != nullptr && commit->as_string() == "a1b2c3d4e5f6" && folder != nullptr && p::exists(p::join(folder->as_string(), "bin/jage")));
    for (const std::string& l : logged) std::printf("    %s\n", l.c_str());
    if (had) (void)p::set_env("JAGE_EXPORT_HOME", had_home);
    else (void)p::unset_env("JAGE_EXPORT_HOME");
}

namespace {
constexpr std::uint16_t kLoadLibrarySearchSystem32 = 0x0800u;

std::uint16_t read_u16_le(std::span<const std::uint8_t> b, std::size_t off) noexcept {
    return static_cast<std::uint16_t>(static_cast<std::uint16_t>(b[off]) | (static_cast<std::uint16_t>(b[off + 1]) << 8u));
}

std::uint32_t read_u32_le(std::span<const std::uint8_t> b, std::size_t off) noexcept {
    return static_cast<std::uint32_t>(b[off]) | (static_cast<std::uint32_t>(b[off + 1]) << 8u) |
           (static_cast<std::uint32_t>(b[off + 2]) << 16u) | (static_cast<std::uint32_t>(b[off + 3]) << 24u);
}

void write_u16_le(std::vector<std::uint8_t>& b, std::size_t off, std::uint16_t v) noexcept {
    b[off] = static_cast<std::uint8_t>(v & 0xFFu);
    b[off + 1] = static_cast<std::uint8_t>((v >> 8u) & 0xFFu);
}

void write_u32_le(std::vector<std::uint8_t>& b, std::size_t off, std::uint32_t v) noexcept {
    b[off] = static_cast<std::uint8_t>(v & 0xFFu);
    b[off + 1] = static_cast<std::uint8_t>((v >> 8u) & 0xFFu);
    b[off + 2] = static_cast<std::uint8_t>((v >> 16u) & 0xFFu);
    b[off + 3] = static_cast<std::uint8_t>((v >> 24u) & 0xFFu);
}

bool read_pe_dependent_load_flags(std::span<const std::uint8_t> bytes, std::uint16_t& flags, std::string& error) {
    flags = 0;
    error.clear();
#if defined(_WIN32)
    static_assert(offsetof(IMAGE_LOAD_CONFIG_DIRECTORY64, DependentLoadFlags) == 0x4E);
    static_assert(offsetof(IMAGE_LOAD_CONFIG_DIRECTORY32, DependentLoadFlags) == 0x36);
#endif
    if (bytes.size() < 0x40 || bytes[0] != 'M' || bytes[1] != 'Z') { error = "no MZ header"; return false; }
    const std::size_t pe = read_u32_le(bytes, 0x3C);
    if (pe + 24 > bytes.size() || bytes[pe] != 'P' || bytes[pe + 1] != 'E' || bytes[pe + 2] != 0 || bytes[pe + 3] != 0) {
        error = "no PE signature";
        return false;
    }
    const std::uint16_t sections = read_u16_le(bytes, pe + 6);
    const std::uint16_t opt_size = read_u16_le(bytes, pe + 20);
    const std::size_t opt = pe + 24;
    if (opt_size < 2 || opt + opt_size > bytes.size()) { error = "truncated PE optional header"; return false; }
    const std::uint16_t magic = read_u16_le(bytes, opt);
    std::size_t dirs_rel = 0, dep_off = 0, min_cfg = 0;
    if (magic == 0x020Bu) { dirs_rel = 112; dep_off = 0x4E; min_cfg = 0x50; }
    else if (magic == 0x010Bu) { dirs_rel = 96; dep_off = 0x36; min_cfg = 0x38; }
    else { error = "unsupported PE optional header magic"; return false; }
    if (dirs_rel > opt_size) { error = "PE optional header holds no data directories"; return false; }
    const std::size_t dirs = opt + dirs_rel;
    const std::uint32_t dir_count = read_u32_le(bytes, dirs - 4);
    if (dir_count <= 10 || dirs + 11u * 8u > opt + opt_size) { error = "PE image has no load-config data directory"; return false; }
    const std::uint32_t lc_rva = read_u32_le(bytes, dirs + 10u * 8u);
    const std::uint32_t lc_dir_size = read_u32_le(bytes, dirs + 10u * 8u + 4u);
    if (lc_rva == 0 || lc_dir_size == 0) { error = "PE load-config directory is empty"; return false; }
    const std::size_t sec_table = opt + opt_size;
    if (sec_table + static_cast<std::size_t>(sections) * 40u > bytes.size()) { error = "truncated PE section table"; return false; }
    std::size_t lc_off = 0;
    bool found = false;
    for (std::uint16_t i = 0; i < sections; ++i) {
        const std::size_t sh = sec_table + static_cast<std::size_t>(i) * 40u;
        const std::uint32_t vsize = read_u32_le(bytes, sh + 8);
        const std::uint32_t va = read_u32_le(bytes, sh + 12);
        const std::uint32_t rsize = read_u32_le(bytes, sh + 16);
        const std::uint32_t raw = read_u32_le(bytes, sh + 20);
        const std::uint32_t span = std::max(vsize, rsize);
        if (lc_rva >= va && lc_rva - va < span && lc_rva - va < rsize) {
            lc_off = static_cast<std::size_t>(raw) + static_cast<std::size_t>(lc_rva - va);
            found = true;
            break;
        }
    }
    if (!found || lc_off + 4u > bytes.size()) { error = "PE load-config RVA lies outside every section"; return false; }
    const std::uint32_t cfg_size = read_u32_le(bytes, lc_off);
    if (cfg_size < min_cfg || lc_off + min_cfg > bytes.size()) { error = "PE load-config struct is too short for DependentLoadFlags"; return false; }
    flags = read_u16_le(bytes, lc_off + dep_off);
    return true;
}

std::vector<std::uint8_t> make_synthetic_pe(bool pe64, std::uint32_t cfg_size, std::uint16_t dep_flags, bool with_load_config) {
    const std::size_t pe = 0x80;
    const std::size_t opt_size = pe64 ? 240 : 224;
    const std::size_t dirs_rel = pe64 ? 112 : 96;
    const std::size_t dep_off = pe64 ? 0x4E : 0x36;
    const std::size_t raw = 0x200;
    std::vector<std::uint8_t> img(raw + 0x100, 0);
    img[0] = 'M'; img[1] = 'Z';
    write_u32_le(img, 0x3C, static_cast<std::uint32_t>(pe));
    img[pe] = 'P'; img[pe + 1] = 'E';
    write_u16_le(img, pe + 6, 1u);
    write_u16_le(img, pe + 20, static_cast<std::uint16_t>(opt_size));
    const std::size_t opt = pe + 24;
    write_u16_le(img, opt, pe64 ? 0x020Bu : 0x010Bu);
    write_u32_le(img, opt + dirs_rel - 4, 16u);
    if (with_load_config) {
        write_u32_le(img, opt + dirs_rel + 10u * 8u, 0x1000u);
        write_u32_le(img, opt + dirs_rel + 10u * 8u + 4u, cfg_size);
    }
    const std::size_t sh = opt + opt_size;
    write_u32_le(img, sh + 8, 0x100u);
    write_u32_le(img, sh + 12, 0x1000u);
    write_u32_le(img, sh + 16, 0x100u);
    write_u32_le(img, sh + 20, static_cast<std::uint32_t>(raw));
    write_u32_le(img, raw, cfg_size);
    if (cfg_size >= dep_off + 2u) write_u16_le(img, raw + dep_off, dep_flags);
    return img;
}
}  // namespace

// On Windows the launcher copy runs from <home>/current/bin, so its PE load-config DependentLoadFlags must read 0x800 (LOAD_LIBRARY_SEARCH_SYSTEM32).
JAGE_TEST(engine_package, the_windows_launcher_resolves_its_imports_from_system32_alone) {
    std::uint16_t flags = 0;
    std::string error;
    const std::vector<std::uint8_t> pe64_ok = make_synthetic_pe(true, 0x140u, kLoadLibrarySearchSystem32, true);
    JAGE_CHECK(read_pe_dependent_load_flags(pe64_ok, flags, error) && flags == kLoadLibrarySearchSystem32);
    const std::vector<std::uint8_t> pe64_zero = make_synthetic_pe(true, 0x140u, 0u, true);
    JAGE_CHECK(read_pe_dependent_load_flags(pe64_zero, flags, error) && flags == 0u);
    const std::vector<std::uint8_t> pe32_ok = make_synthetic_pe(false, 0xA4u, kLoadLibrarySearchSystem32, true);
    JAGE_CHECK(read_pe_dependent_load_flags(pe32_ok, flags, error) && flags == kLoadLibrarySearchSystem32);
    const std::vector<std::uint8_t> no_lc = make_synthetic_pe(true, 0x140u, kLoadLibrarySearchSystem32, false);
    JAGE_CHECK(!read_pe_dependent_load_flags(no_lc, flags, error) && has(error, "empty"));
    const std::vector<std::uint8_t> short_lc = make_synthetic_pe(true, 0x48u, kLoadLibrarySearchSystem32, true);
    JAGE_CHECK(!read_pe_dependent_load_flags(short_lc, flags, error) && has(error, "too short"));
    const std::vector<std::uint8_t> not_pe = {'E', 'L', 'F', 0};
    JAGE_CHECK(!read_pe_dependent_load_flags(not_pe, flags, error));
#if defined(_WIN32)
    if (jage::test::sanitized()) {
        std::printf("    skipped: sanitizer build loads clang_rt.asan_dynamic from PATH\n");
        return;
    }
    const std::vector<std::uint8_t> built = bytes_of(JAGE_LAUNCHER);
    const bool read_ok = read_pe_dependent_load_flags(built, flags, error);
    if (!read_ok || flags != kLoadLibrarySearchSystem32)
        std::printf("    built launcher DependentLoadFlags: 0x%04x%s%s\n", static_cast<unsigned>(flags), error.empty() ? "" : " (", error.empty() ? "" : (error + ")").c_str());
    JAGE_CHECK(read_ok && flags == kLoadLibrarySearchSystem32);
#endif
}

#if defined(__APPLE__) || defined(_WIN32)
// manual 01, "The engine as one zip": the whole engine as one thing to double-click, with every file, mode and link of it
JAGE_TEST(engine_package, an_engine_becomes_one_application_that_holds_every_file_and_starts_from_one_program) {
    jage::test::TempDir dir("engine-app");
    const std::string engine = make_install(dir.child("pack/engine"), std::string(40, 'a')), out = dir.child("Ein Ordner für JAGE");
    std::string made, error;
    JAGE_CHECK(!b::make_engine_app(engine, out, made, error) && has(error, "jage-app"));  // an engine without the start program
    JAGE_CHECK(put_program(JAGE_LAUNCHER, p::join(engine, "bin/jage-app" + kExe)));
#if defined(__APPLE__)
    std::vector<std::uint8_t> compiler(56);
    const auto word = [&](std::size_t offset, std::uint32_t value) {
        for (unsigned i = 0; i < 4; ++i) compiler[offset + i] = static_cast<std::uint8_t>(value >> (8 * i));
    };
    word(0, 0xfeedfacfu);
    word(16, 1);
    word(20, 24);
    word(32, 0x32);
    word(36, 24);
    word(40, 1);
    word(44, 26u << 16);
    JAGE_CHECK(p::write_file(p::join(engine, "bin/libslang-compiler.0.dylib"), compiler));
    JAGE_CHECK(p::write_text(p::join(engine, "bin/libslang-other.dylib"), "opaque compiler support file"));
    word(44, 15u << 16);
    JAGE_CHECK(p::write_file(p::join(engine, "bin/libslang-rt.0.dylib"), compiler));
    JAGE_CHECK(p::create_symlink("jage-app", p::join(engine, "bin/link")));
#endif
    JAGE_CHECK(!b::make_engine_app(engine, p::join(engine, "share"), made, error) && has(error, "inside"));
    if (!check_step(b::make_engine_app(engine, out, made, error), error)) return;
    JAGE_CHECK(!b::make_engine_app(engine, out, made, error) && has(error, "exists"));
    // a manifest nobody signed: no application
    JAGE_CHECK(p::write_text(dir.child("pack/jage-export.json"), "{}\n") && p::write_text(dir.child("pack/jage-export.sig"), "00\n"));
    std::string other;
    JAGE_CHECK(!b::make_engine_app(engine, dir.child("forged"), other, error) && has(error, "manifest") && !p::exists(dir.child("forged")));
#if defined(__APPLE__)
    const std::string contents = p::join(made, "Contents"), inside = p::join(contents, "Resources/engine"), starter = p::join(contents, "MacOS/JAGE");
    JAGE_CHECK(made == p::join(p::normalize(out), "JAGE.app"));
    std::string plist, link;
    JAGE_CHECK(p::read_text(p::join(contents, "Info.plist"), plist) && has(plist, "<string>io.jage.engine</string>") && has(plist, "NSMicrophoneUsageDescription") && has(plist, "LSMinimumSystemVersion") && has(plist, "<string>15.4</string>") && !has(plist, "<string>26.0</string>"));
    JAGE_CHECK(p::read_directory_link(p::join(inside, "bin/link"), link) && link == "jage-app" && ::access(starter.c_str(), X_OK) == 0 && ::access(p::join(inside, "bin/jage").c_str(), X_OK) == 0);
    JAGE_CHECK(bytes_of(p::join(contents, "Resources/AppIcon.icns")).size() > 1000);
#else
    const std::string inside = p::join(made, "engine"), starter = p::join(made, "JAGE.exe");
    JAGE_CHECK(made == p::join(p::normalize(out), "JAGE") && bytes_of(starter) == bytes_of(p::join(engine, "bin/jage-app.exe")));
#endif
    JAGE_CHECK(bytes_of(p::join(inside, "dotnet/sdk/10.0.401/.version")) == bytes_of(p::join(engine, "dotnet/sdk/10.0.401/.version")) && bytes_of(p::join(inside, "bin/jage")) == bytes_of(p::join(engine, "bin/jage")));
}
#endif
