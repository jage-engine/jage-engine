#pragma once
// What export and engine packages share (manual 28, "Export packages"; manual 01, "Engine packages"): the signed manifest, the archive, the feed.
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
#include "jage/build/package_io.hpp"
#include "jage/build/player_list.hpp"
#include "jage/core/json.hpp"
#include "jage/platform/file.hpp"

namespace jage::build { struct EditorPackageChange; }

namespace jage::build::detail {

[[nodiscard]] bool editor_signing_key(const std::string& id, SigningKey& key, ExportManifest& m, std::string& error);
[[nodiscard]] bool editor_author(const ExportManifest& m, const EditorPackageChange* install, std::string& error);

[[nodiscard]] bool plain_package_name(std::string_view s);
// "" for one origin of a name, else the sentence naming two: two feeds where there are two, else two classes of one feed, which a pin does not separate
[[nodiscard]] std::string two_origins(const std::string& name, const std::set<std::pair<std::string, std::string>>& origins);
// every file below `dir` by relative path in byte order; dot files only with `dot_files`, never .DS_Store
[[nodiscard]] bool walk_files(const std::string& dir, bool dot_files, std::vector<std::string>& out, std::string& error);

// an archive's bytes, read once and bounded by what a zip without zip64 holds
[[nodiscard]] bool read_archive_bytes(std::string_view archive, std::vector<std::uint8_t>& bytes, std::string& error);
// the stored manifest and signature of an archive, bounded, nothing inflated
[[nodiscard]] bool read_stored_manifest(const ZipTree& tree, std::string_view archive, std::string& text, std::string& signature, std::string& error);
// whether a folder holds a package's manifest, under either name
[[nodiscard]] bool holds_manifest(const std::string& folder);
// the manifest and signature at an installed folder's root, bounded
[[nodiscard]] bool read_installed_manifest(const std::string& folder, std::string& text, std::string& signature);
// an ELF or Mach-O binary or a script, told by its bytes
[[nodiscard]] bool executable_bytes(std::span<const std::uint8_t> bytes);
// the .old-, .partial- and .removed- siblings of `folder` that no living process owns, put back or removed
void sweep_aside(const std::string& folder);
// a vendor class's key kept as <home>/keys/<vendor>.json, and what stood there before
struct KeptKey {
    std::string path, earlier;
    bool had = false, wrote = false;
};
[[nodiscard]] bool keep_vendor_key(const ExportKey& key, std::string_view home, KeptKey& kept, std::string& error);
// the key file as it was before keep_vendor_key, after a failed install
void restore_vendor_key(const KeptKey& kept);

// an archive read once into memory, its stored manifest's signature verified, the manifest read, every file it holds against the manifest (inflated to the size it names at most)
[[nodiscard]] bool open_package(std::string_view archive, std::string_view key_file, std::string_view home, std::shared_ptr<ZipTree>& tree, ExportManifest& m, std::string& signing,
                                std::vector<std::string>& mismatches, std::string& error);
// the same over bytes already read and checked (a feed's archive against its index), which the tree keeps; `archive` names them in errors;
// `own`: this engine's list, with which a player of its own may come without a class signature
[[nodiscard]] bool open_package_bytes(std::vector<std::uint8_t> bytes, std::string_view archive, std::string_view key_file, std::string_view home, std::shared_ptr<ZipTree>& tree,
                                      ExportManifest& m, std::string& signing, std::vector<std::string>& mismatches, std::string& error, const PlayerList* own = nullptr,
                                      bool editor = false);
[[nodiscard]] bool editor_signature(const SignatureLine& line, std::span<const std::uint8_t> bytes, ExportKey& key);
// the signature of a manifest's text checked with the key of `kind` (export and engine share the export keys) and the class it names; no byte is parsed
[[nodiscard]] bool verify_manifest_signature(std::string_view kind, std::string_view text, std::string_view signature, std::string_view key_file, std::string_view home, ExportKey& key,
                                             std::string& error);
// an index's signatures (the file's and the one a writer left between its steps) checked with the key of `kind` and the class a signature names, else a given vendor key file; no byte is parsed
[[nodiscard]] bool verify_index_signature(std::string_view kind, std::string_view text, std::span<const std::string> signatures, std::span<const std::string> key_files, std::string_view home,
                                          std::string_view what, ExportKey& key, std::string& error);
// development, release or vendor
[[nodiscard]] std::string signing_of(const ExportKey& key);
// The manifest of a player without a class signature, which names `engine` in its place: read only when that is this engine and its list names these bytes (`row`, null for none).
[[nodiscard]] bool read_listed_manifest(std::string_view text, const std::string& engine, const ListedPlayer* row, ExportManifest& m, std::string& signing, std::string& error);
// a signature file's line: the Ed25519 signature of `bytes` as hex and the class whose key made it
[[nodiscard]] std::string signature_text(const SigningKey& key, std::span<const std::uint8_t> bytes, std::string_view access);
// a folder feed's index (16 MiB at most) and the signatures that may belong to it: index.sig and, while a writer is between its steps, index.sig.next;
// a project package index names packages.json and packages.sig
[[nodiscard]] bool read_index_files(const std::string& folder, std::string& text, std::vector<std::string>& signatures, std::string& error,
                                    std::string_view index_name = kExportIndex, std::string_view signature_name = kExportIndexSignature);
// the feed's index.lock, which every writer of its index files holds
[[nodiscard]] bool lock_feed(const std::string& feed, platform::FileLock& lock, std::string& error);
// the downgrade memory in `file` (rows of location, class and generation in `format`): an older generation refused, with `remember` a newer one kept
[[nodiscard]] bool check_generation(std::string_view home, const std::string& file, std::string_view format, std::string_view location, const std::string& access,
                                    std::uint64_t generation, bool remember, std::string& error);
// the key a package of `access` is signed with: given, JAGE_EXPORT_SIGNING_KEY (JAGE_PACKAGE_SIGNING_KEY for a project package), else the class's development key
[[nodiscard]] bool package_signing_key(std::string_view access, std::string_view given, SigningKey& key, std::string& signing, std::string& error,
                                       std::string_view kind = kKindExport);

struct PackageSource {
    std::string path, file, component;  // the path in the package, the file it is read from, an engine package's component
    bool executable = false;
};
// the files read and hashed into `m.files` in path order, the manifest signed with `key`, the archive written
[[nodiscard]] bool write_package(ExportManifest& m, std::vector<PackageSource> sources, const SigningKey& key, const std::string& archive, ExportPackResult& out, std::string& error,
                                 std::string_view in_place_of_signature = {});
// The optional list `modules` of a manifest or an index entry: an engine's modules by name, sorted.
[[nodiscard]] bool module_names(const core::json::Value& v, const std::string& where, std::vector<std::string>& out, std::string& error);
// The names of the modules engine.json and runtime.json list as objects, sorted.
[[nodiscard]] std::vector<std::string> identity_modules(const core::json::Value& identity);
// `part`: core; empty: the package itself
[[nodiscard]] std::string feed_file_name(const ExportManifest& m, std::string_view part = {});
[[nodiscard]] bool archive_file_name(std::string_view name);
// the components an engine archive holds a file of, engine always: the full package all, the core its own
[[nodiscard]] std::vector<std::string> archive_components(const ExportManifest& m, const ZipTree& tree);
// the archive named in the feed's index in place of one of the same file under the feed's lock; beyond `keep`, the oldest of its kind and platform removed after the index no longer names them, but none of `keep_commits` or the feed's keep list;
// the index signed with `key`: index.sig.next written, then index.json, then index.sig.next moved to index.sig; `part`: core or a part's name, whose archive goes with its last entry
[[nodiscard]] bool feed_put(const std::string& feed, const std::string& file, const ExportManifest& m, std::string_view part, std::uint64_t size, const std::string& sha256, std::uint32_t keep,
                            std::span<const std::string> keep_commits, const SigningKey& key, FeedEntry& added, FeedPruned& pruned, std::string& error);
// what a command prints of it, a line each, and its members `dropped`, `kept` and `warnings` under --json
[[nodiscard]] std::vector<std::string> pruned_lines(const FeedPruned& pruned);
void add_pruned_json(core::json::Object& to, const FeedPruned& pruned);
// The debug files of a feed's engines, for our own crash reports: beside the packages, named by no index, so no service serves them.
inline constexpr std::string_view kSymbolsArchive = "engine-symbols-";
// the debug files of engines the feed no longer names removed
void sweep_feed_symbols(const std::string& feed, const std::vector<FeedEntry>& entries);
// a feed holds one class: `access` is its class, or the folder holds no index yet; its index verified with `key` before it is read
[[nodiscard]] bool check_feed_class(const std::string& feed, std::string_view access, const SigningKey& key, std::string& error);
// a folder feed's archive read once, bounded by the index's size, its size and hash checked against the index; the caller opens these bytes, never the file again
[[nodiscard]] bool feed_archive(const std::string& feed, const FeedEntry& entry, std::string& archive, std::vector<std::uint8_t>& bytes, std::string& error);
// the installed files of a package against its manifest, `prefix` put before a path of the folder; a component counts as installed when a file of it is there
[[nodiscard]] bool check_folder_files(const ExportManifest& m, const std::string& folder, std::string_view prefix, bool dot_files, std::vector<std::string>& installed_components,
                                      std::vector<std::string>& mismatches, std::string& error);
[[nodiscard]] bool check_folder_cached(const ExportManifest& m, const std::string& folder, std::string_view prefix, bool dot_files, const std::string& cache, bool trust_cache,
                                       std::vector<std::string>& installed_components, std::vector<std::string>& mismatches, VerifyCount& count, std::string& error);
// <user cache>/JAGE/engine-verified/<commit>.json, never inside an engine's folder; empty for a commit that is no plain name.
[[nodiscard]] std::string verified_cache_file(std::string_view commit);

// the full engine package: its core and parts made of `sources`, named in `m.parts` and written with it where `o.feed` is a folder; `out` is the full package
[[nodiscard]] bool write_engine_archives(ExportManifest& m, std::vector<PackageSource> sources, const SigningKey& key, const EnginePackOptions& o, ExportPackResult& out,
                                         std::vector<EngineArchive>* archives, std::string& error);
// the folder that holds the signed manifest of the engine in `engine`: itself, or the one above when its archive was unpacked by hand
[[nodiscard]] std::string engine_manifest_folder(const std::string& engine);
// a write an MCP call may not make, with what its server's starter does about it
[[nodiscard]] inline std::string not_allowed(const std::string& folder) { return folder + " lies outside the folders this MCP server may use: start it with --allow " + folder; }
// an app's files cannot be put back one by one: its signature covers them all
[[nodiscard]] std::string app_repair(const std::string& app);
// what mends the damaged files a check of an installed engine names: a part of its own is fetched again, the core comes with its package, an app is downloaded again
[[nodiscard]] std::string repair_advice(const std::string& home, const InstalledEngine& x, const std::vector<std::string>& mismatches);
// the components of an installed engine: engine, and each other one whose first file is there
[[nodiscard]] std::vector<std::string> installed_components(const InstalledEngine& x);
// the installed engine a commit names, else the running one a package installed, else the current one; its manifest read
[[nodiscard]] bool named_engine(const std::string& home, std::string_view commit, InstalledEngine& out, std::string& error);
// the engine of an archive or a folder feed installed; with `source` the feed is recorded and each asked component the archive lacks fetched as a part
[[nodiscard]] bool install_engine_from(const EngineInstallOptions& o, const FeedSource* source, ProgressSink* progress, InstalledEngine& out, std::string& error);
// where the installed engine of `folder` came from, asked first for its parts
void record_engine_source(const std::string& folder, const FeedSource& source);
// the source's file beside `folder` removed with the engine
void forget_engine_source(const std::string& folder);

// the manifest's member rules, shared by the feed's package index (manual 45, "Feeds")
[[nodiscard]] bool package_members_known(const core::json::Value& v, std::initializer_list<std::string_view> known, const std::string& where, std::string& error);
[[nodiscard]] core::json::Value package_requirements_json(const std::vector<assets::PackageRequirement>& rows);
[[nodiscard]] bool read_package_range(const core::json::Value* v, assets::PackageRange& out);
[[nodiscard]] bool read_package_requirements(const core::json::Value* v, std::vector<assets::PackageRequirement>& out);
[[nodiscard]] bool read_package_strings(const core::json::Value* v, std::vector<std::string>& out, bool sorted);
[[nodiscard]] bool read_package_parts(const core::json::Value* v, PackageParts& out);

[[nodiscard]] bool vendor_class(std::string_view access);
// where an install keeps a vendor class's key below the home
[[nodiscard]] std::string key_path(std::string_view home, std::string_view access);
// the key whose signature `bytes` carry, before a byte of them is parsed: the class a signature names, else each key this user holds
[[nodiscard]] bool verifying_key(std::span<const std::uint8_t> bytes, const std::vector<std::string>& signatures, std::string_view key_file, std::string_view home, std::string_view what,
                                 ExportKey& key, std::string& error, std::string_view kind = kKindExport);
// the class's key for a manifest's signature: the engine's, a key file's, or the vendor key kept at an earlier install
[[nodiscard]] bool class_key(std::string_view access, std::string_view key_file, std::string_view home, ExportKey& key, std::string& error, std::string_view kind = kKindExport);
// the keys this user holds: the key file's, the engine's two, the vendor keys kept by installs
[[nodiscard]] std::vector<ExportKey> held_keys(std::string_view key_file, std::string_view home, std::string_view kind = kKindExport);
// <home>/<this engine's commit>: the folder of its export packages
[[nodiscard]] std::string commit_folder(std::string_view home);
// the bytes of a file that is a zip of at most 4 GiB, read once: what is checked is what is used
[[nodiscard]] bool read_archive(std::string_view archive, std::vector<std::uint8_t>& bytes, std::string& error);
// Under the engine lock, for the commands that write a home (install, use, update, remove): a current link of an earlier engine replaced by the folder
// it stands for, built as .current.next-<pid> and renamed into place, and such a folder a dead process left finished; `foreign` drops a link to no engine.
[[nodiscard]] bool settle_current_engine(const std::string& home, bool foreign, std::string& error);
// <home>/locks/engine.lock for one engine install, use, remove or update; one taken inside another of the same home on one thread passes
class EngineLock {
public:
    EngineLock() = default;
    ~EngineLock();
    EngineLock(const EngineLock&) = delete;
    EngineLock& operator=(const EngineLock&) = delete;
    [[nodiscard]] bool acquire(const std::string& home, std::string_view what, std::string& error, bool* busy = nullptr);
    void release() noexcept;
    [[nodiscard]] static bool held(const std::string& home) noexcept;  // by this thread
private:
    platform::FileLock lock_;
    bool counted_ = false;
};
// the lock file .<leaf>.lock of a store entry, waited for while another process installs or removes it
[[nodiscard]] bool lock_store_entry(const std::string& parent, const std::string& leaf, platform::FileLock& lock, std::string& error);
// the key file of one vendor class among `key_files`; empty for the engine's own classes
[[nodiscard]] std::string key_for(std::span<const std::string> key_files, std::string_view access);
// A file fetched into the package home's download folder: its lock held and the file deleted when it goes out of scope.
struct Download {
    platform::FileLock lock;
    std::string file;
    Download() = default;
    Download(const Download&) = delete;
    Download& operator=(const Download&) = delete;
    ~Download();
};
// a feed service's file of `access` fetched, its size and SHA-256 the given ones before anything opens it; a cut download keeps its bytes for the next call
[[nodiscard]] bool fetch_file(std::string_view home, const FeedSource& s, const std::string& access, const std::string& name, std::uint64_t size, const std::string& sha256, Download& out,
                              std::string& error, ProgressSink* progress = nullptr, bool* needs_access = nullptr);
[[nodiscard]] bool fetch_archive(std::string_view home, const FeedSource& s, const FeedEntry& e, Download& out, std::string& error, ProgressSink* progress = nullptr);
// A player of this engine's list fetched from the release's address the same way; the refusal says what to load by hand and where to put it.
[[nodiscard]] bool fetch_player(std::string_view home, const PlayerList& list, const ListedPlayer& p, Download& out, std::string& error, ProgressSink* progress = nullptr);
// a sink that says a tenth of a download at a time on the diagnostic line, so a log of a build machine stays short
[[nodiscard]] std::unique_ptr<ProgressSink> download_tenths(std::string_view name);
// the same kept in memory, no file written
[[nodiscard]] bool fetch_archive_bytes(const FeedSource& s, const FeedEntry& e, std::vector<std::uint8_t>& body, std::string& error, ProgressSink* progress = nullptr);

}  // namespace jage::build::detail
