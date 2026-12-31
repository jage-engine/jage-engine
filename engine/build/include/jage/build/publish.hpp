#pragma once
#include <cstdint>
#include <string>
#include <string_view>

// Content patches at an origin (manual 28 and 33): the content-addressed packages of a signed manifest, which a running game's updater fetches.
namespace jage::build {

struct PublishReport {
    std::string build;
    std::uint64_t packages = 0, written = 0, bytes_written = 0;
};

// The packages the origin lacks, then manifest.json and manifest.sig, from a built game or a folder's manifest; encrypted packs refused.
[[nodiscard]] bool publish_origin(std::string_view build_or_manifest_dir, std::string_view content_dir, std::string_view trusted_key, std::string_view origin,
                                  PublishReport& report, std::string& error);
// A signed manifest of a project folder's files (editor play, tests): every file below `folder` except cache/, builds/ and dot files.
[[nodiscard]] bool write_folder_manifest(std::string_view folder, std::string_view out_dir, std::string_view seed_hex, std::uint64_t sequence, std::string& error);

}  // namespace jage::build
