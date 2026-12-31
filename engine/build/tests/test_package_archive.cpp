#include <algorithm>
#include <functional>
#include <memory>
#include <string>
#include <vector>
#if !defined(_WIN32)
#include <sys/stat.h>
#endif
#include "package_internal.hpp"
#include "jage/assets/packages.hpp"
#include "jage/build/export_install.hpp"
#include "jage/build/export_package.hpp"
#include "jage/build/package_archive.hpp"
#include "jage/build/pack.hpp"
#include "jage/build/zip.hpp"
#include "jage/core/version.hpp"
#include "jage/platform/file.hpp"
#include "jage/test/project.hpp"
#include "jage/test/test.hpp"

namespace {
namespace a = jage::assets;
namespace b = jage::build;
namespace p = jage::platform;

constexpr const char* kRange = R"("engine":{"compatible":{"from":"0.0.0-0","below":"999.0.0"}})";
// The tree hash of make_kit's folder, the same on every host and checkout.
constexpr const char* kKitTree = "896b88e5b0c266f38f3da22e18359b750131e58d06e5a0daebdc5a9e6c42e531";

bool write(const std::string& file, std::string_view text) { return p::create_directories(p::parent_path(file)) && p::write_text(file, text); }
bool step(bool ok, const std::string& error = {}) {
    if (!ok && !error.empty()) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(ok);
    return ok;
}
bool says(const std::string& error, std::string_view what) {
    const bool ok = error.find(what) != std::string::npos;
    if (!ok) std::printf("    expected \"%.*s\" in: %s\n", static_cast<int>(what.size()), what.data(), error.c_str());
    JAGE_CHECK(ok);
    return ok;
}
std::string bytes_of(const std::string& file) {
    std::string text;
    return p::read_text(file, text) ? text : std::string();
}
// A package folder: C# source with its build output, assets, a script, and what the C# build leaves out.
std::string make_kit(const std::string& dir) {
    JAGE_CHECK(write(p::join(dir, "package.json"),
                     std::string(R"({"name":"kit","version":"1.4.0","prefix":"kitbase","project":"source/Kit.csproj","assets":"assets","licence":"MIT",)") + kRange +
                         R"(,"dependencies":[{"name":"sf-audio","range":{"from":"1.2.0","below":"2.0.0"}}]})"));
    JAGE_CHECK(write(p::join(dir, "source/Kit.csproj"), "<Project Sdk=\"Microsoft.NET.Sdk\" />\n"));
    JAGE_CHECK(write(p::join(dir, "source/Kit.cs"), "namespace Kit { public static class K { } }\n"));
    JAGE_CHECK(write(p::join(dir, "source/bin/Debug/Kit.dll"), "built"));
    JAGE_CHECK(write(p::join(dir, "source/obj/project.assets.json"), "{}"));
    JAGE_CHECK(write(p::join(dir, "source/.editorconfig"), "root = true\n"));
    JAGE_CHECK(write(p::join(dir, ".git/config"), "[core]\n"));
    JAGE_CHECK(write(p::join(dir, ".hidden"), "x"));
    JAGE_CHECK(write(p::join(dir, "assets/fonts/font.txt"), "shared font bytes"));
    JAGE_CHECK(write(p::join(dir, "assets/a.txt"), std::string(4000, 'a')));
    JAGE_CHECK(write(p::join(dir, "tools/run.sh"), "#!/bin/sh\necho kit\n"));  // lint: script-bytes of the pinned kit tree, never run
    return dir;
}
// Every file below a folder with its bytes, the manifest and signature left aside.
std::vector<std::pair<std::string, std::string>> tree_of(const std::string& dir) {
    std::vector<std::string> rels;
    std::string error;
    std::vector<std::pair<std::string, std::string>> out;
    if (!b::detail::walk_files(dir, true, rels, error)) return out;
    for (const std::string& r : rels)
        if (r != b::kArchiveNames.manifest && r != b::kArchiveNames.signature) out.emplace_back(r, bytes_of(p::join(dir, r)));
    std::ranges::sort(out);
    return out;
}
// An archive rewritten with `change` applied to its entries; the manifest and signature stay stored.
bool rezip(const std::string& from, const std::string& to, const std::function<void(std::vector<b::ZipEntry>&)>& change) {
    auto tree = std::make_shared<b::ZipTree>();
    std::string error;
    if (!step(tree->open(from, "", error), error)) return false;
    std::vector<b::ZipEntry> entries;
    for (const std::string& n : tree->names()) {
        b::ZipEntry e{n, {}, n != b::kArchiveNames.manifest && n != b::kArchiveNames.signature};
        if (!step(tree->read(n, e.data))) return false;
        entries.push_back(std::move(e));
    }
    change(entries);
    std::vector<std::uint8_t> zip;
    return step(b::write_zip(entries, zip, error) && p::write_file(to, zip), error);
}
b::ZipEntry* entry(std::vector<b::ZipEntry>& entries, std::string_view name) {
    const auto at = std::ranges::find(entries, name, &b::ZipEntry::name);
    return at == entries.end() ? nullptr : &*at;
}
// The manifest of `entries` rewritten by `change` and signed again with `key` under the class `access`.
void resign(std::vector<b::ZipEntry>& entries, const b::SigningKey& key, std::string_view access, const std::function<void(b::PackageManifest&)>& change) {
    b::ZipEntry* m = entry(entries, b::kArchiveNames.manifest);
    b::ZipEntry* s = entry(entries, b::kArchiveNames.signature);
    b::PackageManifest manifest;
    std::string error;
    JAGE_CHECK(b::read_package_manifest(std::string(m->data.begin(), m->data.end()), manifest, error));
    change(manifest);
    const std::string text = b::write_package_manifest(manifest);
    m->data.assign(text.begin(), text.end());
    const std::string sig = b::detail::signature_text(key, m->data, access);
    s->data.assign(sig.begin(), sig.end());
}
// The manifest's text of `entries` rewritten by `change` as text and signed again, so members the writer never writes reach the reader.
void resign_text(std::vector<b::ZipEntry>& entries, const std::function<void(std::string&)>& change, std::string_view signature_class = "public") {
    b::ZipEntry* m = entry(entries, b::kArchiveNames.manifest);
    b::ZipEntry* s = entry(entries, b::kArchiveNames.signature);
    std::string text(m->data.begin(), m->data.end());
    change(text);
    m->data.assign(text.begin(), text.end());
    const std::string sig = b::detail::signature_text(b::export_development_key(b::kKindPackage, "public"), m->data, "public");
    const std::string line = signature_class.empty() ? sig.substr(0, sig.find(' ')) : sig;
    s->data.assign(line.begin(), line.end());
}
void insert_after(std::string& text, std::string_view at, std::string_view what) {
    const std::size_t i = text.find(at);
    JAGE_CHECK(i != std::string::npos);
    if (i != std::string::npos) text.insert(i + at.size(), what);
}
// Whether this file system holds two names that differ beyond ASCII case as one file.
bool folds_unicode(const std::string& dir) {
    return write(p::join(dir, "fold/\xC3\x84.txt"), "x") && p::exists(p::join(dir, "fold/\xC3\xA4.txt"));
}
std::string open_error(const std::string& archive, const std::string& home, std::vector<std::string>* mismatches = nullptr) {
    b::OpenedPackage opened;
    std::vector<std::string> found;
    std::string error;
    const bool ok = b::open_package_archive(archive, {}, home, opened, found, error);
    if (mismatches != nullptr) *mismatches = found;
    return ok ? (found.empty() ? std::string("opened") : found.front()) : error;
}
std::string pack_error(const std::string& folder, const std::string& out) {
    b::PackagePackOptions o;
    o.folder = folder;
    o.out = out;
    b::PackagePackResult r;
    std::string error;
    return b::pack_package(o, r, error) ? std::string("packed") : error;
}
[[maybe_unused]] std::string layout_text() { return a::running_package_engine().layout; }
}  // namespace

// A packed folder installs to the tree it was packed from; a folder, a copy of it and the archive give one tree hash; the left-out files are the C# build's.
JAGE_TEST(package_archive, a_packed_folder_installs_to_its_own_tree) {
    const jage::test::TempDir temp("package-archive-tree", false);
    const std::string kit = make_kit(p::join(temp.path(), "kit")), copy = p::join(temp.path(), "checkout/kit"), store = p::join(temp.path(), "store");
    const std::string home = p::join(temp.path(), "home");
    std::string error;
    b::PackageFolder folder;
    if (!step(b::read_package_folder(kit, folder, error), error)) return;
    JAGE_CHECK((folder.left_out == std::vector<std::string>{".git/", ".hidden", "source/bin/", "source/obj/"}));
    JAGE_CHECK(std::ranges::any_of(folder.manifest.files, [](const b::ExportFile& f) { return f.path == "package/source/.editorconfig"; }));
    JAGE_CHECK(std::ranges::any_of(folder.manifest.files, [](const b::ExportFile& f) { return f.path == "package/tools/run.sh" && f.executable; }));
    JAGE_CHECK(folder.manifest.parts.assets == 2 && folder.manifest.parts.asset_bytes == 4000 + 17);
    JAGE_CHECK((folder.manifest.parts.content == std::vector<std::string>{"project", "assets"}));
    JAGE_CHECK(folder.manifest.prefix == "kitbase");
    JAGE_CHECK(folder.tree == kKitTree);
    std::string copy_error;
    JAGE_CHECK(jage::test::copy_project(kit, copy, copy_error));
    b::PackageFolder copied;
    JAGE_CHECK(b::read_package_folder(copy, copied, error) && copied.tree == folder.tree);

    b::PackagePackOptions o;
    o.folder = kit;
    o.out = p::join(temp.path(), "kit-1.4.0.jagepackage");
    b::PackagePackResult packed;
    if (!step(b::pack_package(o, packed, error), error)) return;
    JAGE_CHECK(packed.tree == folder.tree && packed.signing == "development" && packed.left_out == folder.left_out);
    b::OpenedPackage opened;
    std::vector<std::string> mismatches;
    if (!step(b::open_package_archive(packed.archive, {}, home, opened, mismatches, error), error)) return;
    JAGE_CHECK(mismatches.empty() && opened.tree == folder.tree && opened.sha256 == packed.sha256 && opened.signing == "development");
    JAGE_CHECK(opened.manifest.name == "kit" && opened.manifest.version == "1.4.0" && opened.manifest.dependencies.size() == 1);

    b::StoredPackage stored;
    if (!step(b::install_package(opened, store, home, stored, error), error)) return;
    JAGE_CHECK(stored.folder == b::package_store_entry(p::normalize(store), "kit", "1.4.0", folder.tree) && !stored.kept);
    JAGE_CHECK(stored.folder.ends_with("kit/1.4.0+" + folder.tree.substr(0, 12)));
    const auto source = tree_of(kit), installed = tree_of(stored.folder);
    std::vector<std::pair<std::string, std::string>> expected;
    for (const auto& [path, bytes] : source)
        if (std::ranges::none_of(folder.left_out, [&](const std::string& l) { return l.ends_with("/") ? path.starts_with(l) : path == l; })) expected.emplace_back(path, bytes);
    JAGE_CHECK(installed == expected);
    JAGE_CHECK(p::exists(p::join(stored.folder, std::string(b::kArchiveNames.manifest))) && p::exists(p::join(stored.folder, std::string(b::kArchiveNames.signature))));
#if !defined(_WIN32)
    struct ::stat st{};
    JAGE_CHECK(::stat(p::join(stored.folder, "assets/a.txt").c_str(), &st) == 0 && (st.st_mode & 0222) == 0);
    JAGE_CHECK(::stat(p::join(stored.folder, "tools/run.sh").c_str(), &st) == 0 && (st.st_mode & 0111) != 0);
#endif
    b::PackageManifest m;
    std::string signing;
    JAGE_CHECK(b::verify_store_entry(stored.folder, folder.tree, home, m, signing, mismatches, error) && mismatches.empty() && signing == "development");

    // installed again: the entry verifies and is kept; changed by hand: verify names the file, an install puts it back
    b::StoredPackage again;
    JAGE_CHECK(b::install_package(opened, store, home, again, error) && again.kept && again.folder == stored.folder);
    JAGE_CHECK(p::write_text(p::join(stored.folder, "assets/extra.txt"), "put there by hand"));
    JAGE_CHECK(b::verify_store_entry(stored.folder, folder.tree, home, m, signing, mismatches, error) && mismatches == std::vector<std::string>{"assets/extra.txt is not in the manifest"});
    JAGE_CHECK(b::verify_store_entry(stored.folder, std::string(64, '0'), home, m, signing, mismatches, error) && mismatches.size() == 2);
    JAGE_CHECK(b::install_package(opened, store, home, again, error) && !again.kept && tree_of(again.folder) == expected);
    // an entry under another version's folder name is not its manifest's entry
    const std::string moved = p::join(p::parent_path(stored.folder), "1.4.1+" + folder.tree.substr(0, 12));
    JAGE_CHECK(p::rename(stored.folder, moved));
    JAGE_CHECK(b::verify_store_entry(moved, folder.tree, home, m, signing, mismatches, error) && mismatches.size() == 1);
    says(mismatches.empty() ? std::string() : mismatches.front(), "the folder is not kit/1.4.0+" + folder.tree.substr(0, 12));
}

// A vendor class's archive opened with its key file keeps that key, so its store entry verifies and is kept without the file.
JAGE_TEST(package_archive, a_vendor_class_entry_verifies_with_the_kept_key) {
    const jage::test::TempDir temp("package-archive-vendor", false);
    const std::string kit = make_kit(p::join(temp.path(), "kit")), store = p::join(temp.path(), "store"), home = p::join(temp.path(), "home");
    const std::string seed(64, '7');
    b::SigningKey key;
    JAGE_CHECK(b::SigningKey::from_hex(seed, key));
    b::PackagePackOptions o;
    o.folder = kit;
    o.out = p::join(temp.path(), "kit-1.4.0.jagepackage");
    o.access = "nda:acme";
    o.signing_key = seed;
    b::PackagePackResult packed;
    std::string error;
    if (!step(b::pack_package(o, packed, error), error)) return;
    const std::string key_file = p::join(temp.path(), "acme.json");
    JAGE_CHECK(p::write_text(key_file, b::write_export_key_file(b::ExportKey{"nda:acme", key.public_hex(), false})));
    b::OpenedPackage opened;
    std::vector<std::string> mismatches;
    if (!step(b::open_package_archive(packed.archive, key_file, home, opened, mismatches, error), error)) return;
    JAGE_CHECK(opened.signing == "vendor" && mismatches.empty());
    b::StoredPackage stored;
    if (!step(b::install_package(opened, store, home, stored, error), error)) return;
    b::PackageManifest m;
    std::string signing;
    JAGE_CHECK(step(b::verify_store_entry(stored.folder, packed.tree, home, m, signing, mismatches, error), error) && mismatches.empty() && signing == "vendor");
    b::OpenedPackage again_opened;
    JAGE_CHECK(step(b::open_package_archive(packed.archive, {}, home, again_opened, mismatches, error), error));
    b::StoredPackage again;
    JAGE_CHECK(step(b::install_package(again_opened, store, home, again, error), error) && again.kept);
}

// Pack twice, and from a copy in another place with other file times: the same bytes.
JAGE_TEST(package_archive, a_folder_packs_to_the_same_bytes) {
    const jage::test::TempDir temp("package-archive-bytes", false);
    const std::string kit = make_kit(p::join(temp.path(), "kit")), elsewhere = p::join(temp.path(), "other/place/kit");
    std::string copy_error;
    JAGE_CHECK(jage::test::copy_project(kit, elsewhere, copy_error));
    std::vector<std::string> archives;
    for (const std::string& folder : {kit, kit, elsewhere}) {
        b::PackagePackOptions o;
        o.folder = folder;
        o.out = p::join(temp.path(), "out" + std::to_string(archives.size()) + "/kit-1.4.0.jagepackage");
        b::PackagePackResult r;
        std::string error;
        if (!step(b::pack_package(o, r, error), error)) return;
        std::printf("    pack %zu: %s %llu bytes sha256 %s\n", archives.size(), r.archive.c_str(), static_cast<unsigned long long>(r.size), r.sha256.c_str());
        archives.push_back(bytes_of(r.archive));
    }
    JAGE_CHECK(!archives[0].empty() && archives[0] == archives[1] && archives[0] == archives[2]);
    std::printf("    tree %s\n", kKitTree);
    JAGE_CHECK(archives[0].find(temp.path()) == std::string::npos);
}

// Each refusal names its reason: changed bytes, classes and kinds of keys, reserved names, links, paths outside, case folding, module layouts, the engine range.
JAGE_TEST(package_archive, each_refusal_names_its_reason) {
    const jage::test::TempDir temp("package-archive-refusals", false);
    const std::string dir = temp.path(), home = p::join(dir, "home"), kit = make_kit(p::join(dir, "kit"));
    const std::string good = p::join(dir, "good.jagepackage"), bad = p::join(dir, "bad.jagepackage");
    JAGE_CHECK(pack_error(kit, good) == "packed");
    std::vector<std::string> mismatches;

    // a changed byte of a file is a mismatch naming it; of the manifest, a signature that no longer verifies
    JAGE_CHECK(rezip(good, bad, [](std::vector<b::ZipEntry>& e) { entry(e, "package/assets/a.txt")->data[10] ^= 1; }));
    JAGE_CHECK(open_error(bad, home, &mismatches) == "package/assets/a.txt does not match the manifest");
    JAGE_CHECK(rezip(good, bad, [](std::vector<b::ZipEntry>& e) { entry(e, b::kArchiveNames.manifest)->data[40] ^= 1; }));
    says(open_error(bad, home), "does not verify with the key of class public");

    // the reader is strict: a member it does not know at each level, a member twice, a signature without its class
    const std::string member_error = "which a project package manifest does not hold";
    JAGE_CHECK(rezip(good, bad, [](std::vector<b::ZipEntry>& e) { resign_text(e, [](std::string& t) { insert_after(t, "{", R"("extra":1,)"); }); }));
    says(open_error(bad, home), "the package's manifest has the member extra, " + member_error);
    JAGE_CHECK(rezip(good, bad, [](std::vector<b::ZipEntry>& e) { resign_text(e, [](std::string& t) { insert_after(t, R"("engine": {)", R"("host":"x",)"); }); }));
    says(open_error(bad, home), "the package's manifest engine has the member host, " + member_error);
    JAGE_CHECK(rezip(good, bad, [](std::vector<b::ZipEntry>& e) { resign_text(e, [](std::string& t) { insert_after(t, R"("parts": {)", R"("bytes":1,)"); }); }));
    says(open_error(bad, home), "the package's manifest parts has the member bytes, " + member_error);
    JAGE_CHECK(rezip(good, bad, [](std::vector<b::ZipEntry>& e) { resign_text(e, [](std::string& t) { insert_after(t, R"("path": "package/assets/a.txt")", R"(,"mode":420)"); }); }));
    says(open_error(bad, home), "has the member mode, " + member_error);
    JAGE_CHECK(rezip(good, bad, [](std::vector<b::ZipEntry>& e) { resign_text(e, [](std::string& t) { insert_after(t, "{", R"("licence":"Apache-2.0",)"); }); }));
    says(open_error(bad, home), "the package's manifest has the member licence twice");
    JAGE_CHECK(rezip(good, bad, [](std::vector<b::ZipEntry>& e) { resign_text(e, [](std::string&) {}, ""); }));
    says(open_error(bad, home), "carries a signature without the class whose key made it");

    // paths the reader refuses: one that climbs, a Windows device name, one over 120 characters, the archive's own manifest at the root
    const b::SigningKey public_key = b::export_development_key(b::kKindPackage, "public");
    for (const std::string& path : {std::string("package/../x"), std::string("package/assets/aux.txt"), "package/assets/" + std::string(110, 'n') + ".txt"}) {
        JAGE_CHECK(rezip(good, bad, [&](std::vector<b::ZipEntry>& e) {
            resign(e, public_key, "public", [&](b::PackageManifest& m) {
                m.files.push_back(b::ExportFile{path, 1, std::string(64, '0'), {}, false});
                std::ranges::sort(m.files, {}, &b::ExportFile::path);
            });
        }));
        says(open_error(bad, home), "is " + path + ", no path below package/");
    }
    JAGE_CHECK(rezip(good, bad, [&](std::vector<b::ZipEntry>& e) {
        resign(e, public_key, "public", [](b::PackageManifest& m) {
            m.files.push_back(b::ExportFile{"package/Jage-Export.json", 1, std::string(64, '0'), {}, false});
            std::ranges::sort(m.files, {}, &b::ExportFile::path);
        });
    }));
    says(open_error(bad, home), "Jage-Export.json at its root is the name of an archive's manifest");
    // the manifest's facts against package/package.json: the licence; layouts without modules and modules without layouts
    JAGE_CHECK(rezip(good, bad, [&](std::vector<b::ZipEntry>& e) { resign(e, public_key, "public", [](b::PackageManifest& m) { m.licence = "Apache-2.0"; }); }));
    says(open_error(bad, home), "the manifest's licence is not that of package/package.json");
    JAGE_CHECK(rezip(good, bad, [&](std::vector<b::ZipEntry>& e) { resign(e, public_key, "public", [](b::PackageManifest& m) { m.abi_layouts = {"0123456789abcdef"}; }); }));
    says(open_error(bad, home), "and the descriptor names no module");
    JAGE_CHECK(rezip(good, bad, [&](std::vector<b::ZipEntry>& e) {
        const std::string d = std::string(R"({"name":"kit","version":"1.4.0","prefix":"kitbase","project":"source/Kit.csproj","assets":"assets","licence":"MIT",)") + kRange +
                              R"(,"dependencies":[{"name":"sf-audio","range":{"from":"1.2.0","below":"2.0.0"}}],"modules":{"osx-arm64":["native/{abi}/osx-arm64/libkit_rules.dylib"]}})";
        b::ZipEntry* descriptor = entry(e, "package/package.json");
        descriptor->data.assign(d.begin(), d.end());
        resign(e, public_key, "public", [&](b::PackageManifest& m) {
            const auto f = std::ranges::find(m.files, std::string("package/package.json"), &b::ExportFile::path);
            f->size = d.size();
            f->sha256 = b::detail::hash_hex(descriptor->data);
            m.parts.content = {"project", "assets", "modules"};
            m.parts.native = {"osx-arm64"};
        });
    }));
    says(open_error(bad, home), "the descriptor names modules, and the manifest's abi_layouts is empty");

    // a signature of another class: the licensed key verifies a manifest that says public
    JAGE_CHECK(rezip(good, bad, [](std::vector<b::ZipEntry>& e) { resign(e, b::export_development_key(b::kKindPackage, "licensed"), "licensed", [](b::PackageManifest&) {}); }));
    says(open_error(bad, home), "of class public is signed with the key of class licensed");
    // a project package signed with the export key of its class
    JAGE_CHECK(rezip(good, bad, [](std::vector<b::ZipEntry>& e) { resign(e, b::export_development_key(b::kKindExport, "public"), "public", [](b::PackageManifest&) {}); }));
    says(open_error(bad, home), "does not verify with the key of class public");
    // export and engine archives signed with the project package key: refused by jage export install and jage engine install
    {
        const std::string runtime = p::join(dir, "runtime"), engine = p::join(dir, "engine-files");
        JAGE_CHECK(write(p::join(runtime, "jage-player"), "stand-in player") && write(p::join(engine, "bin/jage"), "stand-in jage"));
        b::ExportManifest em;
        em.platform = "linux";
        em.engine_version = b::engine_version_name();
        em.engine_commit = "0123456";
        em.compatible_from = "0.0.0-0";
        em.compatible_below = "999.0.0";
        em.hosts = {"linux", "macos", "windows"};
        em.access = "public";
        b::ExportPackResult written;
        std::string error;
        const b::SigningKey package_key = b::export_development_key(b::kKindPackage, "public");
        JAGE_CHECK(b::detail::write_package(em, {{"runtime/jage-player", p::join(runtime, "jage-player"), {}, false}}, package_key, p::join(dir, "linux.jageexport"), written, error));
        b::InstalledExport installed;
        JAGE_CHECK(!b::install_export({p::join(dir, "linux.jageexport"), {}, {}, home}, installed, error));
        says(error, "does not verify with the key of class public");
        b::ExportManifest en;
        en.kind = std::string(b::kKindEngine);
        en.platform = "macos";
        en.system = "macos-arm64";
        en.components = {"engine"};
        en.engine_version = b::engine_version_name();
        en.engine_commit = "0123456";
        en.access = "public";
        JAGE_CHECK(b::detail::write_package(en, {{"engine/bin/jage", p::join(engine, "bin/jage"), "engine", false}}, package_key, p::join(dir, "engine.jageexport"), written, error));
        b::EngineInstallOptions eo;
        eo.from = p::join(dir, "engine.jageexport");
        eo.home = home;
        b::InstalledEngine engine_out;
        JAGE_CHECK(!b::install_engine(eo, engine_out, error));
        says(error, "does not verify with the key of class public");
    }
    // a manifest that names two files equal under case folding
    JAGE_CHECK(rezip(good, bad, [](std::vector<b::ZipEntry>& e) {
        b::ZipEntry copy = *entry(e, "package/assets/a.txt");
        copy.name = "package/assets/A.txt";
        e.push_back(copy);
        resign(e, b::export_development_key(b::kKindPackage, "public"), "public", [&](b::PackageManifest& m) {
            b::ExportFile f = *std::ranges::find(m.files, std::string("package/assets/a.txt"), &b::ExportFile::path);
            f.path = "package/assets/A.txt";
            m.files.push_back(f);
            std::ranges::sort(m.files, {}, &b::ExportFile::path);
        });
    }));
    says(open_error(bad, home), "are one path under case folding");
    // a folder with both spellings, where the file system holds two
    {
        const std::string twice = make_kit(p::join(dir, "twice"));
        JAGE_CHECK(write(p::join(twice, "assets/B.txt"), "upper"));
        if (!p::exists(p::join(twice, "assets/b.txt"))) {
            JAGE_CHECK(write(p::join(twice, "assets/b.txt"), "lower"));
            says(pack_error(twice, bad), "are one path under case folding");
        } else std::printf("    this file system folds case: the folder half of the rule runs where it does not\n");
    }

    // the reserved names, a link, a path outside the package
    const std::string reserved = make_kit(p::join(dir, "reserved"));
    JAGE_CHECK(write(p::join(reserved, "jage-export.json"), "{}"));
    says(pack_error(reserved, bad), "jage-export.json at its root");
    const std::string linked = make_kit(p::join(dir, "linked"));
    JAGE_CHECK(write(p::join(dir, "elsewhere/x.txt"), "x") && p::create_directory_link(p::join(dir, "elsewhere"), p::join(linked, "assets/elsewhere")));
    says(pack_error(linked, bad), "assets/elsewhere is a link");
    const std::string outside = make_kit(p::join(dir, "outside"));
    JAGE_CHECK(write(p::join(outside, "package.json"), std::string(R"({"name":"kit","version":"1.4.0","assets":"../elsewhere","licence":"MIT",)") + kRange + "}"));
    says(pack_error(outside, bad), "assets must be a relative path inside the package of at most 120 characters");
    // names Windows cannot hold, the archive's manifest name in another case, an archive written into the folder it packs
#if !defined(_WIN32)
    const std::string device = make_kit(p::join(dir, "device"));
    JAGE_CHECK(write(p::join(device, "assets/aux.txt"), "x"));
    says(pack_error(device, bad), "assets/aux.txt is no path every system can hold");
    JAGE_CHECK(p::remove_file(p::join(device, "assets/aux.txt")) && write(p::join(device, "assets/line\nbreak.txt"), "x"));
    says(pack_error(device, bad), "is no path every system can hold");
#endif
    const std::string cased = make_kit(p::join(dir, "cased"));
    JAGE_CHECK(write(p::join(cased, "Jage-Export.sig"), "x"));
    says(pack_error(cased, bad), "at its root is the name of an archive's manifest");
    says(pack_error(kit, p::join(kit, "dist/kit-1.4.0.jagepackage")), "inside the package folder");

    // two names one file system holds as one file: the install fails instead of writing one over the other
    if (folds_unicode(dir)) {
        JAGE_CHECK(rezip(good, bad, [&](std::vector<b::ZipEntry>& e) {
            for (const char* name : {"package/assets/\xC3\x84.txt", "package/assets/\xC3\xA4.txt"}) e.push_back(b::ZipEntry{name, {'x'}, true});
            resign(e, b::export_development_key(b::kKindPackage, "public"), "public", [](b::PackageManifest& m) {
                for (const char* name : {"package/assets/\xC3\x84.txt", "package/assets/\xC3\xA4.txt"})
                    m.files.push_back(b::ExportFile{name, 1, b::detail::hash_hex(std::vector<std::uint8_t>{'x'}), {}, false});
                std::ranges::sort(m.files, {}, &b::ExportFile::path);
            });
        }));
        b::OpenedPackage folding;
        std::string error;
        JAGE_CHECK(step(b::open_package_archive(bad, {}, home, folding, mismatches, error), error) && mismatches.empty());
        b::StoredPackage stored;
        JAGE_CHECK(!b::install_package(folding, p::join(dir, "fold-store"), home, stored, error));
        says(error, "is one file with another of the package on this file system");
    } else std::printf("    this file system keeps names apart beyond ASCII case: the install half of the rule runs where it folds\n");

    // gameplay modules: without the layout marker, and with a marker that is not its {abi} folder's
    const std::string modules = make_kit(p::join(dir, "modules"));
    const auto with_modules = [&](std::string_view list) {
        JAGE_CHECK(write(p::join(modules, "package.json"), std::string(R"({"name":"kit","version":"1.4.0","assets":"assets","licence":"MIT",)") + kRange +
                                                              R"(,"modules":{"osx-arm64":[")" + std::string(list) + R"("]}})"));
    };
    JAGE_CHECK(write(p::join(modules, "native/osx-arm64/libkit_rules.dylib"), "a module built before the marker"));
    with_modules("native/osx-arm64/libkit_rules.dylib");
    says(pack_error(modules, bad), "carries no gameplay ABI layout marker");
    JAGE_CHECK(write(p::join(modules, "native/0123456789abcdef/osx-arm64/libkit_rules.dylib"), "head JAGE-ABI-LAYOUT:fedcba9876543210 tail"));
    with_modules("native/{abi}/osx-arm64/libkit_rules.dylib");
    says(pack_error(modules, bad), "is built for the layout fedcba9876543210, its folder names 0123456789abcdef");
    JAGE_CHECK(p::remove_directory(p::join(modules, "native")));

    // a range that excludes the packing engine
    const std::string old = make_kit(p::join(dir, "old"));
    JAGE_CHECK(write(p::join(old, "package.json"), R"({"name":"kit","version":"1.4.0","assets":"assets","licence":"MIT","engine":{"compatible":{"from":"900.0.0","below":"901.0.0"}}})"));
    says(pack_error(old, bad), "which excludes the packing engine " + std::string(jage::core::version_name()));
    {
        b::PackageFolder f;
        std::string error, reason;
        JAGE_CHECK(step(b::read_package_folder(old, f, error), error) && !b::package_admits_running_engine(f.manifest, reason));
        says(reason, "this engine is " + std::string(jage::core::version_name()));
    }

#if defined(JAGE_TEST_GAMEPLAY_MODULE)
    // the marker gameplay.hpp puts into a built module is the running engine's layout; packed per {abi} folder, the engine is admitted
    std::vector<std::uint8_t> module;
    JAGE_CHECK(p::read_file(JAGE_TEST_GAMEPLAY_MODULE, module));
    JAGE_CHECK(b::abi_layout_markers(module) == std::vector<std::string>{layout_text()});
    JAGE_CHECK(p::create_directories(p::join(modules, "native/" + layout_text() + "/osx-arm64")) &&
               p::write_file(p::join(modules, "native/" + layout_text() + "/osx-arm64/libkit_rules.dylib"), module));
    with_modules("native/{abi}/osx-arm64/libkit_rules.dylib");
    b::PackagePackOptions o;
    o.folder = modules;
    o.out = p::join(dir, "modules.jagepackage");
    b::PackagePackResult r;
    std::string error;
    if (!step(b::pack_package(o, r, error), error)) return;
    JAGE_CHECK(r.manifest.abi_layouts == std::vector<std::string>{layout_text()} && r.manifest.parts.native == std::vector<std::string>{"osx-arm64"});
    b::OpenedPackage opened;
    JAGE_CHECK(b::open_package_archive(r.archive, {}, home, opened, mismatches, error) && mismatches.empty());
    std::string reason;
    JAGE_CHECK(b::package_admits_running_engine(opened.manifest, reason) && reason.empty());
    opened.manifest.abi_layouts = {"0123456789abcdef"};
    JAGE_CHECK(!b::package_admits_running_engine(opened.manifest, reason));
    says(reason, "this engine's is " + layout_text());
#endif
}
