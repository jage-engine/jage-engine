// Export packages and exporter plug-ins (manual 28): pack, install, jage build through the installed package and its plug-in, every refusal.
// Keys are made by the test; the platforms are invented.
#include <algorithm>
#include <atomic>
#include <charconv>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "listed_build.hpp"
#include "jage/assets/http.hpp"
#include "jage/build/build.hpp"
#include "jage/build/engine_parts.hpp"
#include "jage/build/export_install.hpp"
#include "jage/build/export_package.hpp"
#include "jage/build/exporter.hpp"
#include "jage/build/zip.hpp"
#include "jage/core/command.hpp"
#include "jage/core/engine_part.hpp"
#include "jage/core/sha256.hpp"
#include "jage/core/version.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/scene/project.hpp"
#include "jage/platform/time.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"

namespace b = jage::build;
namespace p = jage::platform;
using jage::build::testing::listed_build;

namespace {

bool has(const std::string& text, std::string_view part) { return text.find(part) != std::string::npos; }

// the minor release n after this engine's, "<major>.<minor + n>.0"
std::string minor_after(int n) {
    const jage::core::Version v = jage::core::version();
    return std::to_string(v.major) + "." + std::to_string(v.minor + n) + ".0";
}

// A platform no engine source names, built as a plain folder.
class Crate final : public b::Exporter {
public:
    std::string_view name() const override { return "crate"; }
    std::string_view display_name() const override { return "Crate"; }
    std::string_view family() const override { return "console"; }
    bool server() const override { return false; }
    std::vector<b::HostTool> host_tools(const jage::core::json::Value&) const override { return {{"Crate packer", "3", "seals the image"}}; }
};

struct DirGuard {
    std::string dir;
    explicit DirGuard(std::string d) : dir(std::move(d)) { (void)p::remove_directory(dir); }
    ~DirGuard() { (void)p::remove_directory(dir); }
    DirGuard(const DirGuard&) = delete;
    DirGuard& operator=(const DirGuard&) = delete;
};

struct CrateGuard {
    bool registered = false;
    CrateGuard() {
        static const Crate crate;
        registered = b::register_exporter(crate);
    }
    ~CrateGuard() {
        if (registered) b::unregister_exporter("crate");
    }
    CrateGuard(const CrateGuard&) = delete;
    CrateGuard& operator=(const CrateGuard&) = delete;
};

struct MountGuard {
    std::string root;
    MountGuard(std::string r, std::shared_ptr<const p::MountedTree> tree) : root(std::move(r)) { p::mount(root, std::move(tree)); }
    ~MountGuard() { p::unmount(root); }
    MountGuard(const MountGuard&) = delete;
    MountGuard& operator=(const MountGuard&) = delete;
};

struct LockTree final : p::MountedTree {
    bool read(std::string_view, std::vector<std::uint8_t>&) const override { return false; }
    bool stat(std::string_view r, p::FileInfo& out) const override {
        out = p::FileInfo{};
        if (!r.empty()) return false;
        out.directory = true;
        return true;
    }
    bool list(std::string_view, std::vector<p::FileInfo>& out) const override { out.clear(); return true; }
};

using StepFn = std::function<bool(bool, const std::string&)>;

bool check_step(bool ok, const std::string& error = {}) {
    if (!ok && !error.empty()) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(ok);
    return ok;
}

std::string seed_hex(std::string_view text) { return jage::core::sha256(text).hex(); }
std::string dev_seed(std::string_view access) { return seed_hex("JAGE development export package key of the " + std::string(access) + " class; published in the engine source"); }

// a runtime built by this engine's commit, or by `commit`
std::string make_runtime(const std::string& dir, const std::string& platform_name, const std::string& commit = b::engine_commit_name()) {
    (void)p::remove_directory(dir);
    JAGE_CHECK(p::create_directories(p::join(dir, "shaders")));
    JAGE_CHECK(p::write_text(p::join(dir, "runtime.json"), "{\"platform\": \"" + platform_name + "\", \"version\": \"" + b::engine_version_name() + "\", \"commit\": \"" + commit + "\", \"shaders\": \"precompiled\", \"graphics\": \"none\"}\n"));
    JAGE_CHECK(p::write_text(p::join(dir, "jage-player"), std::string(70000, 'p') + "stand-in player"));
    JAGE_CHECK(p::write_text(p::join(dir, "shaders/common.slang"), "// shader\n"));
    JAGE_CHECK(p::write_text(p::join(dir, "shaders-list.txt"), "common\n"));
    JAGE_CHECK(p::write_text(p::join(dir, "runtime-notices.json"), R"({"version": 1, "platform": ")" + platform_name + R"(", "entries": [{"name": "Crate SDK", "feature": "", "text": "crate licence\n"}]})"));
    return dir;
}

std::vector<std::uint8_t> bytes_of(const std::string& path) {
    std::vector<std::uint8_t> out;
    JAGE_CHECK(p::read_file(path, out));
    return out;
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
    std::sort(entries.begin(), entries.end(), [](const b::ZipEntry& x, const b::ZipEntry& y) { return x.name < y.name; });
    change(entries);
    std::vector<std::uint8_t> zip;
    return check_step(b::write_zip(entries, zip, error) && p::write_file(to, zip), error);
}

b::ZipEntry* find_entry(std::vector<b::ZipEntry>& entries, std::string_view name) {
    for (b::ZipEntry& e : entries) if (e.name == name) return &e;
    JAGE_CHECK(false);
    return nullptr;
}

// the manifest changed by `edit` and signed again with `seed`
void resign(std::vector<b::ZipEntry>& entries, const std::function<void(std::string&)>& edit, const std::string& seed) {
    b::ZipEntry* m = find_entry(entries, b::kArchiveNames.manifest);
    b::ZipEntry* sig_entry = find_entry(entries, b::kArchiveNames.signature);
    if (m == nullptr || sig_entry == nullptr) return;
    std::string text(m->data.begin(), m->data.end());
    edit(text);
    m->data.assign(text.begin(), text.end());
    b::SigningKey key;
    if (!check_step(b::SigningKey::from_hex(seed, key))) return;
    const std::size_t named = text.find("\"class\": \"");
    const std::string access = named == std::string::npos ? std::string() : text.substr(named + 10, text.find('"', named + 10) - named - 10);
    const std::string sig = key.sign_hex(m->data) + " " + access + "\n";
    sig_entry->data.assign(sig.begin(), sig.end());
}

void replace(std::string& text, std::string_view from, std::string_view to) {
    const std::size_t at = text.find(from);
    JAGE_CHECK(at != std::string::npos);
    if (at != std::string::npos) text.replace(at, from.size(), to);
}

std::string install_error(const std::string& archive, const std::string& home, const std::string& key_file = {}, const std::string& platform_name = {}) {
    b::ExportInstallOptions o;
    o.from = archive;
    o.home = home;
    o.key_file = key_file;
    o.platform = platform_name;
    b::InstalledExport x;
    std::string error;
    JAGE_CHECK(!b::install_export(o, x, error));
    return error;
}

std::string make_project(const std::string& root) {
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(root, "Crated", error));
    JAGE_CHECK(p::create_directories(p::join(root, "assets/data")) && p::write_text(p::join(root, "assets/data/table.txt"), "row\n"));
    return root;
}

// every file below a folder with its bytes
std::vector<std::pair<std::string, std::vector<std::uint8_t>>> tree_of(const std::string& dir, const std::string& rel = {}) {
    std::vector<std::pair<std::string, std::vector<std::uint8_t>>> out;
    std::vector<p::FileInfo> entries;
    if (!check_step(p::list_directory(rel.empty() ? dir : p::join(dir, rel), entries))) return out;
    for (const p::FileInfo& e : entries) {
        const std::string r = rel.empty() ? e.name : rel + "/" + e.name;
        if (e.directory) { auto sub = tree_of(dir, r); out.insert(out.end(), sub.begin(), sub.end()); }
        else out.emplace_back(r, bytes_of(p::join(dir, r)));
    }
    return out;
}

// a variable of this process set for a scope, restored after it
struct EnvVar {
    EnvVar(std::string name, const std::string& value) : name_(std::move(name)) { had_ = p::get_env(name_, before_); JAGE_CHECK(p::set_env(name_, value)); }
    ~EnvVar() { if (had_) (void)p::set_env(name_, before_); else (void)p::unset_env(name_); }
    EnvVar(const EnvVar&) = delete;
    EnvVar& operator=(const EnvVar&) = delete;
    std::string name_, before_;
    bool had_ = false;
};

bool run_export_package_flow(const std::string& dir, const std::string& commit, const StepFn& step) {
    CrateGuard crate;
    DirGuard cleanup(dir);
    if (!step(crate.registered, "cannot register crate exporter")) return false;
    const std::string runtime = make_runtime(p::join(dir, "runtime"), "crate", commit), home = p::join(dir, "home");
    b::ExportPackOptions po;
    po.runtime = runtime;
    po.out = p::join(dir, "a/crate.jageexport");
    po.signing_key = dev_seed("public");
    b::ExportPackResult first, second;
    std::string error;
    if (!step(b::pack_export(po, first, error), error)) return false;
    // the manifest: the runtime's platform and commit, bound to that commit, every desktop host (the player draws nothing), the tools, every file
    const b::ExportManifest& m = first.manifest;
    JAGE_CHECK(m.kind == "export" && m.platform == "crate" && m.display_name == "Crate" && m.family == "console" && m.graphics == "none" && m.engine_commit == commit);
    JAGE_CHECK(m.engine_version == b::engine_version_name() && m.compatible_from.empty() && m.compatible_below.empty() && m.access == "public");
    JAGE_CHECK((m.hosts == std::vector<std::string>{"macos", "windows", "linux"}) && m.tools.size() == 1 && m.tools[0].name == "Crate packer" && first.signing == "development");
    // in byte order of the whole path, which a walk of the folder does not give: shaders-list.txt before shaders/
    std::vector<std::string> paths;
    for (const b::ExportFile& f : m.files) paths.push_back(f.path);
    JAGE_CHECK((paths == std::vector<std::string>{"runtime/jage-player", "runtime/runtime-notices.json", "runtime/runtime.json", "runtime/shaders-list.txt", "runtime/shaders/common.slang"}));
    // packed twice, the same bytes
    po.out = p::join(dir, "b/crate.jageexport");
    if (!step(b::pack_export(po, second, error), error)) return false;
    JAGE_CHECK(bytes_of(first.archive) == bytes_of(second.archive) && first.sha256 == second.sha256);
    // into a folder feed: the archive by platform, version and commit, the index naming it with its size, hash and number
    po.out.clear();
    po.feed = p::join(dir, "feed");
    b::ExportPackResult fed;
    const std::string file = "crate-" + b::engine_version_name() + "+" + commit + ".jageexport";
    if (!step(b::pack_export(po, fed, error), error)) return false;
    JAGE_CHECK(fed.archive == p::join(po.feed, file) && bytes_of(fed.archive) == bytes_of(first.archive));
    std::vector<b::FeedEntry> feed;
    if (!step(b::read_feed(po.feed, feed, error) && feed.size() == 1, error)) return false;
    JAGE_CHECK(feed[0].kind == "export" && feed[0].platform == "crate" && feed[0].engine_commit == commit);
    JAGE_CHECK(feed[0].sha256 == first.sha256 && feed[0].size == first.size && feed[0].sequence == 1 && feed[0].compatible_from.empty());
    if (!step(b::pack_export(po, fed, error) && b::read_feed(po.feed, feed, error) && feed.size() == 1, error)) return false;
    JAGE_CHECK(feed[0].sequence == 2);

    // installed from the archive: per engine commit and platform below the home, the signed manifest beside the runtime
    b::ExportInstallOptions io;
    io.from = first.archive;
    io.home = home;
    b::InstalledExport x;
    if (!step(b::install_export(io, x, error), error)) return false;
    JAGE_CHECK(x.folder == p::join(p::join(home, b::engine_commit_name()), "crate") && x.signing == "development");
    JAGE_CHECK(bytes_of(p::join(x.runtime, "jage-player")) == bytes_of(p::join(runtime, "jage-player")) && p::exists(p::join(x.folder, std::string(b::kArchiveNames.manifest))));
    std::vector<b::InstalledExport> list;
    std::vector<std::string> problems, mismatches;
    if (!step(b::list_exports(home, list, problems, error) && list.size() == 1, error)) return false;
    JAGE_CHECK(problems.empty() && list[0].manifest.platform == "crate");
    JAGE_CHECK(b::verify_export(home, "crate", x, mismatches, error) && mismatches.empty());
    JAGE_CHECK(b::verify_export_archive(first.archive, {}, home, x, mismatches, error) && mismatches.empty());

    // jage build without --runtime finds the installed package and writes the bytes --runtime writes
    const std::string project = make_project(p::join(dir, "project"));
    b::BuildOptions bo;
    bo.project = project;
    bo.platform = "crate";
    bo.out = p::join(dir, "out-runtime");
    bo.runtime = runtime;
    b::BuildResult direct, through;
    if (!step(listed_build(bo, direct, error), error)) return false;
    {
        const EnvVar env("JAGE_EXPORT_HOME", home);
        bo.runtime.clear();
        bo.out = p::join(dir, "out-package");
        if (!step(listed_build(bo, through, error), error)) return false;
        JAGE_CHECK(through.build_id == direct.build_id);
        JAGE_CHECK(!through.report.empty() && !through.report_lines.empty() && through.report[0].first == "export_package" && has(through.report_lines[0], "runtime from the export package crate"));
        JAGE_CHECK(tree_of(p::join(dir, "out-runtime")) == tree_of(p::join(dir, "out-package")));
        // removed, the platform has no runtime: the error names both ways to add one
        if (!step(b::remove_export(home, "crate", error), error)) return false;
        JAGE_CHECK(!p::exists(x.folder));
        b::BuildResult none;
        JAGE_CHECK(!listed_build(bo, none, error) && has(error, "no player runtime for crate") && has(error, "jage export install") && has(error, home));
        // from the folder feed: the platform named, the index's hash checked first
        io.from = po.feed;
        io.platform = "crate";
        if (!step(b::install_export(io, x, error), error)) return false;
        if (!step(listed_build(bo, through, error), error)) return false;
        JAGE_CHECK(through.build_id == direct.build_id);
    }
    return true;
}

}  // namespace

JAGE_TEST(export_package, a_package_packs_to_the_same_bytes_installs_from_a_file_and_a_feed_and_jage_build_takes_it) {
    const jage::test::TempDir dir("export-package", false);
    (void)run_export_package_flow(dir.path(), b::engine_commit_name(), check_step);
}

JAGE_TEST(export_package, a_range_compares_engine_versions_by_semver_precedence_prereleases_included) {
    JAGE_CHECK(!b::engine_version_in_range("0.2.0-dev", "0.2.0", "0.3.0"));
    JAGE_CHECK(b::engine_version_in_range("0.2.0", "0.2.0", "0.3.0"));
    JAGE_CHECK(b::engine_version_in_range("0.3.0-dev", "0.2.0", "0.3.0"));
}

JAGE_TEST(export_package, a_refused_pack_outside_a_checkout_fails_cleanly_without_crashing) {
    const jage::test::TempDir dir("export-package-no-checkout", false);
    std::string reason;
    const bool ok = run_export_package_flow(dir.path(), "unknown", [&](bool passed, const std::string& err) {
        if (!passed && reason.empty()) reason = err;
        return passed;
    });
    JAGE_CHECK(!ok && has(reason, "built outside a checkout"));
}

JAGE_TEST(export_package, a_changed_byte_a_foreign_or_missing_key_another_engine_an_unknown_class_or_host_is_refused_with_its_reason) {
    CrateGuard crate;
    const jage::test::TempDir dir_tmp_1("export-refusals", false);
    const std::string& dir = dir_tmp_1.path();
    DirGuard cleanup(dir);
    if (!check_step(crate.registered, "cannot register crate exporter")) return;
    const std::string runtime = make_runtime(p::join(dir, "runtime"), "crate"), home = p::join(dir, "home");
    b::ExportPackOptions po;
    po.runtime = runtime;
    po.out = p::join(dir, "good.jageexport");
    po.signing_key = dev_seed("public");
    b::ExportPackResult good;
    std::string error;
    if (!check_step(b::pack_export(po, good, error), error)) return;
    const std::string bad = p::join(dir, "bad.jageexport");

    // a changed byte of a file: refused naming the file
    if (!rezip(good.archive, bad, [](std::vector<b::ZipEntry>& e) {
            if (b::ZipEntry* f = find_entry(e, "runtime/jage-player"); f != nullptr && f->data.size() > 100) f->data[100] ^= 1;
        })) return;
    JAGE_CHECK(has(install_error(bad, home), "does not match its signed manifest: runtime/jage-player does not match the manifest"));
    // a changed byte of the manifest, and a manifest signed with a key the class does not have
    if (!rezip(good.archive, bad, [](std::vector<b::ZipEntry>& e) {
            if (b::ZipEntry* m = find_entry(e, b::kArchiveNames.manifest); m != nullptr && !m->data.empty()) m->data.back() = ' ';
        })) return;
    JAGE_CHECK(has(install_error(bad, home), "does not verify with the key of class public") && has(install_error(bad, home), "changed after signing or signed with another key"));
    if (!rezip(good.archive, bad, [](std::vector<b::ZipEntry>& e) { resign(e, [](std::string&) {}, seed_hex("a key of nobody's")); })) return;
    JAGE_CHECK(has(install_error(bad, home), "does not verify with the key of class public"));
    // another engine version: the range said with this engine's version
    po.compatible = "0.0.1.." + b::engine_version_name();
    po.out = p::join(dir, "past.jageexport");
    b::ExportPackResult past;
    if (check_step(b::pack_export(po, past, error), error))
        JAGE_CHECK(has(install_error(past.archive, home), "is for engine 0.0.1 up to below " + b::engine_version_name() + ", this engine is " + std::string(jage::core::version_string())));
    po.compatible = minor_after(1) + ".." + minor_after(2);
    po.out = p::join(dir, "future.jageexport");
    b::ExportPackResult future;
    if (check_step(b::pack_export(po, future, error), error))
        JAGE_CHECK(has(install_error(future.archive, home), "is for engine " + minor_after(1) + " up to below " + minor_after(2)));
    po.compatible = "0.3.0..0.2.0";
    JAGE_CHECK(!b::pack_export(po, future, error) && has(error, "--compatible takes <from>..<below>"));
    po.compatible.clear();
    // an unknown class, before any key is looked for
    if (!rezip(good.archive, bad, [](std::vector<b::ZipEntry>& e) { resign(e, [](std::string& t) { replace(t, "\"class\": \"public\"", "\"class\": \"secret\""); }, dev_seed("public")); })) return;
    JAGE_CHECK(has(install_error(bad, home), "the access class secret is unknown"));
    // a host the package does not build on
    po.hosts = {b::host_platform() == "linux" ? "macos" : "linux"};
    po.out = p::join(dir, "elsewhere.jageexport");
    b::ExportPackResult elsewhere;
    if (check_step(b::pack_export(po, elsewhere, error), error))
        JAGE_CHECK(has(install_error(elsewhere.archive, home), "; this machine is " + b::host_platform()));
    po.hosts = {"crate"};
    JAGE_CHECK(!b::pack_export(po, elsewhere, error) && has(error, "--host crate is no desktop system"));
    po.hosts.clear();
    // an entry the manifest does not list, a listed file the archive lacks, a path out of the package
    if (!rezip(good.archive, bad, [](std::vector<b::ZipEntry>& e) { e.push_back(b::ZipEntry{"runtime/extra.so", {1, 2, 3}, false}); })) return;
    JAGE_CHECK(has(install_error(bad, home), "runtime/extra.so is not in the manifest"));
    if (!rezip(good.archive, bad, [](std::vector<b::ZipEntry>& e) { std::erase_if(e, [](const b::ZipEntry& x) { return x.name == "runtime/shaders/common.slang"; }); })) return;
    JAGE_CHECK(has(install_error(bad, home), "runtime/shaders/common.slang is missing"));
    if (!rezip(good.archive, bad, [](std::vector<b::ZipEntry>& e) { resign(e, [](std::string& t) { replace(t, "runtime/shaders/common.slang", "runtime/../common.slang"); }, dev_seed("public")); })) return;
    JAGE_CHECK(has(install_error(bad, home), "is runtime/../common.slang, no path below runtime/"));
    // no exporter for the platform, at pack and at install
    const std::string nowhere = make_runtime(p::join(dir, "nowhere"), "nowhere");
    po.runtime = nowhere;
    JAGE_CHECK(!b::pack_export(po, elsewhere, error) && has(error, "is for nowhere, which no exporter of this jage builds"));
    po.runtime = runtime;
    if (!rezip(good.archive, bad, [](std::vector<b::ZipEntry>& e) { resign(e, [](std::string& t) { replace(t, "\"platform\": \"crate\"", "\"platform\": \"nowhere\""); }, dev_seed("public")); })) return;
    JAGE_CHECK(has(install_error(bad, home), "this jage has no exporter for nowhere"));
    // a key the engine does not trust for the public class is refused at pack, and a key file for an engine class at install
    po.signing_key = seed_hex("a key of nobody's");
    JAGE_CHECK(!b::pack_export(po, elsewhere, error) && has(error, "for the public class and would not install a package signed with"));
    po.signing_key = dev_seed("public");
    // an archive that is no zip, and a feed whose index names other bytes than the file has
    JAGE_CHECK(p::write_text(bad, "no zip"));
    JAGE_CHECK(has(install_error(bad, home), "no zip"));
    po.out.clear();
    po.feed = p::join(dir, "feed");
    b::ExportPackResult fed;
    if (!check_step(b::pack_export(po, fed, error), error)) return;
    if (!rezip(fed.archive, fed.archive, [](std::vector<b::ZipEntry>& e) { std::reverse(e.begin(), e.end()); })) return;
    JAGE_CHECK(has(install_error(po.feed, home, {}, "crate"), "with another size or SHA-256 than the file has"));
    JAGE_CHECK(has(install_error(po.feed, home, {}, "nowhere"), "has no package of nowhere for engine"));
    JAGE_CHECK(has(install_error(po.feed, home), "a folder feed installs a platform"));
}

// A runtime that carries its system's C library is linked against on other systems, which need that system's NativeAOT pack in the package too.
JAGE_TEST(export_package, a_runtime_with_a_c_library_packs_only_with_the_nativeaot_pack_other_systems_link_with) {
    const jage::test::TempDir dir_tmp("export-native-pack", false);
    const std::string runtime = make_runtime(p::join(dir_tmp.path(), "runtime"), b::host_platform());
    b::ExportPackOptions po;
    po.runtime = runtime;
    po.out = p::join(dir_tmp.path(), "own.jageexport");
    po.signing_key = dev_seed("public");
    b::ExportPackResult r;
    std::string error;
    if (!check_step(b::pack_export(po, r, error), error)) return;
    JAGE_CHECK(p::create_directories(p::join(runtime, "sysroot")) && p::write_text(p::join(runtime, "sysroot/version.txt"), "glibc 2.31\n"));
    JAGE_CHECK(!b::pack_export(po, r, error) && has(error, "this engine has no microsoft.netcore.app.runtime.nativeaot."));
    JAGE_CHECK(p::create_directories(p::join(runtime, "nuget")) && p::write_text(p::join(runtime, "nuget/pack.nupkg"), "stand-in pack"));
    if (!check_step(b::pack_export(po, r, error), error)) return;
    b::ZipTree tree;
    JAGE_CHECK(tree.open(r.archive, "", error) && std::ranges::count(tree.names(), std::string("runtime/nuget/pack.nupkg")) == 1);
}

JAGE_TEST(export_package, a_package_is_bound_to_its_runtimes_engine_commit_and_a_stated_range_admits_another_commit) {
    CrateGuard crate;
    const jage::test::TempDir dir_tmp_2("export-binding", false);
    const std::string& dir = dir_tmp_2.path();
    DirGuard cleanup(dir);
    if (!check_step(crate.registered, "cannot register crate exporter")) return;
    const std::string home = p::join(dir, "home"), own = b::engine_commit_name();
    const std::string other = make_runtime(p::join(dir, "other"), "crate", "0123456789ab"), third = make_runtime(p::join(dir, "third"), "crate", "fedcba987654");
    const std::string runtime = make_runtime(p::join(dir, "runtime"), "crate");
    b::ExportPackOptions po;
    po.runtime = other;
    po.out = p::join(dir, "bound.jageexport");
    po.signing_key = dev_seed("public");
    b::ExportPackResult r;
    std::string error;
    // the runtime of another commit: bound to it, so this engine refuses it naming both commits
    if (!check_step(b::pack_export(po, r, error), error)) return;
    JAGE_CHECK(r.manifest.engine_commit == "0123456789ab" && r.manifest.compatible_from.empty());
    JAGE_CHECK(has(install_error(r.archive, home), "is bound to engine commit 0123456789ab, this engine is " + std::string(jage::core::version_string()) + ": install the package of commit " + own));
    // a runtime built outside a checkout names no commit: it packs only with a range
    po.runtime = make_runtime(p::join(dir, "unknown"), "crate", "unknown");
    JAGE_CHECK(!b::pack_export(po, r, error) && has(error, "names no engine commit (built outside a checkout)"));
    // a stated range admits this engine although the runtime is of another commit, and jage build takes it
    po.runtime = other;
    po.compatible = b::engine_version_name() + ".." + minor_after(1);
    po.out = p::join(dir, "ranged.jageexport");
    if (!check_step(b::pack_export(po, r, error), error)) return;
    JAGE_CHECK(r.manifest.engine_commit == "0123456789ab" && r.manifest.compatible_from == b::engine_version_name() && r.manifest.compatible_below == minor_after(1));
    b::ExportInstallOptions io;
    io.from = r.archive;
    io.home = home;
    b::InstalledExport x;
    if (!check_step(b::install_export(io, x, error), error)) return;
    JAGE_CHECK(x.folder == p::join(p::join(home, own), "crate") && x.manifest.compatible_from == b::engine_version_name());
    const std::string project = make_project(p::join(dir, "project"));
    b::BuildOptions bo;
    bo.project = project;
    bo.platform = "crate";
    bo.out = p::join(dir, "out");
    b::BuildResult built;
    {
        const EnvVar env("JAGE_EXPORT_HOME", home);
        if (!check_step(listed_build(bo, built, error), error)) return;
        JAGE_CHECK(!built.report.empty() && !built.report_lines.empty() && built.report[0].first == "export_package" && has(built.report_lines[0], b::engine_version_name() + "+0123456789ab"));
    }
    // a feed: the package bound to this commit comes before a newer one with a range
    po.out.clear();
    po.feed = p::join(dir, "feed");
    po.compatible.clear();
    po.runtime = runtime;
    if (!check_step(b::pack_export(po, r, error), error)) return;
    po.runtime = third;
    po.compatible = b::engine_version_name() + ".." + minor_after(1);
    if (!check_step(b::pack_export(po, r, error), error)) return;
    io.from = po.feed;
    io.platform = "crate";
    if (!check_step(b::install_export(io, x, error), error)) return;
    JAGE_CHECK(x.manifest.engine_commit == own && x.manifest.compatible_from.empty());
    // of several with a range, the newest
    po.feed = p::join(dir, "feed2");
    po.runtime = other;
    if (!check_step(b::pack_export(po, r, error), error)) return;
    po.runtime = third;
    if (!check_step(b::pack_export(po, r, error), error)) return;
    io.from = po.feed;
    if (!check_step(b::install_export(io, x, error), error)) return;
    JAGE_CHECK(x.manifest.engine_commit == "fedcba987654");
    // --keep 1: the older package of the platform leaves the index and the folder
    po.feed = p::join(dir, "feed3");
    po.keep = 1;
    po.runtime = other;
    b::ExportPackResult older;
    if (!check_step(b::pack_export(po, older, error) && p::exists(older.archive), error)) return;
    po.runtime = third;
    if (!check_step(b::pack_export(po, r, error), error)) return;
    std::vector<b::FeedEntry> feed;
    const bool released = b::engine_version_name().find('-') == std::string::npos;  // a feed keeps every release, and an engine built on a release tag packs one
    if (!check_step(b::read_feed(po.feed, feed, error) && feed.size() == (released ? 2 : 1), error)) return;
    JAGE_CHECK(feed.back().engine_commit == "fedcba987654" && feed.back().sequence == 2 && p::exists(older.archive) == released);
    // archives packed elsewhere added to a feed: verified, copied under their feed name, numbered after the others
    std::vector<b::FeedEntry> added;
    const std::vector<std::string> archives{p::join(dir, "bound.jageexport")};
    if (!check_step(b::add_to_feed(po.feed, archives, {}, 0, added, error) && added.size() == 1, error)) return;
    JAGE_CHECK(added[0].sequence == 3 && added[0].engine_commit == "0123456789ab");
    JAGE_CHECK(p::exists(p::join(po.feed, "crate-" + b::engine_version_name() + "+0123456789ab.jageexport")));
    if (!rezip(archives[0], p::join(dir, "changed.jageexport"), [](std::vector<b::ZipEntry>& e) {
            if (b::ZipEntry* f = find_entry(e, "runtime/jage-player"); f != nullptr && f->data.size() > 3) f->data[3] ^= 1;
        })) return;
    const std::vector<std::string> changed{p::join(dir, "changed.jageexport")};
    JAGE_CHECK(!b::add_to_feed(po.feed, changed, {}, 0, added, error) && has(error, "does not match its signed manifest: runtime/jage-player"));
}

JAGE_TEST(export_package, a_vendor_class_installs_only_with_its_key_file_and_the_build_verifies_the_installed_files_again) {
    CrateGuard crate;
    const jage::test::TempDir dir_tmp_3("export-vendor", false);
    const std::string& dir = dir_tmp_3.path();
    DirGuard cleanup(dir);
    if (!check_step(crate.registered, "cannot register crate exporter")) return;
    const std::string runtime = make_runtime(p::join(dir, "runtime"), "crate"), home = p::join(dir, "home");
    const std::string vendor_seed = seed_hex("the test vendor's own key");
    b::SigningKey vendor;
    if (!check_step(b::SigningKey::from_hex(vendor_seed, vendor))) return;
    b::ExportPackOptions po;
    po.runtime = runtime;
    po.out = p::join(dir, "vendor.jageexport");
    po.access = "nda:acme";
    b::ExportPackResult r;
    std::string error;
    // no engine holds a vendor class's key: the pipeline names it
    const EnvVar no_key("JAGE_EXPORT_SIGNING_KEY", "");
    JAGE_CHECK(!b::pack_export(po, r, error) && has(error, "signed with that vendor class's key, which no engine holds"));
    po.access = "nda:Acme";
    JAGE_CHECK(!b::pack_export(po, r, error) && has(error, "the access class nda:Acme is unknown"));
    po.access = "nda:acme";
    po.signing_key = vendor_seed;
    if (!check_step(b::pack_export(po, r, error), error)) return;
    JAGE_CHECK(r.signing == "vendor");
    // without the key file, with another vendor's, with an engine class's key passed as a key file
    JAGE_CHECK(has(install_error(r.archive, home), "whose key this engine does not hold: install it with --key-file"));
    const std::string other = p::join(dir, "other.key"), right = p::join(dir, "acme.key");
    JAGE_CHECK(p::write_text(other, b::write_export_key_file({"nda:other", vendor.public_hex(), false})));
    JAGE_CHECK(p::write_text(right, b::write_export_key_file({"nda:acme", vendor.public_hex(), false})));
    JAGE_CHECK(has(install_error(r.archive, home, other), "is the key of nda:other, the package is of nda:acme"));
    const std::string wrong = p::join(dir, "wrong.key");
    JAGE_CHECK(p::write_text(wrong, b::write_export_key_file({"nda:acme", b::export_development_key(b::kKindExport, "public").public_hex(), false})));
    JAGE_CHECK(has(install_error(r.archive, home, wrong), "does not verify with the key of class nda:acme"));
    b::ExportPackOptions pub = po;
    pub.access = "public";
    pub.signing_key = dev_seed("public");
    pub.out = p::join(dir, "public.jageexport");
    b::ExportPackResult pr;
    if (check_step(b::pack_export(pub, pr, error), error))
        JAGE_CHECK(has(install_error(pr.archive, home, right), "which this engine's own key verifies: --key-file carries a vendor class's key"));
    // with its key file: installed, the key kept for the builds after
    b::ExportInstallOptions io;
    io.from = r.archive;
    io.home = home;
    io.key_file = right;
    b::InstalledExport x;
    if (!check_step(b::install_export(io, x, error), error)) return;
    JAGE_CHECK(x.signing == "vendor" && p::exists(p::join(home, "keys/acme.json")));
    const std::string project = make_project(p::join(dir, "project"));
    b::BuildOptions bo;
    bo.project = project;
    bo.platform = "crate";
    bo.out = p::join(dir, "out");
    b::BuildResult built;
    {
        const EnvVar env("JAGE_EXPORT_HOME", home);
        if (!check_step(listed_build(bo, built, error), error)) return;
        // a byte of an installed file changed, a file added to the runtime: the next build refuses, jage export verify names it
        const std::string player = p::join(x.runtime, "jage-player");
        std::vector<std::uint8_t> bytes = bytes_of(player);
        if (!check_step(bytes.size() > 7, "installed jage-player missing or too short")) return;
        bytes[7] ^= 1;
        JAGE_CHECK(p::write_file(player, bytes));
        JAGE_CHECK(!listed_build(bo, built, error) && has(error, "does not verify: runtime/jage-player does not match the manifest; install it again"));
        std::vector<std::string> mismatches;
        JAGE_CHECK(b::verify_export(home, "crate", x, mismatches, error) && mismatches == std::vector<std::string>{"runtime/jage-player does not match the manifest"});
        if (!check_step(b::install_export(io, x, error), error)) return;
        JAGE_CHECK(listed_build(bo, built, error));
        JAGE_CHECK(p::write_text(p::join(x.runtime, "libextra.so"), "added"));
        JAGE_CHECK(!listed_build(bo, built, error) && has(error, "runtime/libextra.so is not in the manifest"));
        if (!check_step(b::install_export(io, x, error), error)) return;
        JAGE_CHECK(listed_build(bo, built, error));
        // the kept key removed: the installed package no longer verifies
        JAGE_CHECK(b::remove_export_key(home, "nda:acme", error) && !p::exists(p::join(home, "keys/acme.json")));
        JAGE_CHECK(!listed_build(bo, built, error) && has(error, "is refused: the package is of class nda:acme, whose key this engine does not hold"));
        JAGE_CHECK(!b::remove_export_key(home, "public", error) && has(error, "--key takes a vendor class"));
    }
}

namespace {

// a plug-in package's inputs: the runtime, the module beside its descriptor, the descriptor naming it for `hosts`
std::string make_plugin(const std::string& dir, const std::string& module, const std::vector<std::string>& hosts, int interface_version = 1, const std::string& platform_name = "parcel") {
    JAGE_CHECK(p::create_directories(dir));
    const std::string file(p::file_name(module));
    JAGE_CHECK(p::write_file(p::join(dir, file), bytes_of(module)));
    std::string modules;
    for (const std::string& h : hosts) modules += std::string(modules.empty() ? "" : ", ") + "\"" + h + "\": \"" + file + "\"";
    const std::string descriptor = p::join(dir, "parcel.json");
    JAGE_CHECK(p::write_text(descriptor, R"({"format": "jage-exporter-plugin", "interface": )" + std::to_string(interface_version) + R"(, "platform": ")" + platform_name +
                                             R"(", "display_name": "Parcel", "family": "console", "modules": {)" + modules + R"(}, "tools": [{"name": "Parcel sealer", "version": "7", "purpose": "seals the image"}]})"));
    return descriptor;
}

std::string marker_text(const std::string& marker) {
    std::string text;
    return p::read_text(marker, text) ? text : std::string();
}

std::string other_desktop() { return b::host_platform() == "linux" ? "macos" : "linux"; }

bool run_export_plugin_build_flow(const std::string& dir, const std::string& commit, bool block_reinstall, const StepFn& step) {
    DirGuard cleanup(dir);
    const std::string marker = p::join(dir, "marker.txt"), home = p::join(dir, "home"), host = b::host_platform();
    const EnvVar env_marker("JAGE_TEST_PLUGIN_MARKER", marker);
    const EnvVar env_home("JAGE_EXPORT_HOME", home);
    const std::string runtime = make_runtime(p::join(dir, "runtime"), "parcel", commit);
    const std::string module_path = "exporter/" + host + "/" + std::string(p::file_name(JAGE_TEST_PARCEL_PLUGIN));
    b::ExportPackOptions po;
    po.runtime = runtime;
    po.signing_key = dev_seed("public");
    po.out = p::join(dir, "parcel.jageexport");
    po.exporter = make_plugin(p::join(dir, "plugin"), JAGE_TEST_PARCEL_PLUGIN, {host});
    b::ExportPackResult good, newer;
    std::string error;
    if (!step(b::pack_export(po, good, error), error)) return false;
    // the second module is of interface version 3, which no host of this jage serves, where its descriptor says 1
    po.out = p::join(dir, "parcel-v3.jageexport");
    po.exporter = make_plugin(p::join(dir, "plugin-v3"), JAGE_TEST_PARCEL_PLUGIN_V3, {host});
    if (!step(b::pack_export(po, newer, error), error)) return false;
    const std::string project = make_project(p::join(dir, "project"));
    b::BuildOptions bo;
    bo.project = project;
    bo.platform = "parcel";
    bo.out = p::join(dir, "out");
    bo.exporter_options = {{"label", "first"}};
    b::BuildResult r;
    // none installed: a runtime folder that holds the module is no place a plug-in loads from
    JAGE_CHECK(p::write_file(p::join(runtime, std::string(p::file_name(JAGE_TEST_PARCEL_PLUGIN))), bytes_of(JAGE_TEST_PARCEL_PLUGIN)));
    bo.runtime = runtime;
    JAGE_CHECK(!listed_build(bo, r, error) && error == "--platform is macos, windows, linux, android, ios or web");
    // on the command line the platform is refused before the plug-in's option it does not know
    const jage::core::Command* cmd = jage::core::find_command("build");
    if (!step(cmd != nullptr, "build command not registered")) return false;
    const std::vector<std::string_view> early{project, "--platform", "parcel", "--out", bo.out, "--label", "early"};
    JAGE_CHECK(jage::core::run_command(*cmd, early) == 1);
    JAGE_CHECK(p::remove_file(p::join(runtime, std::string(p::file_name(JAGE_TEST_PARCEL_PLUGIN)))));
    bo.runtime.clear();
    // installed, then its module changed: the build refuses before loading it
    b::ExportInstallOptions io;
    io.from = good.archive;
    b::InstalledExport x;
    if (!step(b::install_export(io, x, error), error)) return false;
    std::vector<std::uint8_t> module = bytes_of(p::join(x.folder, module_path));
    if (!step(module.size() > 64, "installed plug-in module missing or too short")) return false;
    module[64] ^= 1;
    JAGE_CHECK(p::write_file(p::join(x.folder, module_path), module));
    JAGE_CHECK(!listed_build(bo, r, error) && has(error, "does not verify: " + module_path + " does not match the manifest"));
    JAGE_CHECK(marker_text(marker).empty());
    // a module of a newer interface version is offered both hosts, refuses them, and is refused with the reason and registers nothing
    io.from = newer.archive;
    if (!step(b::install_export(io, x, error), error)) return false;
    JAGE_CHECK(!listed_build(bo, r, error) && has(error, "serves no host of interface versions 1 to 2: install the package built for this engine"));
    JAGE_CHECK(marker_text(marker) == "loaded 3\nloaded 3\n" && b::find_exporter("parcel") == nullptr);

    // the verified package: jage build loads its plug-in before it reads the plug-in's option, and the build goes through every hook it has
    io.from = good.archive;
    const std::string installed_folder = x.folder;
    bool reinstalled = false;
    if (block_reinstall) {
        const MountGuard locked(installed_folder, std::make_shared<LockTree>());
        reinstalled = b::install_export(io, x, error);
    } else {
        reinstalled = b::install_export(io, x, error);
    }
    if (!step(reinstalled, error)) return false;
    const std::string out_cli = p::join(dir, "out-cli");
    const std::vector<std::string_view> args{project, "--platform", "parcel", "--out", out_cli, "--label", "cli"};
    if (!step(jage::core::run_command(*cmd, args) == 0, "jage build through installed plug-in failed")) return false;
    // a module of interface version 1 refuses the host of version 2 and loads with the host of version 1
    JAGE_CHECK(marker_text(marker) == "loaded 3\nloaded 3\nloaded 1\nloaded 1\n");
    const b::Exporter* parcel = b::find_exporter("parcel");
    if (!step(parcel != nullptr, "parcel exporter not registered after build")) return false;
    JAGE_CHECK(parcel->display_name() == "Parcel" && parcel->family() == "console" && !parcel->server() && has(b::exporter_usage(), "parcel (Parcel) [--label <text>]"));
    JAGE_CHECK(parcel->census("macos").refused == "are compiled by the parcel toolchain, which no desktop system has" && parcel->host_tools({}).size() == 1);
    if (!step(listed_build(bo, r, error), error)) return false;
    JAGE_CHECK(r.layout == p::join(bo.out, "image/data") && r.executable == p::join(r.layout, "boot/player.bin") && p::exists(p::join(r.layout, "manifest.json")));
    std::string label, image;
    JAGE_CHECK(p::read_text(p::join(r.layout, "parcel.txt"), label) && label == "first");
    JAGE_CHECK(p::read_text(p::join(bo.out, "parcel.img"), image) && image == "first\n" + r.build_id + "\n" && r.app == p::join(bo.out, "parcel.img"));
    JAGE_CHECK(std::any_of(r.report.begin(), r.report.end(), [](const auto& m) { return m.first == "image"; }) && !r.report_lines.empty() && has(r.report_lines.back(), "parcel image sealed"));
    JAGE_CHECK(std::any_of(r.stages.begin(), r.stages.end(), [](const b::BuildStage& s) { return s.name == "image"; }));
    JAGE_CHECK(p::read_text(p::join(out_cli, "parcel.img"), image) && image.starts_with("cli\n"));
    b::VerifyReport v;
    JAGE_CHECK(b::verify_build(r.layout, b::trusted_manifest_key(), v, error) && v.mismatches.empty());
    // its own option is its own to check; an incremental build writes no layout file; the module loaded once
    bo.exporter_options.clear();
    JAGE_CHECK(!listed_build(bo, r, error) && error == "a parcel build needs --label");
    bo.exporter_options = {{"label", "first"}};
    JAGE_CHECK(listed_build(bo, r, error) && r.files_written == 0 && marker_text(marker) == "loaded 3\nloaded 3\nloaded 1\nloaded 1\n");
    return true;
}

}  // namespace

JAGE_TEST(export_plugin, a_descriptor_packs_the_platforms_exporter_and_a_package_whose_plugin_is_unsigned_foreign_tampered_or_of_another_version_is_refused) {
    const jage::test::TempDir dir_tmp_4("export-plugin-pack", false);
    const std::string& dir = dir_tmp_4.path();
    DirGuard cleanup(dir);
    const std::string marker = p::join(dir, "marker.txt");
    const EnvVar env("JAGE_TEST_PLUGIN_MARKER", marker);
    const std::string runtime = make_runtime(p::join(dir, "runtime"), "parcel"), home = p::join(dir, "home"), host = b::host_platform();
    const std::string module_name(p::file_name(JAGE_TEST_PARCEL_PLUGIN));
    b::ExportPackOptions po;
    po.runtime = runtime;
    po.out = p::join(dir, "parcel.jageexport");
    po.signing_key = dev_seed("public");
    b::ExportPackResult r;
    std::string error;
    // without a plug-in a platform the engine does not build is refused, with one the manifest names its module per host
    JAGE_CHECK(!b::pack_export(po, r, error) && has(error, "which no exporter of this jage builds") && has(error, "name its plug-in with --exporter"));
    po.exporter = make_plugin(p::join(dir, "plugin"), JAGE_TEST_PARCEL_PLUGIN, {host});
    if (!check_step(b::pack_export(po, r, error), error)) return;
    JAGE_CHECK(r.manifest.display_name == "Parcel" && r.manifest.family == "console" && r.manifest.plugin_interface == 1);
    JAGE_CHECK((r.manifest.hosts == std::vector<std::string>{host}) && r.manifest.tools.size() == 1 && r.manifest.tools[0].name == "Parcel sealer");
    const std::string module_path = "exporter/" + host + "/" + module_name;
    JAGE_CHECK(r.manifest.plugins.size() == 1 && r.manifest.plugins[0].first == host && r.manifest.plugins[0].second == module_path && !r.manifest.files.empty() && r.manifest.files[0].path == module_path);
    b::InstalledExport x;
    std::vector<std::string> mismatches;
    JAGE_CHECK(b::verify_export_archive(r.archive, {}, home, x, mismatches, error) && mismatches.empty());

    // a descriptor of another interface, of another platform, without its module, for a system that is no desktop, for a platform the engine builds
    po.out = p::join(dir, "refused.jageexport");
    po.exporter = make_plugin(p::join(dir, "v3"), JAGE_TEST_PARCEL_PLUGIN, {host}, 3);
    JAGE_CHECK(!b::pack_export(po, r, error) && has(error, "names interface version 3, this jage packs versions 1 to 2"));
    po.exporter = make_plugin(p::join(dir, "other"), JAGE_TEST_PARCEL_PLUGIN, {host}, 1, "crate");
    JAGE_CHECK(!b::pack_export(po, r, error) && has(error, "is of crate, the runtime of parcel"));
    po.exporter = make_plugin(p::join(dir, "missing"), JAGE_TEST_PARCEL_PLUGIN, {host});
    JAGE_CHECK(p::remove_file(p::join(p::join(dir, "missing"), module_name)) && !b::pack_export(po, r, error) && has(error, "which is no file"));
    po.exporter = make_plugin(p::join(dir, "console"), JAGE_TEST_PARCEL_PLUGIN, {"android"});
    JAGE_CHECK(!b::pack_export(po, r, error) && has(error, "names a module for android, no desktop system"));
    po.exporter = make_plugin(p::join(dir, "builtin"), JAGE_TEST_PARCEL_PLUGIN, {host}, 1, host);
    po.runtime = make_runtime(p::join(dir, "host-runtime"), host);
    JAGE_CHECK(!b::pack_export(po, r, error) && has(error, "this jage builds " + host + " itself"));
    po.runtime = runtime;
    po.exporter = make_plugin(p::join(dir, "elsewhere"), JAGE_TEST_PARCEL_PLUGIN, {other_desktop()});
    b::ExportPackResult elsewhere;
    if (check_step(b::pack_export(po, elsewhere, error), error))
        JAGE_CHECK(has(install_error(elsewhere.archive, home), "carries no exporter plug-in for " + host));

    // tampered, unsigned, foreign-signed, another interface, a platform the engine builds: refused at the install, and nothing was loaded
    const std::string good = p::join(dir, "parcel.jageexport"), bad = p::join(dir, "bad.jageexport");
    if (!rezip(good, bad, [&](std::vector<b::ZipEntry>& e) {
            if (b::ZipEntry* f = find_entry(e, module_path); f != nullptr && f->data.size() > 64) f->data[64] ^= 1;
        })) return;
    JAGE_CHECK(has(install_error(bad, home), module_path + " does not match the manifest"));
    if (!rezip(good, bad, [](std::vector<b::ZipEntry>& e) { std::erase_if(e, [](const b::ZipEntry& z) { return z.name == b::kArchiveNames.signature; }); })) return;
    JAGE_CHECK(has(install_error(bad, home), "is no export package: it holds no jage-export.json and jage-export.sig"));
    if (!rezip(good, bad, [](std::vector<b::ZipEntry>& e) { resign(e, [](std::string&) {}, seed_hex("a key of nobody's")); })) return;
    JAGE_CHECK(has(install_error(bad, home), "does not verify with the key of class public"));
    if (!rezip(good, bad, [](std::vector<b::ZipEntry>& e) { resign(e, [](std::string& t) { replace(t, "\"interface\": 1", "\"interface\": 3"); }, dev_seed("public")); })) return;
    JAGE_CHECK(has(install_error(bad, home), "carries an exporter plug-in of interface version 3, this jage loads versions 1 to 2"));
    if (!rezip(good, bad, [&](std::vector<b::ZipEntry>& e) { resign(e, [&](std::string& t) { replace(t, "\"platform\": \"parcel\"", "\"platform\": \"" + host + "\""); }, dev_seed("public")); })) return;
    JAGE_CHECK(has(install_error(bad, home), "carries an exporter plug-in, and this jage builds " + host + " itself"));
    JAGE_CHECK(marker_text(marker).empty());
}

// runs before the full plug-in load test so the parcel exporter is not yet registered in this process
JAGE_TEST(export_plugin, a_failed_reinstall_of_an_exporter_plugin_fails_cleanly_without_crashing) {
    const jage::test::TempDir no_co("export-plugin-no-checkout", false);
    std::string pack_reason;
    const bool packed = run_export_plugin_build_flow(no_co.path(), "unknown", false, [&](bool passed, const std::string& err) {
        if (!passed && pack_reason.empty()) pack_reason = err;
        return passed;
    });
    JAGE_CHECK(!packed && has(pack_reason, "built outside a checkout"));

    const jage::test::TempDir reinstall("export-plugin-reinstall-fail", false);
    std::string reinstall_reason;
    const bool reinstalled = run_export_plugin_build_flow(reinstall.path(), b::engine_commit_name(), true, [&](bool passed, const std::string& err) {
        if (!passed && reinstall_reason.empty()) reinstall_reason = err;
        return passed;
    });
    JAGE_CHECK(!reinstalled && has(reinstall_reason, "cannot replace the installed") && has(reinstall_reason, "renaming "));
}

JAGE_TEST(export_plugin, the_plugin_of_an_installed_verified_package_builds_its_layout_and_no_other_path_loads_one) {
    const jage::test::TempDir dir("export-plugin-build", false);
    (void)run_export_plugin_build_flow(dir.path(), b::engine_commit_name(), false, check_step);
}

// jage doctor --platform of a plug-in's platform: version 2 answers its findings through probe_host, version 1 loads and reports no check
JAGE_TEST(export_plugin, doctor_reads_the_host_findings_of_a_version_2_plugin_and_reports_no_check_for_version_1) {
    const jage::test::TempDir temp("export-plugin-doctor", false);
    const std::string dir = temp.path(), host = b::host_platform();
    const std::string runtime = make_runtime(p::join(dir, "runtime"), "parcel");
    std::string folder_v2;
    const auto installed = [&](const std::string& name, const char* module) {
        b::ExportPackOptions po;
        po.runtime = runtime;
        po.signing_key = dev_seed("public");
        po.out = p::join(dir, name + ".jageexport");
        po.exporter = make_plugin(p::join(dir, name), module, {host}, name == "v2" ? 2 : 1);
        b::ExportPackResult r;
        b::ExportInstallOptions io;
        io.home = p::join(dir, "home-" + name);
        io.from = po.out;
        b::InstalledExport x;
        std::string error;
        JAGE_CHECK(b::pack_export(po, r, error) && r.manifest.plugin_interface == (name == "v2" ? 2u : 1u));
        JAGE_CHECK(b::install_export(io, x, error));
        if (name == "v2") folder_v2 = x.folder;
        return io.home;
    };
    const std::string v1 = installed("v1", JAGE_TEST_PARCEL_PLUGIN), v2 = installed("v2", JAGE_TEST_PARCEL_PLUGIN_V2);
    const auto doctor = [&](const std::string& home, const std::string& sealer, std::vector<std::pair<std::string, std::string>> env = {}) {
        env.emplace_back("JAGE_EXPORT_HOME", home);
        if (!sealer.empty()) env.emplace_back("JAGE_TEST_PARCEL_SEALER", sealer);
        const std::vector<std::string_view> args{"doctor", "--platform", "parcel", "--offline"};
        p::ProcessResult r;
        if (!p::run_process(p::ProgramClass::Engine, JAGE_CLI_BINARY, args, r, {}, env)) r.exit_code = -1;
        return r;
    };
    const std::string module_v2 = p::join(folder_v2, "exporter/" + host + "/" + std::string(p::file_name(JAGE_TEST_PARCEL_PLUGIN_V2)));
    p::ProcessResult r = doctor(v2, {});
    JAGE_CHECK(r.exit_code == 1 && has(r.stdout_text, "error   platform.parcel.sealer: no Parcel sealer on this machine") &&
               has(r.stdout_text, "fix: install the Parcel SDK and set JAGE_TEST_PARCEL_SEALER"));
    r = doctor(v2, "/opt/parcel/sealer");
    JAGE_CHECK(r.exit_code == 0 && has(r.stdout_text, "ok      platform.parcel.sealer: Parcel sealer 7 for parcel"));
    // what a host does not read: a bad id and severity, doctor's own id, an id twice; control characters dropped; more than 64 findings
    r = doctor(v2, "malformed");
    JAGE_CHECK(r.exit_code == 1 && has(r.stdout_text, "platform.parcel.plugin-finding: the exporter plug-in answered 3 findings that jage doctor does not read") &&
               has(r.stdout_text, "Sealer Tool") && has(r.stdout_text, "the id tools, which jage doctor reports itself") && has(r.stdout_text, "the id twice twice"));
    JAGE_CHECK(has(r.stdout_text, "warning platform.parcel.escape: red[31m text") && r.stdout_text.find('\x1b') == std::string::npos && r.stdout_text.find('\x07') == std::string::npos &&
               has(r.stdout_text, "fix: fix"));
    r = doctor(v2, "flood");
    JAGE_CHECK(r.exit_code == 1 && has(r.stdout_text, "platform.parcel.part-63") && !has(r.stdout_text, "platform.parcel.part-64") &&
               has(r.stdout_text, "70 findings, of which a host reads the first 64"));
    // the plug-in runs in a child: a hang and a crash end that child, name the plug-in, and the report goes on
    r = doctor(v2, "hang");
    JAGE_CHECK(r.exit_code == 1 && has(r.stdout_text, "error   platform.parcel.tools: the plug-in did not answer within 5 s") && has(r.stdout_text, module_v2) &&
               has(r.stdout_text, "graphics.device"));
    r = doctor(v2, "crash");
    bool crash_named = r.exit_code == 1 && has(r.stdout_text, "error   platform.parcel.tools: the plug-in's check ended with ") && has(r.stdout_text, module_v2) &&
                       has(r.stdout_text, "paths.length");
#if !defined(_WIN32)
    crash_named = crash_named && has(r.stdout_text, "ended with signal 6");
#endif
    if (!crash_named) std::printf("    doctor exit %d:\n%s\n", r.exit_code, r.stdout_text.c_str());
    JAGE_CHECK(crash_named);
#if defined(__linux__)
    // the child writes no core, which a core_pattern helper on a loaded machine would hold past the 5 s
    r = doctor(v2, "dumpable");
    const bool undumpable = r.exit_code == 0 && has(r.stdout_text, "ok      platform.parcel.dumpable: dumpable 0");
    if (!undumpable) std::printf("    doctor exit %d:\n%s\n", r.exit_code, r.stdout_text.c_str());
    JAGE_CHECK(undumpable);
#endif
    // no secret of this process reaches the child: the engine's own, a pack key's prefix, a variable a user named for a password; a vendor SDK's root does
    r = doctor(v2, "environment", {{"JAGE_EXPORT_TOKEN", "secret-1"}, {"JAGE_S3_SECRET_KEY", "secret-2"}, {"JAGE_PACK_KEY_X", "secret-3"}, {"STORE_PASS", "secret-4"},
                                   {"PARCEL_SDK_ROOT", "/opt/parcel"}});
    JAGE_CHECK(r.exit_code == 0 && has(r.stdout_text, "JAGE_EXPORT_TOKEN is []") && has(r.stdout_text, "JAGE_S3_SECRET_KEY is []") && has(r.stdout_text, "JAGE_PACK_KEY_X is []") &&
               has(r.stdout_text, "STORE_PASS is []") && has(r.stdout_text, "PARCEL_SDK_ROOT is [/opt/parcel]") && r.stdout_text.find("secret-") == std::string::npos);
    // a child that writes without end is ended at the answer's limit
    r = doctor(v2, "noisy");
    JAGE_CHECK(r.exit_code == 1 && has(r.stdout_text, "error   platform.parcel.tools: the plug-in's check answered more than 1 MiB and was ended") && has(r.stdout_text, module_v2));
#if !defined(_WIN32)
    // the process a hanging plug-in started ends with it
    const std::string pid_file = p::join(dir, "grandchild.pid");
    r = doctor(v2, "grandchild", {{"JAGE_TEST_PARCEL_PID_FILE", pid_file}});
    std::string pid_text;
    JAGE_CHECK(r.exit_code == 1 && has(r.stdout_text, "the plug-in did not answer within 5 s") && p::read_text(pid_file, pid_text));
    int grandchild = 0;
    (void)std::from_chars(pid_text.data(), pid_text.data() + pid_text.size(), grandchild);
    JAGE_CHECK(grandchild > 0);
    bool gone = false;
    for (const jage::test::HangDeadline wait(30.0); !gone && wait.open();) {
        gone = !p::process_alive(static_cast<std::uint32_t>(grandchild));
        if (!gone) p::sleep_ns(20'000'000);
    }
    JAGE_CHECK(gone);
#endif
    r = doctor(v1, "/opt/parcel/sealer");
    JAGE_CHECK(r.exit_code == 0 && has(r.stdout_text, "ok      platform.parcel.tools: Parcel has no check of this machine's tools: no check") &&
               r.stdout_text.find("platform.parcel.sealer") == std::string::npos);
}

JAGE_TEST(export_package, android_abi_runtimes_pack_and_install_under_distinct_abi_names) {
    const jage::test::TempDir temp("export-android-abis", false);
    const std::string dir = temp.path(), home = p::join(dir, "home"), feed = p::join(dir, "feed");
    const std::string commit = "0123456789ab";
    auto make_android_rt = [&](const std::string& abi) {
        const std::string rt = p::join(dir, "rt-" + abi);
        JAGE_CHECK(p::create_directories(rt));
        JAGE_CHECK(p::write_text(p::join(rt, "runtime.json"),
                                 "{\"platform\":\"android\",\"abi\":\"" + abi + "\",\"family\":\"mobile\",\"graphics\":\"vulkan\",\"commit\":\"" + commit + "\"}\n"));
        JAGE_CHECK(p::write_text(p::join(rt, "libjage_player.so"), "player-" + abi));
        return rt;
    };
    b::ExportPackOptions po;
    po.feed = feed;
    po.compatible = b::engine_version_name() + ".." + minor_after(1);
    po.runtime = make_android_rt("arm64-v8a");
    b::ExportPackResult r64, r32;
    std::string error;
    JAGE_CHECK(b::pack_export(po, r64, error) && r64.manifest.platform == "android-arm64-v8a");
    po.runtime = make_android_rt("armeabi-v7a");
    JAGE_CHECK(b::pack_export(po, r32, error) && r32.manifest.platform == "android-armeabi-v7a");
    JAGE_CHECK(r64.archive != r32.archive && p::exists(r64.archive) && p::exists(r32.archive));
    std::vector<b::FeedEntry> entries;
    JAGE_CHECK(b::read_feed(feed, entries, error) && entries.size() == 2);
    b::ExportInstallOptions io;
    io.home = home;
    io.from = feed;
    b::InstalledExport x64, x32;
    io.platform = "android-arm64-v8a";
    JAGE_CHECK(b::install_export(io, x64, error) && x64.manifest.platform == "android-arm64-v8a");
    io.platform = "android-armeabi-v7a";
    JAGE_CHECK(b::install_export(io, x32, error) && x32.manifest.platform == "android-armeabi-v7a");
    JAGE_CHECK(x64.runtime != x32.runtime);
    b::InstalledExport f64, f32;
    bool found64 = false, found32 = false;
    JAGE_CHECK(b::installed_runtime(home, "android-arm64-v8a", f64, found64, error) && found64);
    JAGE_CHECK(b::installed_runtime(home, "android-armeabi-v7a", f32, found32, error) && found32);
    std::string t64, t32;
    JAGE_CHECK(p::read_text(p::join(f64.runtime, "libjage_player.so"), t64) && t64 == "player-arm64-v8a");
    JAGE_CHECK(p::read_text(p::join(f32.runtime, "libjage_player.so"), t32) && t32 == "player-armeabi-v7a");
}

namespace {

// a release on this machine: the files of one folder over http, each request counted
class ReleaseServer {
public:
    explicit ReleaseServer(std::string folder) : folder_(std::move(folder)) {
        std::string error;
        JAGE_CHECK(server_.listen("127.0.0.1", 0, nullptr, error));
        address = "http://127.0.0.1:" + std::to_string(server_.port()) + "/";
        thread_ = std::thread([this] {
            server_.run([this](const jage::assets::http::Request& q, jage::assets::http::Response& a) {
                ++hits;
                a.status = p::read_file(p::join(folder_, q.path.substr(1)), a.body) ? 200 : 404;
                a.content_type = "application/octet-stream";
            }, {}, {}, [this] { return stopped_.load(); });
        });
    }
    ~ReleaseServer() { stop(); }
    void stop() {
        stopped_ = true;
        if (thread_.joinable()) thread_.join();
    }
    ReleaseServer(const ReleaseServer&) = delete;
    ReleaseServer& operator=(const ReleaseServer&) = delete;
    std::string address;
    std::atomic<int> hits{0};
private:
    std::string folder_;
    jage::assets::http::Server server_;
    std::atomic<bool> stopped_{false};
    std::thread thread_;
};

struct ListGuard {
    explicit ListGuard(const std::string& file) { b::detail::set_player_list_for_test(file); }
    ~ListGuard() { b::detail::set_player_list_for_test({}); }
    ListGuard(const ListGuard&) = delete;
    ListGuard& operator=(const ListGuard&) = delete;
};

b::ExportPackOptions listed_pack(const std::string& runtime, const std::string& out, const std::string& list, const std::string& address) {
    b::ExportPackOptions o;
    o.runtime = runtime;
    o.out = out;
    o.listed = list;
    o.address = address;
    return o;
}

}  // namespace

JAGE_TEST(export_package, a_player_of_the_engines_own_list_installs_without_a_key_and_no_other_engine_or_changed_byte_does) {
    const CrateGuard crate;
    const jage::test::TempDir temp("export-listed", false);
    const std::string dir = temp.path(), home = p::join(dir, "home"), list = p::join(dir, "engine/players.json"), archive = p::join(dir, "crate.jageexport");
    const std::string runtime = make_runtime(p::join(dir, "runtime"), "crate");
    std::string error;
    b::ExportPackResult r, again;
    if (!check_step(b::pack_export(listed_pack(runtime, archive, list, "https://example.org/v1/"), r, error), error)) return;
    JAGE_CHECK(b::pack_export(listed_pack(runtime, p::join(dir, "again/crate.jageexport"), p::join(dir, "again/players.json"), "https://example.org/v1/"), again, error) && again.sha256 == r.sha256);
    JAGE_CHECK(r.signing == "listed" && r.manifest.access == "public");
    b::ExportPackOptions ranged = listed_pack(runtime, archive, list, "https://example.org/v1/");
    ranged.compatible = "0.0.1.." + minor_after(1);
    JAGE_CHECK(!b::pack_export(ranged, again, error) && has(error, "states no range"));
    JAGE_CHECK(!b::pack_export(listed_pack(make_runtime(p::join(dir, "other"), "crate", "0123456789ab"), archive, list, "https://example.org/v1/"), again, error) && has(error, "its own players alone"));

    b::ExportInstallOptions io;
    io.home = home;
    io.from = archive;
    b::InstalledExport x;
    // this engine has no list: no key vouches for the package
    JAGE_CHECK(!b::install_export(io, x, error) && has(error, "does not name these bytes"));
    {
        const ListGuard own(list);
        if (!check_step(b::install_export(io, x, error), error)) return;
        bool found = false;
        JAGE_CHECK(x.signing == "listed" && b::installed_runtime(home, "crate", x, found, error) && found && x.signing == "listed");
        // a changed file of the installed player, and one byte more or less in an archive
        JAGE_CHECK(p::write_text(p::join(x.runtime, "shaders/common.slang"), "// changed\n"));
        JAGE_CHECK(!b::installed_runtime(home, "crate", x, found, error) && found && has(error, "does not verify"));
        JAGE_CHECK(b::install_export(io, x, error) && b::installed_runtime(home, "crate", x, found, error));
        const auto set = [](std::vector<b::ZipEntry>& entries, std::string_view name, const std::string& text) {
            for (b::ZipEntry& e : entries) if (e.name == name) e.data.assign(text.begin(), text.end());
        };
        io.from = p::join(dir, "changed.jageexport");
        JAGE_CHECK(rezip(archive, io.from, [&](auto& e) { set(e, "runtime/jage-player", "another player"); }));
        JAGE_CHECK(!b::install_export(io, x, error) && has(error, "does not name these bytes"));
        // the player of another release names it, and so does the refusal
        JAGE_CHECK(rezip(archive, io.from, [&](auto& e) { set(e, b::kArchiveNames.signature, "listed " + minor_after(1) + "+0123456789ab\n"); }));
        JAGE_CHECK(!b::install_export(io, x, error) && has(error, "a player of JAGE " + minor_after(1)) && has(error, "this is JAGE " + b::engine_version_name()));
        // a feed's index is signed for everybody: it takes no package that only one engine vouches for
        std::vector<b::FeedEntry> added;
        const std::vector<std::string> archives{archive};
        JAGE_CHECK(!b::add_to_feed(p::join(dir, "feed"), archives, {}, 0, added, error));
    }
    // the same version built from other sources has another list: what was installed before is no longer taken
    bool found = false;
    JAGE_CHECK(!b::installed_runtime(home, "crate", x, found, error) && found && has(error, "does not name these bytes"));
    std::string text;
    JAGE_CHECK(p::read_text(list, text));
    text.replace(text.find(b::engine_commit_name()), b::engine_commit_name().size(), "0123456789ab");
    JAGE_CHECK(p::write_text(p::join(dir, "foreign.json"), text));
    const ListGuard foreign(p::join(dir, "foreign.json"));
    JAGE_CHECK(!b::installed_runtime(home, "crate", x, found, error) && has(error, "is the list of JAGE"));
}

JAGE_TEST(export_package, a_build_fetches_the_missing_player_of_its_release_once_and_without_a_network_says_what_to_load) {
    const CrateGuard crate;
    const jage::test::TempDir temp("export-release", false);
    const std::string dir = temp.path(), home = p::join(dir, "home"), list = p::join(dir, "engine/players.json"), release = p::join(dir, "release");
    ReleaseServer server(release);
    std::string error;
    b::ExportPackResult r;
    if (!check_step(b::pack_export(listed_pack(make_runtime(p::join(dir, "runtime"), "crate"), p::join(release, "crate.jageexport"), list, server.address), r, error), error)) return;
    std::uint64_t both_sizes = 0;
    for (const std::string abi : {"arm64-v8a", "armeabi-v7a"}) {
        const std::string rt = p::join(dir, "rt-" + abi);
        JAGE_CHECK(p::create_directories(rt) && p::write_text(p::join(rt, "libjage_player.so"), "player-" + abi));
        JAGE_CHECK(p::write_text(p::join(rt, "runtime.json"), "{\"platform\":\"android\",\"abi\":\"" + abi + "\",\"family\":\"mobile\",\"graphics\":\"vulkan\",\"commit\":\"" + b::engine_commit_name() + "\"}\n"));
        JAGE_CHECK(check_step(b::pack_export(listed_pack(rt, p::join(release, abi + ".jageexport"), list, server.address), r, error), error));
        both_sizes += r.size;
    }
    const ListGuard own(list);
    const EnvVar env("JAGE_EXPORT_HOME", home), part_env("JAGE_ENGINE_PARTS", "ask");
    struct Provider {
        Provider() { jage::core::set_engine_part_provider({&b::engine_lacks, &b::fetch_for_command, &b::part_repair}); }
        ~Provider() { jage::core::set_engine_part_provider({}); }
    } const provider;
    // every platform's state without a feed and without a request
    const auto state_of = [&](std::string_view name, std::span<const std::string> abis = {}) {
        std::vector<b::PlatformState> rows;
        std::vector<std::string> problems;
        JAGE_CHECK(b::platform_states(home, {}, {}, rows, problems, error, abis) && problems.empty());
        const auto it = std::find_if(rows.begin(), rows.end(), [&](const b::PlatformState& s) { return s.platform == name; });
        return it != rows.end() ? *it : b::PlatformState{};
    };
    JAGE_CHECK(state_of("crate").state == "available" && state_of("crate").listed && state_of("crate").size > 0 && state_of("crate").file == "crate.jageexport");
    JAGE_CHECK(state_of("android").state == "available" && state_of("android").size == both_sizes && state_of("android-arm64-v8a").platform.empty());
    const std::vector<std::string> nobodys{"x86_64"};
    JAGE_CHECK(state_of("android", nobodys).state == "not-offered");

    b::BuildOptions bo;
    bo.project = make_project(p::join(dir, "project"));
    bo.platform = "crate";
    bo.out = p::join(dir, "out");
    b::BuildResult built;
    JAGE_CHECK(!listed_build(bo, built, error) && has(error, "this engine lacks its part crate (the player for Crate), a download of ") && has(error, "jage export install crate") && server.hits == 0);
    JAGE_CHECK(p::set_env("JAGE_ENGINE_PARTS", ""));
    JAGE_CHECK(check_step(listed_build(bo, built, error), error) && server.hits == 1);
    JAGE_CHECK(check_step(listed_build(bo, built, error), error) && server.hits == 1 && state_of("crate").state == "installed");

    // both ABIs by the platform's name, one that is there stays
    std::vector<b::InstalledExport> installed;
    bool named = false;
    const std::vector<std::string> one{"arm64-v8a"}, both{"arm64-v8a", "armeabi-v7a"};
    JAGE_CHECK(check_step(b::install_listed_players({}, "android", one, installed, named, error), error) && installed.size() == 1 && server.hits == 2);
    JAGE_CHECK(check_step(b::install_listed_players({}, "android", both, installed, named, error), error) && installed.size() == 2 && server.hits == 3);
    JAGE_CHECK(state_of("android").state == "installed");
    JAGE_CHECK(!b::install_listed_players({}, "nothing", both, installed, named, error) && !named);

    JAGE_CHECK(b::remove_export({}, "crate", error));
    server.stop();
    JAGE_CHECK(!b::install_listed_players({}, "crate", {}, installed, named, error) && named && has(error, "the server does not answer") && has(error, server.address + "crate.jageexport") &&
               has(error, "jage export install --from <file>"));
}
