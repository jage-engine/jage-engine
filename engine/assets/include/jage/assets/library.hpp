#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/assets/assets.hpp"

namespace jage::assets {

// The shared asset library: a static HTTP index of self-describing packs ("JAGEPCK1", JSON header, file data).

struct PackEntry { std::string path; std::uint64_t size = 0; std::string sha256; };
struct PackHeader {
    std::string name, revision, licence, description, sha256;
    Provenance provenance;
    std::vector<PackEntry> entries;
};
[[nodiscard]] bool pack_folder(std::string_view folder, std::string_view name, std::string_view licence, std::string_view description, std::vector<std::uint8_t>& out, std::string& error);
[[nodiscard]] bool read_pack_header(std::span<const std::uint8_t> pack, PackHeader& out, std::string& error);
// Verifies every entry hash; an entry name folds (fold_relative) and stays below the folder.
[[nodiscard]] bool unpack(std::span<const std::uint8_t> pack, std::string_view dest_dir, PackHeader& header, std::string& error);
// The same into the project-relative folder `dest`, each file checked below the project right before its write.
[[nodiscard]] bool unpack(std::span<const std::uint8_t> pack, const platform::ResolvedRoot& project, std::string_view dest, PackHeader& header, std::string& error);

struct IndexEntry { std::string name, revision, licence, description, file; std::uint64_t size = 0; std::string sha256; };
[[nodiscard]] bool read_index(std::string_view json, std::vector<IndexEntry>& out);
[[nodiscard]] std::string write_index(std::span<const IndexEntry> entries);
// library_dir is a local folder; `url` may be http://host:port/library or a local folder.
[[nodiscard]] bool library_publish(std::string_view library_dir, std::span<const std::uint8_t> pack, std::string& staged_file, std::string& error);
[[nodiscard]] bool library_approve(std::string_view library_dir, std::string_view name, std::string_view revision, std::string& error);
[[nodiscard]] bool library_url_trusted(std::string_view url) noexcept;
[[nodiscard]] std::string library_plain_http_refusal(std::string_view url);
[[nodiscard]] bool library_list(std::string_view url, std::vector<IndexEntry>& out, std::string& error);
[[nodiscard]] bool library_fetch(std::string_view url, const IndexEntry& entry, std::vector<std::uint8_t>& pack, std::string& error);
// Imports into `assets/library/<name>/` of `project` with .licence and .provenance.json; the watcher assigns the ids.
// The pack must match `pack_sha256` when given; without it the index must come over https, from a folder or from this machine.
[[nodiscard]] bool library_import(std::string_view url, std::string_view name, std::string_view revision, const platform::ResolvedRoot& project, PackHeader& header, std::string& error, std::string_view pack_sha256 = {});
// The same for a project folder with no root held for it (the CLI, tests).
[[nodiscard]] bool library_import(std::string_view url, std::string_view name, std::string_view revision, std::string_view project_folder, PackHeader& header, std::string& error, std::string_view pack_sha256 = {});

}  // namespace jage::assets
