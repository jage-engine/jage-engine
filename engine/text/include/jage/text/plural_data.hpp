#pragma once
#include <cstddef>

// Generated CLDR plural rule tables (tools/text/generate_plural_tables.py). See plural.hpp.
namespace jage::text::data {
struct PluralRulePair { const char* category; const char* condition; };
struct PluralLocale { const char* locale; PluralRulePair rules[6]; };
extern const char* const kCldrVersion;
extern const PluralLocale kCardinalRules[];
extern const std::size_t kCardinalRuleCount;
extern const PluralLocale kOrdinalRules[];
extern const std::size_t kOrdinalRuleCount;
}  // namespace jage::text::data
