#pragma once
#include <string>
#include <string_view>
#include <vector>

// Language code helpers and the Steam language table, ported 1:1 from SilentFuture's localisation library; "zh_cn" == "zh-CN".
namespace jage::text {

[[nodiscard]] std::string language_lower_ascii(std::string_view s);
[[nodiscard]] bool language_equal_ascii(std::string_view a, std::string_view b) noexcept;  // ASCII case-insensitive
// Canonical form: language lowercase, script Title case, region UPPER case (or three digits), '-' separated.
[[nodiscard]] std::string language_normalize(std::string_view code);
[[nodiscard]] bool language_equal(std::string_view a, std::string_view b);
[[nodiscard]] std::string language_base(std::string_view code);  // "de-AT" -> "de"
[[nodiscard]] bool language_is_right_to_left(std::string_view code);
// Languages written without spaces between words (Chinese, Japanese, Thai).
[[nodiscard]] bool language_has_joined_words(std::string_view code);
// 3 exact, 2 same Chinese script, 1 same base, 0 no match.
[[nodiscard]] int language_match_score(std::string_view wanted, std::string_view offered);
// The OpenType language system tag of a BCP 47 code ("ja" -> "JAN "), empty for a language the fonts treat as their default.
[[nodiscard]] const char* opentype_language(std::string_view code) noexcept;

struct SteamLanguage { const char* english_name; const char* native_name; const char* api_code; const char* web_api_code; const char* code; };
[[nodiscard]] const std::vector<SteamLanguage>& steam_languages();  // all 31 Steam API languages
[[nodiscard]] const SteamLanguage* steam_language(std::string_view api_code) noexcept;
[[nodiscard]] std::string steam_to_language_code(std::string_view api_code);
[[nodiscard]] std::string steam_to_api_code(std::string_view language_code);  // best match ("" when none)

}  // namespace jage::text
