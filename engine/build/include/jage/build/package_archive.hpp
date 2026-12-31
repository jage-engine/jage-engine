#pragma once
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/assets/packages.hpp"
#include "jage/build/export_package.hpp"
#include "jage/build/zip.hpp"
#include "jage/core/json.hpp"

// Project packages as archives and in the store (manual 45, "The archive", "The store"): the export package container of manual 28 with
// the kind package, format version 2, signed with the project package key of its class. Tool code of jage::export_feed, which no player links.
namespace jage::build {

[[nodiscard]] constexpr bool package_archive_name(std::string_view name) { return name.ends_with(kArchiveNames.package_ending); }
inline constexpr std::string_view kPackageFolder = "package";  // the archive's folder of the package's own files

struct PackageParts {
    std::vector<std::string> content;           // the descriptor's content keys, in the order of manual 45
    std::uint64_t assets = 0, asset_bytes = 0;  // the files below its assets folder and their bytes
    std::vector<std::string> native;            // the keys of native_libraries and modules, sorted
};
struct PackageManifest {
    std::string name, version, access, licence, prefix;  // prefix: the descriptor's, else the name
    std::string engine_version, engine_commit;           // the engine that packed it
    assets::PackageRange compatible;                     // the engine versions it runs with
    std::vector<std::string> abi_layouts;                // the gameplay ABI layouts its modules are built for, sorted
    std::vector<std::string> platforms;                  // sorted; empty: every platform
    std::vector<assets::PackageRequirement> dependencies;
    PackageParts parts;
    std::vector<ExportFile> files;  // package/<path>, sorted
};
[[nodiscard]] std::string write_package_manifest(const PackageManifest& m);
[[nodiscard]] bool read_package_manifest(std::string_view text, PackageManifest& out, std::string& error);
[[nodiscard]] core::json::Value package_parts_json(const PackageParts& parts);
// SHA-256 over the lines "<sha256> <path>\n" of every file below package/, the path without that folder, sorted by path.
[[nodiscard]] std::string package_tree_hash(std::span<const ExportFile> files);
// The gameplay ABI layouts a module's bytes name in their markers, sorted and unique.
[[nodiscard]] std::vector<std::string> abi_layout_markers(std::span<const std::uint8_t> bytes);
// Whether the running engine takes the package: its version in the compatible range, its layout among abi_layouts where there are any.
[[nodiscard]] bool package_admits_running_engine(const PackageManifest& m, std::string& reason);

// A package folder as pack reads it, nothing written: the manifest without class and packing engine, the files the archive holds.
struct PackageFolder {
    PackageManifest manifest;
    core::json::Value descriptor;
    std::string tree;
    std::vector<std::string> left_out;                         // what the C# build leaves out; a folder ends in '/'
    std::vector<std::pair<std::string, std::string>> sources;  // package/<path> and the file it is read from
};
[[nodiscard]] bool read_package_folder(std::string_view folder, PackageFolder& out, std::string& error);
// A folder's files as pack takes them (package/<path>, size, SHA-256) and its tree hash, with the walk's checks and none of the descriptor's.
[[nodiscard]] bool package_folder_tree(std::string_view folder, std::string_view name, std::vector<ExportFile>& files, std::string& tree, std::string& error);
// Whether the engine that packs takes the folder's engine.compatible: pack and verify of a folder refuse otherwise, info reports it.
[[nodiscard]] bool folder_admits_packing_engine(const PackageManifest& m, std::string& error);

struct PackagePackOptions {
    std::string folder;
    std::string out;                 // the archive, ending in .jagepackage
    std::string access = "public";   // public, licensed or nda:<vendor>
    std::string signing_key;         // an Ed25519 seed as hex; empty: JAGE_PACKAGE_SIGNING_KEY, else the class's development key
};
struct PackagePackResult {
    PackageManifest manifest;
    std::string archive, sha256, tree, signing;
    std::uint64_t size = 0;
    std::vector<std::string> left_out;
};
[[nodiscard]] bool pack_package(const PackagePackOptions& o, PackagePackResult& out, std::string& error);

// An archive read once into memory: its manifest's signature verified with the project package key of the class it names (a vendor class:
// `key_file` or the key kept below `home`), the manifest read and held against package/package.json, every file against the manifest.
struct OpenedPackage {
    PackageManifest manifest;
    ExportKey key;  // the key its signature verified with; a vendor class's is kept below the home at install
    core::json::Value descriptor;
    std::string signing, sha256, tree;
    std::uint64_t size = 0;
    std::shared_ptr<ZipTree> zip;
    bool matches = false;  // every file as listed, the descriptor and the modules checked: what an install takes
};
[[nodiscard]] bool open_package_archive(std::string_view archive, std::string_view key_file, std::string_view home, OpenedPackage& out, std::vector<std::string>& mismatches,
                                        std::string& error);
[[nodiscard]] bool open_package_archive_bytes(std::vector<std::uint8_t> bytes, std::string_view archive, std::string_view key_file, std::string_view home, OpenedPackage& out,
                                              std::vector<std::string>& mismatches, std::string& error);

// The store entry of a package version: <store>/<name>/<version>+<first 12 hex digits of the tree>.
[[nodiscard]] std::string package_store_entry(std::string_view store, std::string_view name, std::string_view version, std::string_view tree);
struct StoredPackage {
    std::string folder;
    bool kept = false;  // the entry was there and verified
};
// A verified archive into the store: .<entry>.partial-<pid> beside the entry, every file created new, checked and made read-only, one rename,
// under a lock file per entry; an entry that verifies is kept, one that does not is replaced; a vendor class's key is kept as <home>/keys/<vendor>.json.
[[nodiscard]] bool install_package(const OpenedPackage& package, std::string_view store, std::string_view home, StoredPackage& out, std::string& error);
// A store entry against its signed manifest and, where given, the lock's tree; `mismatches` names each file that differs, is missing or is not listed,
// and a folder that is not <name>/<version>+<tree> of its manifest.
[[nodiscard]] bool verify_store_entry(std::string_view folder, std::string_view tree, std::string_view home, PackageManifest& m, std::string& signing,
                                      std::vector<std::string>& mismatches, std::string& error);
// A store entry's signed manifest alone, no file hashed: `signing` is release, development or vendor, the key that signed it.
[[nodiscard]] bool store_entry_signing(std::string_view folder, std::string_view home, PackageManifest& m, std::string& signing, std::string& error);

}  // namespace jage::build
