#include "jage/text/plural.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>

#include "jage/text/language.hpp"
#include "jage/text/plural_data.hpp"

namespace jage::text {
namespace {

bool all_digits(std::string_view s) { for (const char c : s) if (c < '0' || c > '9') return false; return true; }
std::int64_t parse_int(std::string_view s) { std::int64_t v = 0; for (const char c : s) v = v * 10 + (c - '0'); return v; }
constexpr int kMaxExponent = 1000;  // a compact exponent past this names no number the rules take
std::string_view trim(std::string_view s) { while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1); while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.remove_suffix(1); return s; }
std::vector<std::string_view> split(std::string_view text, std::string_view sep) {
    std::vector<std::string_view> out;
    std::size_t start = 0;
    while (true) { const std::size_t i = text.find(sep, start); if (i == std::string_view::npos) { out.push_back(text.substr(start)); return out; } out.push_back(text.substr(start, i - start)); start = i + sep.size(); }
}

// relation := operand ('%' int)? ('=' | '!=') range (',' range)* ; range := int ('..' int)?
struct Relation {
    char operand = 'n';
    std::int64_t modulo = 0;
    bool negate = false;
    std::vector<std::pair<std::int64_t, std::int64_t>> ranges;
    static Relation parse(std::string_view text) {
        Relation r;
        const std::size_t not_equal = text.find("!=");
        const std::size_t op = not_equal != std::string_view::npos ? not_equal : text.find('=');
        r.negate = not_equal != std::string_view::npos;
        const std::string_view left = trim(text.substr(0, op));
        const std::string_view right = trim(text.substr(op + (r.negate ? 2 : 1)));
        const std::size_t mod = left.find('%');
        r.operand = trim(mod == std::string_view::npos ? left : left.substr(0, mod))[0];
        r.modulo = mod == std::string_view::npos ? 0 : parse_int(trim(left.substr(mod + 1)));
        for (const std::string_view item : split(right, ",")) {
            const std::string_view part = trim(item);
            const std::size_t dots = part.find("..");
            if (dots == std::string_view::npos) { const std::int64_t v = parse_int(part); r.ranges.emplace_back(v, v); }
            else r.ranges.emplace_back(parse_int(part.substr(0, dots)), parse_int(part.substr(dots + 2)));
        }
        return r;
    }
    bool matches(const PluralOperands& o) const {
        // the operand value: an integer, or a non-integer (n with a fraction) that never matches a range
        bool is_integer = true;
        std::int64_t value = 0;
        switch (operand) {
            case 'n': is_integer = o.n_is_integer(); value = o.i; break;
            case 'i': value = o.i; break;
            case 'v': value = o.v; break;
            case 'w': value = o.w; break;
            case 'f': value = o.f; break;
            case 't': value = o.t; break;
            case 'c': case 'e': value = o.e; break;
            default: break;
        }
        if (modulo != 0 && is_integer) value %= modulo;
        bool in_range = false;
        if (is_integer) for (const auto& [lo, hi] : ranges) if (value >= lo && value <= hi) { in_range = true; break; }
        return negate ? !in_range : in_range;
    }
};

// condition := and ('or' and)* ; and := relation ('and' relation)*
struct Condition {
    std::vector<std::vector<Relation>> or_groups;
    static Condition parse(std::string_view text) {
        Condition c;
        for (const std::string_view or_part : split(text, " or ")) { std::vector<Relation> group; for (const std::string_view and_part : split(or_part, " and ")) group.push_back(Relation::parse(trim(and_part))); c.or_groups.push_back(std::move(group)); }
        return c;
    }
    bool matches(const PluralOperands& o) const {
        for (const auto& group : or_groups) { bool all = true; for (const Relation& r : group) if (!r.matches(o)) { all = false; break; } if (all) return true; }
        return false;
    }
};

struct RuleSet {
    std::vector<std::pair<PluralCategory, Condition>> rules;
    std::vector<PluralCategory> categories;
    static RuleSet build(const data::PluralLocale& locale) {
        RuleSet set;
        for (const data::PluralRulePair& pair : locale.rules) {
            if (pair.category == nullptr) break;
            PluralCategory category = PluralCategory::Other;
            (void)plural_parse_key(pair.category, category);
            set.categories.push_back(category);
            if (category != PluralCategory::Other && pair.condition[0] != '\0') set.rules.emplace_back(category, Condition::parse(pair.condition));
        }
        if (std::find(set.categories.begin(), set.categories.end(), PluralCategory::Other) == set.categories.end()) set.categories.push_back(PluralCategory::Other);
        return set;
    }
    PluralCategory select(const PluralOperands& o) const { for (const auto& [category, condition] : rules) if (condition.matches(o)) return category; return PluralCategory::Other; }
};

const data::PluralLocale* find_locale(std::string_view code, bool ordinal) {
    const data::PluralLocale* rules = ordinal ? data::kOrdinalRules : data::kCardinalRules;
    const std::size_t count = ordinal ? data::kOrdinalRuleCount : data::kCardinalRuleCount;
    for (std::size_t i = 0; i < count; ++i) if (language_equal_ascii(rules[i].locale, code)) return &rules[i];
    return nullptr;
}

std::string resolve_locale(std::string_view language_code, bool ordinal) {
    std::string code = language_normalize(language_code);
    while (!code.empty()) {
        if (find_locale(code, ordinal) != nullptr) return code;
        const std::size_t dash = code.rfind('-');
        if (dash == std::string::npos) break;
        code.resize(dash);
    }
    return "und";
}

const RuleSet& resolve(std::string_view language_code, bool ordinal) {
    static std::mutex mutex;
    static std::map<std::string, RuleSet> cardinal, ordinals;
    static const RuleSet root = [] { RuleSet r; r.categories.push_back(PluralCategory::Other); return r; }();
    std::lock_guard<std::mutex> lock(mutex);
    std::map<std::string, RuleSet>& cache = ordinal ? ordinals : cardinal;
    const std::string key = language_lower_ascii(language_code);
    const auto it = cache.find(key);
    if (it != cache.end()) return it->second;
    const std::string locale = resolve_locale(language_code, ordinal);
    const data::PluralLocale* data_locale = locale == "und" ? nullptr : find_locale(locale, ordinal);
    return cache.emplace(key, data_locale == nullptr ? root : RuleSet::build(*data_locale)).first->second;
}

}  // namespace

PluralOperands PluralOperands::from_integer(std::int64_t value) noexcept { PluralOperands o; o.i = value < 0 ? -value : value; return o; }
PluralOperands PluralOperands::from_double(double value) {
    char buf[64];
    std::snprintf(buf, sizeof buf, "%.15g", value);
    PluralOperands o;
    if (!parse(buf, o)) { std::snprintf(buf, sizeof buf, "%.17g", value); (void)parse(buf, o); }
    return o;
}

bool PluralOperands::parse(std::string_view text, PluralOperands& out) {
    out = PluralOperands{};
    std::string s(trim(text));
    if (s.empty()) return false;
    if (s[0] == '-' || s[0] == '+') s.erase(0, 1);
    int exponent = 0;
    const std::size_t exp_index = s.find_first_of("cCeE");
    if (exp_index != std::string::npos) {
        const std::string_view e = std::string_view(s).substr(exp_index + 1);
        if (e.empty() || !all_digits(e)) return false;
        for (const char c : e) { exponent = exponent * 10 + (c - '0'); if (exponent > kMaxExponent) return false; }
        s.resize(exp_index);
    }
    const std::size_t dot = s.find('.');
    std::string int_digits = dot == std::string::npos ? s : s.substr(0, dot);
    std::string frac_digits = dot == std::string::npos ? std::string() : s.substr(dot + 1);
    if (int_digits.empty() || !all_digits(int_digits) || !all_digits(frac_digits)) return false;
    if (exponent > 0) {
        const std::size_t shift = std::min<std::size_t>(static_cast<std::size_t>(exponent), frac_digits.size());
        int_digits += frac_digits.substr(0, shift);
        frac_digits.erase(0, shift);
        if (static_cast<std::size_t>(exponent) > shift) int_digits += std::string(static_cast<std::size_t>(exponent) - shift, '0');
    }
    const std::size_t nz = int_digits.find_first_not_of('0');
    int_digits = nz == std::string::npos ? "0" : int_digits.substr(nz);
    if (int_digits.size() > 18) return false;
    out.i = parse_int(int_digits);
    out.v = static_cast<int>(frac_digits.size());
    const std::size_t tz = frac_digits.find_last_not_of('0');
    const std::string trimmed = tz == std::string::npos ? std::string() : frac_digits.substr(0, tz + 1);
    out.w = static_cast<int>(trimmed.size());
    if (out.v > 18) return false;
    out.f = out.v == 0 ? 0 : parse_int(frac_digits);
    out.t = out.w == 0 ? 0 : parse_int(trimmed);
    out.e = exponent;
    return true;
}

const char* cldr_version() noexcept { return data::kCldrVersion; }
PluralCategory plural_select(std::string_view code, std::int64_t value) { return resolve(code, false).select(PluralOperands::from_integer(value)); }
PluralCategory plural_select(std::string_view code, const PluralOperands& o) { return resolve(code, false).select(o); }
PluralCategory plural_select_ordinal(std::string_view code, std::int64_t value) { return resolve(code, true).select(PluralOperands::from_integer(value)); }
PluralCategory plural_select_ordinal(std::string_view code, const PluralOperands& o) { return resolve(code, true).select(o); }
std::vector<PluralCategory> plural_categories(std::string_view code, bool ordinal) { return resolve(code, ordinal).categories; }
std::string plural_resolve_locale(std::string_view code, bool ordinal) { return resolve_locale(code, ordinal); }

std::string_view plural_key(PluralCategory c) noexcept {
    switch (c) { case PluralCategory::Zero: return "zero"; case PluralCategory::One: return "one"; case PluralCategory::Two: return "two"; case PluralCategory::Few: return "few"; case PluralCategory::Many: return "many"; default: return "other"; }
}

bool plural_parse_key(std::string_view key, PluralCategory& category) noexcept {
    const std::string k = language_lower_ascii(trim(key));
    if (k == "zero") { category = PluralCategory::Zero; return true; }
    if (k == "one") { category = PluralCategory::One; return true; }
    if (k == "two") { category = PluralCategory::Two; return true; }
    if (k == "few") { category = PluralCategory::Few; return true; }
    if (k == "many") { category = PluralCategory::Many; return true; }
    if (k == "other") { category = PluralCategory::Other; return true; }
    category = PluralCategory::Other;
    return false;
}

bool plural_forms_parse_exact(std::string_view key, std::int64_t& value) noexcept {
    value = 0;
    if (key.size() < 2 || key[0] != '=') return false;
    std::size_t index = 1;
    bool negative = false;
    if (key[1] == '-' || key[1] == '+') { negative = key[1] == '-'; index = 2; if (key.size() == 2) return false; }
    std::int64_t result = 0;
    for (; index < key.size(); ++index) {
        const int digit = key[index] - '0';
        if (digit < 0 || digit > 9) return false;
        if (result > (INT64_MAX - digit) / 10) return false;
        result = result * 10 + digit;
    }
    value = negative ? -result : result;
    return true;
}

bool plural_forms_valid_key(std::string_view key) noexcept {
    if (key.empty()) return false;
    PluralCategory c;
    if (plural_parse_key(key, c) && std::string(key) == language_lower_ascii(key)) return true;
    std::int64_t v;
    return plural_forms_parse_exact(key, v);
}

int plural_forms_key_rank(std::string_view key, std::int64_t& exact) noexcept {
    exact = 0;
    static constexpr std::string_view order[] = {"zero", "one", "two", "few", "many", "other"};
    for (int i = 0; i < 6; ++i) if (key == order[i]) return i;
    return plural_forms_parse_exact(key, exact) ? 6 : 7;
}

namespace {
bool try_find(const std::vector<PluralForm>& forms, std::string_view key, std::string& text) {
    for (const PluralForm& form : forms) if (language_equal_ascii(form.key, key) && !form.text.empty()) { text = form.text; return true; }
    return false;
}
}  // namespace

bool plural_forms_select(const std::vector<PluralForm>& forms, std::string_view language_code, const PluralOperands& count, bool ordinal, std::string& text) {
    text.clear();
    if (forms.empty()) return false;
    if (count.v == 0 && count.e == 0) for (const PluralForm& form : forms) { std::int64_t exact; if (plural_forms_parse_exact(form.key, exact) && exact == count.i && !form.text.empty()) { text = form.text; return true; } }
    const std::string_view category = plural_key(ordinal ? plural_select_ordinal(language_code, count) : plural_select(language_code, count));
    if (try_find(forms, category, text)) return true;
    return category != "other" && try_find(forms, "other", text);
}

}  // namespace jage::text
