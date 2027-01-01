#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

// Microsoft's Direct3D 12 runtime in a Windows game: a build without it draws with the one of Windows (manual 28, "Windows: what a build ships").
namespace jage::build::detail {

inline constexpr std::string_view kDirect3DRuntime = "D3D12/D3D12Core.dll";

// Takes D3D12SDKVersion and D3D12SDKPath out of a program's export table, so Windows loads its own Direct3D 12 for it. A program without the two names and
// bytes that are no Windows program stay as they are; false for a table that does not read, and nothing is changed then.
[[nodiscard]] bool use_system_direct3d(std::span<std::uint8_t> program, std::string& error);

// Whether the Direct3D 12 of the system `os_version` names (platform::os_version) draws a game without that file: Windows 10's does not.
[[nodiscard]] bool system_direct3d_draws(std::string_view os_version) noexcept;

}  // namespace jage::build::detail
