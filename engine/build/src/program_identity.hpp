#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/assets/app_icon.hpp"

// What a Windows program shows of itself: its icon and its version block, read and written on every host (manual 28, "What a Windows program shows").
namespace jage::build::detail {

struct ProgramIdentity {
    std::string product, company, version, copyright;
    std::string file;                    // the program's file name
    std::vector<assets::IconPng> icons;  // PNGs of at most 256 pixels
};
inline constexpr std::uint32_t kProgramIconSizes[] = {16, 20, 24, 32, 40, 48, 64, 128, 256};

[[nodiscard]] bool is_windows_program(std::span<const std::uint8_t> bytes) noexcept;

// Puts the identity in the place of the program's icon and version block and names the engine in `Comments`; its other resources stay.
// A signed and a damaged program are refused, and nothing is changed then.
[[nodiscard]] bool write_program_identity(std::vector<std::uint8_t>& program, const ProgramIdentity& identity, std::string& error);

// The identity of a built game's program; false for one that shows the engine's name or none.
[[nodiscard]] bool read_program_identity(std::span<const std::uint8_t> program, ProgramIdentity& out);

// The strings of a program's version block in their order, as UTF-8. Untrusted bytes; empty without a block.
using VersionStrings = std::vector<std::pair<std::string, std::string>>;
[[nodiscard]] VersionStrings version_strings(std::span<const std::uint8_t> program);
[[nodiscard]] std::string version_text(const VersionStrings& strings, std::string_view key);

}  // namespace jage::build::detail
