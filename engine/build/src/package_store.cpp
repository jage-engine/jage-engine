// The store of unpacked project packages: tree-keyed entries, installed whole or not at all, read-only (manual 45, "The store").
#include <algorithm>
#include <set>

#include "package_internal.hpp"
#include "package_steps.hpp"
#include "jage/build/package_archive.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"

namespace jage::build {
namespace {

constexpr std::int64_t kLockWaitNs = std::int64_t{600} * 1000000000;
constexpr std::int64_t kLockPollNs = 50000000;

std::string below_package(std::string_view path) { return std::string(path.substr(kPackageFolder.size() + 1)); }

// The entry's lock file beside it; another process that installs the same entry is waited for, then its entry verified.
bool lock_entry(const std::string& parent, const std::string& leaf, platform::FileLock& lock, std::string& error) {
    const std::string path = platform::join(parent, "." + leaf + ".lock");
    const std::int64_t until = platform::monotonic_ns() + kLockWaitNs;
    for (;;) {
        bool busy = false;
        if (lock.acquire(path, &busy)) return true;
        if (!busy) { error = "cannot lock " + path; return false; }
        if (platform::monotonic_ns() > until) { error = "another process has installed into " + platform::join(parent, leaf) + " for ten minutes: it holds " + path; return false; }
        platform::sleep_ns(kLockPollNs);
    }
}

bool write_entry(const OpenedPackage& p, const std::string& partial, std::string& error) {
    const auto fail = [&](std::string why) { error = std::move(why); (void)platform::remove_directory(partial); return false; };
    (void)platform::remove_directory(partial);
    if (!platform::create_directories(partial)) return fail("cannot write " + partial);
    std::vector<std::string> written;
    for (const ExportFile& f : p.manifest.files) {
        std::vector<std::uint8_t> bytes;
        platform::FileInfo info;
        if (!p.zip->stat(f.path, info) || info.size != f.size || !p.zip->read(f.path, bytes) || bytes.size() != f.size || detail::hash_hex(bytes) != f.sha256)
            return fail(f.path + " of " + p.manifest.name + " " + p.manifest.version + " does not match its manifest");
        const std::string path = platform::join(partial, below_package(f.path));
        bool exists = false;
        if (!platform::create_directories(std::string(platform::parent_path(path))) || !platform::create_exclusive(path, bytes, &exists))
            return fail(exists ? below_package(f.path) + " of " + p.manifest.name + " " + p.manifest.version + " is one file with another of the package on this file system, which folds its names"
                               : "cannot write " + path);
        if (f.executable && !platform::set_executable(path)) return fail("cannot mark " + path + " executable");
        written.push_back(path);
    }
    for (const std::string_view name : {kArchiveNames.manifest, kArchiveNames.signature}) {
        std::vector<std::uint8_t> bytes;
        const std::string path = platform::join(partial, std::string(name));
        if (!p.zip->read(name, bytes) || !platform::create_exclusive(path, bytes)) return fail("cannot write " + path);
        written.push_back(path);
    }
    for (const std::string& path : written)
        if (!platform::set_read_only(path)) return fail("cannot make " + path + " read-only");
    return true;
}

}  // namespace

bool detail::lock_store_entry(const std::string& parent, const std::string& leaf, platform::FileLock& lock, std::string& error) { return lock_entry(parent, leaf, lock, error); }

std::string package_store_entry(std::string_view store, std::string_view name, std::string_view version, std::string_view tree) {
    return platform::join(platform::join(std::string(store), std::string(name)), std::string(version) + "+" + std::string(tree.substr(0, 12)));
}

bool install_package(const OpenedPackage& p, std::string_view store, std::string_view home, StoredPackage& out, std::string& error) {
    out = StoredPackage{};
    if (!package_steps_allowed(p.descriptor.find("build_steps"), p.manifest.name, error)) return false;
    if (!p.matches) { error = p.manifest.name + " " + p.manifest.version + " does not match its signed manifest: jage package verify names the files"; return false; }
    const std::string root = platform::normalize_as_used(store);
    const platform::EngineRootAccess own_store(platform::EngineRoot::Packages, root);
    if (!platform::create_private_directories(root)) { error = "cannot make the package store " + root + " a folder of this user's own"; return false; }
    const std::string parent = platform::join(root, p.manifest.name);
    const std::string leaf = p.manifest.version + "+" + p.tree.substr(0, 12);
    out.folder = platform::join(parent, leaf);
    if (!platform::create_directories(parent)) { error = "cannot write " + parent; return false; }
    platform::FileLock lock;
    if (!lock_entry(parent, leaf, lock, error)) return false;
    detail::KeptKey kept_key;
    if (!detail::keep_vendor_key(p.key, home, kept_key, error)) return false;
    const auto fail = [&](std::string why) { detail::restore_vendor_key(kept_key); error = std::move(why); return false; };
    detail::sweep_aside(out.folder);
    if (platform::exists(out.folder) || platform::is_link(out.folder)) {
        PackageManifest m;
        std::string signing, why;
        std::vector<std::string> mismatches;
        if (!platform::is_link(out.folder) && verify_store_entry(out.folder, p.tree, home, m, signing, mismatches, why) && mismatches.empty()) {
            out.kept = true;
            return true;
        }
        const std::string aside = platform::join(parent, "." + leaf + ".removed-" + std::to_string(platform::current_process_id()));
        (void)platform::remove_directory(aside);
        if (!platform::rename(out.folder, aside)) return fail("cannot replace the changed store entry " + out.folder + ": a file of it is in use");
        (void)platform::remove_directory(aside);
    }
    const std::string partial = platform::join(parent, "." + leaf + ".partial-" + std::to_string(platform::current_process_id()));
    if (!write_entry(p, partial, error)) return fail(error);
    std::string why;
    if (!platform::rename(partial, out.folder, &why)) {
        (void)platform::remove_directory(partial);
        return fail("cannot move " + partial + " to " + out.folder + (why.empty() ? "" : ": " + why));
    }
    (void)platform::sync_directory(parent);
    return true;
}

bool store_entry_signing(std::string_view folder, std::string_view home, PackageManifest& m, std::string& signing, std::string& error) {
    const std::string root(folder);
    std::string text, sig;
    if (!detail::read_installed_manifest(root, text, sig)) { error = root + " holds no signed manifest: install the package again"; return false; }
    ExportKey key;
    if (!detail::verify_manifest_signature(kKindPackage, text, sig, {}, detail::package_home(home), key, error)) return false;
    if (!read_package_manifest(text, m, error)) return false;
    if (m.access != key.access) { error = "the manifest of " + root + " of class " + m.access + " is signed with the key of class " + key.access; return false; }
    signing = detail::signing_of(key);
    return true;
}

bool verify_store_entry(std::string_view folder, std::string_view tree, std::string_view home, PackageManifest& m, std::string& signing, std::vector<std::string>& mismatches,
                        std::string& error) {
    mismatches.clear();
    const std::string root(folder);
    if (!store_entry_signing(root, home, m, signing, error)) return false;
    std::vector<std::string> rels;
    if (!detail::walk_files(root, true, rels, error)) return false;
    std::set<std::string> present;
    for (const std::string& r : rels)
        if (!kArchiveNames.meta(r)) present.insert(std::string(kPackageFolder) + "/" + r);
    for (const ExportFile& f : m.files) {
        std::vector<std::uint8_t> bytes;
        if (!present.contains(f.path)) { mismatches.push_back(below_package(f.path) + " is missing"); continue; }
        present.erase(f.path);
        if (!platform::read_file_bounded(platform::join(root, below_package(f.path)), f.size, bytes) || bytes.size() != f.size || detail::hash_hex(bytes) != f.sha256)
            mismatches.push_back(below_package(f.path) + " does not match the manifest");
    }
    for (const std::string& extra : present) mismatches.push_back(below_package(extra) + " is not in the manifest");
    const std::string signed_tree = package_tree_hash(m.files);
    if (!tree.empty() && signed_tree != tree) mismatches.push_back("the signed tree is " + signed_tree + ", the lock records " + std::string(tree));
    const std::string normalized = platform::normalize_as_used(root);
    if (!normalized.ends_with("/" + m.name + "/" + m.version + "+" + signed_tree.substr(0, 12)))
        mismatches.push_back("the folder is not " + m.name + "/" + m.version + "+" + signed_tree.substr(0, 12) + ", the entry of its signed manifest");
    return true;
}

}  // namespace jage::build
