#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

// Unicode character properties and the Arabic shaper, ported 1:1 from SilentFuture's localisation library (unicode_version()).
namespace jage::text {

// UTF-8 code point access: decode appends code points (invalid bytes become U+FFFD), encode appends one.
void utf8_decode(std::string_view text, std::vector<char32_t>& out);
// The first code point utf8_decode would append, U+FFFD for an empty text; allocates nothing.
[[nodiscard]] char32_t utf8_first(std::string_view text) noexcept;
void utf8_append(std::string& out, char32_t code_point);
[[nodiscard]] std::string utf8_encode(std::span<const char32_t> code_points);

// Canonical normalisation (UAX #15) of UTF-8 text: NFC composes, NFD decomposes; a text that is not valid UTF-8 comes back unchanged.
[[nodiscard]] std::string nfc(std::string_view utf8);
[[nodiscard]] std::string nfd(std::string_view utf8);
[[nodiscard]] std::uint8_t canonical_combining_class(char32_t code_point) noexcept;

// Unicode Bidi_Class values (UAX #9, table 4); the numeric values index the generated tables.
enum class BidiClass : std::uint8_t { L = 0, R, AL, EN, ES, ET, AN, CS, NSM, BN, B, S, WS, ON, LRE, LRO, RLE, RLO, PDF, LRI, RLI, FSI, PDI };

// Paragraph direction: Auto applies rules P2/P3 (first strong character), the others force the paragraph level.
enum class TextDirection : std::uint8_t { Auto = 0, LeftToRight = 1, RightToLeft = 2 };

[[nodiscard]] const char* unicode_version() noexcept;
[[nodiscard]] BidiClass bidi_class(char32_t code_point) noexcept;
// The Bidi_Mirroring_Glyph of the code point, or the code point itself.
[[nodiscard]] char32_t mirror(char32_t code_point) noexcept;
// Bidi_Paired_Bracket_Type: 1 opening, 2 closing, 0 none; pair = the Bidi_Paired_Bracket.
[[nodiscard]] int paired_bracket(char32_t code_point, char32_t& pair) noexcept;
[[nodiscard]] inline bool is_strong_right_to_left(BidiClass c) noexcept { return c == BidiClass::R || c == BidiClass::AL; }
// Explicit directional formatting characters and the marks LRM, RLM, ALM: they steer the algorithm, then drop out.
[[nodiscard]] bool is_directional_formatting(char32_t code_point) noexcept;

// Unicode Joining_Type (ArabicShaping.txt).
enum class JoiningType : std::uint8_t { NonJoining = 0, RightJoining, LeftJoining, DualJoining, JoinCausing, Transparent };

[[nodiscard]] JoiningType joining_type(char32_t code_point) noexcept;
// Presentation forms of a letter (0 where none exists); false when the letter has none.
[[nodiscard]] bool presentation_forms(char32_t code_point, char32_t& isolated, char32_t& final, char32_t& initial, char32_t& medial) noexcept;
// Harakat and Quranic marks removed by strip_diacritics.
[[nodiscard]] bool is_arabic_diacritic(char32_t code_point) noexcept;
[[nodiscard]] bool contains_arabic(std::string_view text);
// Shapes code_points in place into Arabic Presentation Forms; `deleted` marks vanished ones (set entries skipped).
void shape_arabic(std::span<char32_t> code_points, std::span<bool> deleted, bool strip_diacritics);
// The form a joining letter takes in its word.
enum class JoiningForm : std::uint8_t { None = 0, Isolated, Final, Medial, Initial };
// The same with the caller's working arrays, refilled with their capacity kept. With `joining` letters without presentation forms
// (Kurdish U+06B5, U+06CE) join too and it receives their forms, which the font's GSUB draws; None for every other code point.
void shape_arabic(std::span<char32_t> code_points, std::span<bool> deleted, bool strip_diacritics, std::vector<JoiningType>& types, std::vector<char32_t>& forms,
                  std::vector<JoiningForm>* joining = nullptr);
[[nodiscard]] std::string shape_arabic(std::string_view text, bool strip_diacritics = false);

}  // namespace jage::text
