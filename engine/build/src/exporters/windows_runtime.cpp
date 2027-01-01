#include "windows_runtime.hpp"

#include <algorithm>
#include <charconv>
#include <cstring>
#include <optional>
#include <vector>

#include "../program_file.hpp"

namespace jage::build::detail {
namespace {

constexpr std::string_view kNames[] = {"D3D12SDKVersion", "D3D12SDKPath"};
constexpr std::uint32_t kAfterWindows10 = 20348;  // the first build number no Windows 10 has

}  // namespace

bool use_system_direct3d(std::span<std::uint8_t> program, std::string& error) {
    const FileBytes b = program;
    if (le<std::uint16_t>(b, 0) != 0x5A4D) return true;
    const auto unread = [&] {
        error = "its table of exported names does not read, so the build cannot take D3D12SDKVersion and D3D12SDKPath out of it";
        return false;
    };
    const std::uint64_t pe = le<std::uint32_t>(b, 0x3C), optional = pe + 24;
    const std::uint16_t magic = le<std::uint16_t>(b, optional);
    const std::uint64_t directories = optional + (magic == 0x20B ? 112 : 96);
    if (le<std::uint32_t>(b, pe) != 0x00004550 || (magic != 0x20B && magic != 0x10B) || slice(b, directories - 4, 12).empty()) return unread();
    const std::uint32_t exports = le<std::uint32_t>(b, directories);
    if (le<std::uint32_t>(b, directories - 4) == 0 || exports == 0) return true;
    // where `size` bytes at an address in memory lie in the file
    const auto place = [&](std::uint64_t address, std::uint64_t size) {
        std::optional<std::uint64_t> at;
        (void)pe_sections(b, [&](std::string_view, std::uint32_t start, FileBytes raw) {
            if (size == 0 || address < start || address - start > raw.size() || size > raw.size() - (address - start)) return false;
            at = static_cast<std::uint64_t>(raw.data() - b.data()) + (address - start);
            return true;
        });
        return at;
    };
    const std::optional<std::uint64_t> table = place(exports, 40);
    if (!table) return unread();
    const std::uint32_t functions = le<std::uint32_t>(b, *table + 20), names = le<std::uint32_t>(b, *table + 24);
    if (names == 0) return true;
    const auto addresses = place(le<std::uint32_t>(b, *table + 28), std::uint64_t{functions} * 4);
    const auto texts = place(le<std::uint32_t>(b, *table + 32), std::uint64_t{names} * 4);
    const auto ordinals = place(le<std::uint32_t>(b, *table + 36), std::uint64_t{names} * 2);
    if (!addresses || !texts || !ordinals) return unread();
    std::vector<std::uint32_t> kept_texts;
    std::vector<std::uint16_t> kept, dropped;
    for (std::uint32_t i = 0; i < names; ++i) {
        const std::uint32_t text = le<std::uint32_t>(b, *texts + std::uint64_t{i} * 4);
        const std::uint16_t ordinal = le<std::uint16_t>(b, *ordinals + std::uint64_t{i} * 2);
        const std::optional<std::uint64_t> at = place(text, 1);
        if (!at || ordinal >= functions) return unread();
        const bool runtime = std::ranges::any_of(kNames, [&](std::string_view name) {
            const FileBytes letters = slice(b, *at, name.size() + 1);
            return !letters.empty() && letters.back() == 0 && std::memcmp(letters.data(), name.data(), name.size()) == 0;
        });
        if (runtime) { dropped.push_back(ordinal); continue; }
        kept_texts.push_back(text);
        kept.push_back(ordinal);
    }
    if (dropped.empty()) return true;
    const auto put = [&](std::uint64_t at, auto value) { std::memcpy(program.data() + at, &value, sizeof value); };
    for (std::uint32_t i = 0; i < names; ++i) {
        put(*texts + std::uint64_t{i} * 4, i < kept_texts.size() ? kept_texts[i] : std::uint32_t{0});
        put(*ordinals + std::uint64_t{i} * 2, i < kept.size() ? kept[i] : std::uint16_t{0});
    }
    put(*table + 24, static_cast<std::uint32_t>(kept.size()));
    for (const std::uint16_t ordinal : dropped)
        if (std::ranges::find(kept, ordinal) == kept.end()) put(*addresses + std::uint64_t{ordinal} * 4, std::uint32_t{0});
    for (std::uint32_t i = 0; i < functions; ++i)
        if (le<std::uint32_t>(b, *addresses + std::uint64_t{i} * 4) != 0) return true;
    put(directories, std::uint64_t{0});  // the entry's address and its size
    return true;
}

bool system_direct3d_draws(std::string_view os_version) noexcept {
    constexpr std::string_view kWindows = "Windows 10.0.";
    if (!os_version.starts_with(kWindows)) return true;
    std::uint32_t build = 0;
    (void)std::from_chars(os_version.data() + kWindows.size(), os_version.data() + os_version.size(), build);
    return build == 0 || build >= kAfterWindows10;
}

}  // namespace jage::build::detail
