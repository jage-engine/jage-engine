#pragma once
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/core/registry.hpp"

namespace jage::core {

// The keys of project.json that readers take: each reader registers its section of "settings" (manual 11, "Unknown keys").

inline constexpr std::int64_t kProjectFormatVersion = 1;

// A member a section's own reader refuses: the dotted path below the section and the nearest member that reader knows ("" for none).
struct UnknownMember {
    std::string path, nearest;
};
using SectionUnknownFn = void (*)(const json::Value& section, bool profile, std::vector<UnknownMember>& out);

// A section of "settings" (also of a profile's): `keys` as dotted paths, the reader's own `unknown` answer, or `any` for a value the game names.
struct SettingsSection {
    std::string_view name;
    std::span<const std::string_view> keys;
    SectionUnknownFn unknown;
    bool any;
};
extern Registry<SettingsSection> settings_section_registry;

// `keys` is a namespace-scope constexpr array of string views.
#define JAGE_SETTINGS_SECTION(name, keys) \
    JAGE_REGISTER(::jage::core::settings_section_registry, ::jage::core::SettingsSection{name, ::std::span<const ::std::string_view>(keys), nullptr, false})
#define JAGE_SETTINGS_SECTION_OF_READER(name, fn) \
    JAGE_REGISTER(::jage::core::settings_section_registry, ::jage::core::SettingsSection{name, {}, fn, false})
#define JAGE_SETTINGS_SECTION_ANY(name) \
    JAGE_REGISTER(::jage::core::settings_section_registry, ::jage::core::SettingsSection{name, {}, nullptr, true})

// Keys of a tier block of settings.quality.tiers that a subsystem other than the renderer owns and reads (audio.convolution).
struct TierKeys {
    std::string_view owner;
    std::span<const std::string_view> keys;
};
extern Registry<TierKeys> tier_key_registry;
#define JAGE_TIER_KEYS(owner, keys) JAGE_REGISTER(::jage::core::tier_key_registry, ::jage::core::TierKeys{owner, ::std::span<const ::std::string_view>(keys)})
// A tier key a registered owner takes: the renderer leaves it to that owner.
[[nodiscard]] bool owned_tier_key(std::string_view key) noexcept;

// The lists in one constexpr array, in order.
template <std::size_t... N>
[[nodiscard]] consteval auto join_keys(const std::string_view (&... lists)[N]) noexcept {
    std::array<std::string_view, (N + ... + 0)> out{};
    std::size_t at = 0;
    ((std::copy(std::begin(lists), std::end(lists), out.begin() + static_cast<std::ptrdiff_t>(at)), at += N), ...);
    return out;
}

// An unknown member by its JSON path, and the path of the nearest known key ("" when none is near enough to be a misspelling).
struct UnknownKey {
    std::string path, key, nearest;
};

[[nodiscard]] std::size_t edit_distance(std::string_view a, std::string_view b);
// The known name nearest to `key` when at most half of the longer name has to change, else "".
[[nodiscard]] std::string nearest_name(std::string_view key, std::span<const std::string_view> known);

[[nodiscard]] std::vector<std::string_view> settings_section_names();
// The members of `settings` (a project's or a profile's, at `path`) that no registered section takes.
void unknown_settings_keys(const json::Value& settings, std::string_view path, bool profile, std::vector<UnknownKey>& out);
// A member `key` of the object at `path` ("" for the top level) that `known` lacks; at the top level the sections of "settings" are candidates too.
[[nodiscard]] UnknownKey unknown_member(std::string_view path, std::string_view key, std::span<const std::string_view> known);
// Every member of the object at `path` that `known` lacks (nothing for a value that is no object).
void unknown_object_members(const json::Value& object, std::string_view path, std::span<const std::string_view> known, std::vector<UnknownKey>& out);
// The one warning text of a key of `file` ("project.json", a package's package.json).
[[nodiscard]] std::string unknown_key_text(std::string_view file, const UnknownKey& key);

}  // namespace jage::core
