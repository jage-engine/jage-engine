#pragma once
// Unpacking zip and tar.gz archives of tools into a folder (manual 28, "Downloads and archives"): read in pieces, every path and link checked against the root.
#include <cstdint>
#include <string>
#include <string_view>

namespace jage::build {

enum class ArchiveFormat : std::uint8_t { Zip, TarGz };
[[nodiscard]] bool parse_archive_format(std::string_view name, ArchiveFormat& out) noexcept;  // "zip" or "tar.gz"
[[nodiscard]] std::string_view archive_format_name(ArchiveFormat format) noexcept;

struct UnpackLimits {
    std::uint64_t max_entries = 200000;
    std::uint64_t max_bytes = std::uint64_t{8} << 30;  // unpacked, every entry together
};

// Into "<destination>.partial-<pid>", then one rename; strip, refusals, links and limits: manual 28, "Downloads and archives".
[[nodiscard]] bool unpack_archive(std::string_view archive, ArchiveFormat format, int strip_components, std::string_view destination, const UnpackLimits& limits, std::string& error);

}  // namespace jage::build
