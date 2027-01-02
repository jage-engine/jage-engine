#pragma once
// Package I/O shared with tools built on jage::packages (manual 28, "Export packages").
#include <algorithm>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/build/export_package.hpp"
#include "jage/build/feed.hpp"
#include "jage/build/package_archive.hpp"
#include "jage/build/zip.hpp"
#include "jage/core/json.hpp"
#include "jage/platform/file.hpp"

namespace jage::build::detail {

[[nodiscard]] bool read_json_file(const std::string& path, core::json::Value& v, std::string& error);
[[nodiscard]] std::string hash_hex(std::span<const std::uint8_t> bytes);
[[nodiscard]] std::string package_home(std::string_view home);
[[nodiscard]] std::string summary(const std::vector<std::string>& mismatches);
// the package home made this user's own folder (POSIX 0700, Windows an access list of the owner alone) before anything is written into it
[[nodiscard]] bool private_home(std::string_view home, std::string& error);
// the manifest's signature verified with the key of the class the signature names (else each key this user holds) before a byte is parsed, then read; `signing` is development, release or vendor
[[nodiscard]] bool read_signed_manifest(std::string_view text, std::string_view signature, std::string_view key_file, std::string_view home, ExportManifest& m, std::string& signing, std::string& error, bool editor = false);
// The manifest of the engine of `commit` signed with the key its own build made: true for that engine's package of the public class and no other; `signing` is build.
[[nodiscard]] bool read_own_manifest(std::string_view build_key, std::string_view commit, std::string_view text, std::string_view signature, ExportManifest& m, std::string& signing);
// the files of `components` (empty: all) written into `partial` without the prefix `strip`, the signed manifest beside them; an installed `dest` moved aside in one rename, `partial` into its place
// `carried`: the components of `components` read from the installed `dest` instead, which the archive does not hold
[[nodiscard]] bool extract_package(const ZipTree& tree, std::string_view archive, const ExportManifest& m, std::string_view strip, const std::vector<std::string>& components,
                                   const std::string& partial, const std::string& dest, std::string& error, const std::vector<std::string>& carried = {});
// The same through the cache of verified files (manual 01, "jage doctor"): a file still as its row with the manifest's hash says is not read, any
// other is hashed and a match becomes its row; `trust_cache` false hashes every file and writes the rows.
struct VerifyCount {
    std::size_t files = 0, hashed = 0, skipped = 0;
};
// The same on the files a caller listed itself: `present` sorted, each with `prefix`.
void check_present_cached(const ExportManifest& m, const std::string& folder, std::string_view prefix, const std::vector<std::string>& present, const std::string& cache,
                          bool trust_cache, std::vector<std::string>& installed_components, std::vector<std::string>& mismatches, VerifyCount& count);
// A test's hook around the read of a file the check hashes: `done` false before the open, true after the close.
using VerifyReadHook = void (*)(const std::string& path, bool done);
void set_verify_read_hook(VerifyReadHook hook);
// The rows of a folder an install just wrote from a verified archive, each file's identity beside the manifest's hash; `keep`: beside the rows there.
bool record_verified(const ExportManifest& m, const std::string& folder, std::string_view prefix, const std::vector<std::string>& components, const std::string& cache, bool keep = false);
// this engine's own installation verified before it installs anything; nothing to check when no engine package installed it
[[nodiscard]] bool check_running_engine(std::string& error);
[[nodiscard]] bool parse(std::string_view text, core::json::Value& v, std::string_view what, std::string& error);
[[nodiscard]] bool plain_name(std::string_view s);
[[nodiscard]] bool hex64(std::string_view s);
[[nodiscard]] std::string trimmed(std::string_view s);
// a signature file's line: the signature as hex, then the class whose key made it; a file written before the class was named holds the hex alone
struct SignatureLine {
    std::string hex, access, editor_key = {};
};
[[nodiscard]] SignatureLine signature_line(std::string_view text);
// a text file read whole only when it is no larger than `max`
[[nodiscard]] bool read_text_bounded(const std::string& path, std::uint64_t max, std::string& text);
// an ELF or Mach-O binary or a script, read from its bytes, never from the packing host's file modes
[[nodiscard]] bool executable_file(const std::string& file);
// leftovers of a dead process beside `folder`: an earlier copy whose replacement never arrived goes back, a link's next link and the rest are deleted
void sweep_leftovers(const std::string& folder);
// A folder renamed to a free name: on Windows a scanner may hold a program just written into it, so the rename is tried for up to a second.
[[nodiscard]] bool rename_folder(const std::string& from, const std::string& to);
// what a refused selection held, printable and short
[[nodiscard]] std::string shown_selection(std::string_view text);
// the first of `sources` that is a file, its bytes read; empty when none is
[[nodiscard]] std::string launcher_source(std::span<const std::string> sources, std::vector<std::uint8_t>& bytes);
// `bytes` as the launcher `dest` through a sibling renamed into place; on Windows a running one is renamed aside and deleted at once or by a later call
[[nodiscard]] bool replace_launcher(const std::string& dest, std::span<const std::uint8_t> bytes, std::string& error);
// a folder of the package home taken out of the way in one rename, then removed: a failure leaves it whole, and a link is never followed
[[nodiscard]] bool remove_aside(const std::string& folder, std::string& error);
// a GET of a feed service's route with the user's token, its body bounded by `max_bytes`; `status` is the answer's code, 0 without one;
// `deadline_ns`: the platform::monotonic_ns() by which the request has ended, 0 none
[[nodiscard]] bool service_get(const FeedSource& s, std::string_view path, std::uint64_t max_bytes, std::vector<std::uint8_t>& body, int& status, std::string& error,
                               bool* unreachable = nullptr, std::int64_t deadline_ns = 0);

// the files a package holds against its manifest: each present, of its size and hash, nothing unlisted; files of a component not installed are left alone
template <class Read>
void check_files(const ExportManifest& m, const std::vector<std::string>& present, const std::vector<std::string>& components, const Read& read, std::vector<std::string>& mismatches) {
    std::set<std::string> listed;
    for (const ExportFile& f : m.files) {
        listed.insert(f.path);
        if (!f.component.empty() && std::find(components.begin(), components.end(), f.component) == components.end()) continue;
        std::vector<std::uint8_t> bytes;
        if (!read(f.path, f.size, bytes)) { mismatches.push_back(f.path + (std::find(present.begin(), present.end(), f.path) != present.end() ? " does not match the manifest" : " is missing")); continue; }
        if (bytes.size() != f.size || hash_hex(bytes) != f.sha256) mismatches.push_back(f.path + " does not match the manifest");
    }
    for (const std::string& p : present)
        if (!kArchiveNames.meta(p) && listed.count(p) == 0) mismatches.push_back(p + " is not in the manifest");
}

}  // namespace jage::build::detail

namespace jage::build {
// An embedding tool may identify its own signed install folder. All other manifests follow engine verification.
using InstalledToolCheck = bool (*)(const std::string& folder);
void set_installed_tool_check(InstalledToolCheck check) noexcept;
}  // namespace jage::build
