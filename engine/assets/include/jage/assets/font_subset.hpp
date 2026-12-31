#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/core/sha256.hpp"

// Build-time font subsetting (manual 28, "Fonts"): linked statically into the jage tool only, never into players.
namespace jage::assets {

inline constexpr std::uint32_t kFontSubsetFormat = 1;

// True in executables that link the subsetter (jage, assets/build tests); false in jage-player and shipped runtimes.
[[nodiscard]] bool font_subsetter_available() noexcept;
// Pinned subsetter version string included in derivation keys ("harfbuzz-<version>" when linked, "none" otherwise).
[[nodiscard]] std::string_view font_subsetter_version() noexcept;
// Cuts an OpenType/TrueType font to the given Unicode code points, keeping outlines, metrics, kerning, GSUB, GPOS and GDEF.
[[nodiscard]] bool subset_font(std::span<const std::uint8_t> bytes, std::span<const std::uint32_t> glyphs, std::vector<std::uint8_t>& out, std::string& error);
// Deterministic derivation key for a font subset: source font SHA-256, subsetter version and sorted unique code points.
[[nodiscard]] core::Sha256 font_subset_key(const core::Sha256& font_hash, std::span<const std::uint32_t> glyphs);
// Reads the subset from `cache` under its key, or cuts and stores it on a miss; invalid cached bytes are cut again.
[[nodiscard]] bool derive_font_subset(DerivationCache& cache, std::span<const std::uint8_t> bytes, const core::Sha256& font_hash,
                                      std::span<const std::uint32_t> glyphs, std::vector<std::uint8_t>& out, std::string& error);

}  // namespace jage::assets
