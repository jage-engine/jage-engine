#pragma once
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// CLDR cardinal and ordinal plural rules ported 1:1 from SilentFuture's localisation library; unknown languages use "other".
namespace jage::text {

enum class PluralCategory : std::uint8_t { Zero = 0, One, Two, Few, Many, Other };

// CLDR plural operands of a number (UTS #35): n, i, v, w, f, t, e; built from a string so "1.0" and "1" differ.
struct PluralOperands {
    std::int64_t i = 0;
    int v = 0, w = 0;
    std::int64_t f = 0, t = 0;
    int e = 0;
    [[nodiscard]] bool n_is_integer() const noexcept { return w == 0; }
    [[nodiscard]] static PluralOperands from_integer(std::int64_t value) noexcept;
    [[nodiscard]] static PluralOperands from_double(double value);  // shortest round-trip text, invariant
    // Accepts "-12", "1.50", and CLDR compact exponents "1.2c3" / "1.2e3".
    [[nodiscard]] static bool parse(std::string_view text, PluralOperands& out);
};

[[nodiscard]] const char* cldr_version() noexcept;
[[nodiscard]] PluralCategory plural_select(std::string_view language_code, std::int64_t value);
[[nodiscard]] PluralCategory plural_select(std::string_view language_code, const PluralOperands& operands);
[[nodiscard]] PluralCategory plural_select_ordinal(std::string_view language_code, std::int64_t value);
[[nodiscard]] PluralCategory plural_select_ordinal(std::string_view language_code, const PluralOperands& operands);
// Categories the language distinguishes, in CLDR order (always ends with Other).
[[nodiscard]] std::vector<PluralCategory> plural_categories(std::string_view language_code, bool ordinal = false);
// The CLDR locale key the code resolves to ("und" for the root rule).
[[nodiscard]] std::string plural_resolve_locale(std::string_view language_code, bool ordinal = false);
[[nodiscard]] std::string_view plural_key(PluralCategory category) noexcept;
[[nodiscard]] bool plural_parse_key(std::string_view key, PluralCategory& category) noexcept;

// Stored plural forms of a term: category keys ("zero".."other") or exact-value keys "=N".
struct PluralForm { std::string key, text; };
// Selection among stored forms (ICU MessageFormat order): exact "=N", the CLDR category, "other", none.
[[nodiscard]] bool plural_forms_select(const std::vector<PluralForm>& forms, std::string_view language_code, const PluralOperands& count, bool ordinal, std::string& text);
[[nodiscard]] bool plural_forms_valid_key(std::string_view key) noexcept;
[[nodiscard]] bool plural_forms_parse_exact(std::string_view key, std::int64_t& value) noexcept;
[[nodiscard]] int plural_forms_key_rank(std::string_view key, std::int64_t& exact) noexcept;  // category keys in CLDR order (0..5), exact keys 6, others 7

}  // namespace jage::text

JAGE_FP_STRICT_END
