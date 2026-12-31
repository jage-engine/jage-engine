#pragma once
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "jage/core/lifetime.hpp"
#include "jage/text/plural.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// Placeholder parameters, ported 1:1 from SilentFuture's localisation library; unsupplied placeholders stay verbatim.
namespace jage::text {

struct LocalizedTerm { std::string term; };  // a parameter value that is itself a term
using ParameterValue = std::variant<std::int64_t, double, std::string, LocalizedTerm, float>;  // a float rounds on its own digits

class Parameters {
public:
    Parameters& set(std::string_view name, ParameterValue value) JAGE_LIFETIMEBOUND { named_[std::string(name)] = std::move(value); return *this; }
    Parameters& add(ParameterValue value) JAGE_LIFETIMEBOUND { indexed_.push_back(std::move(value)); return *this; }
    [[nodiscard]] bool get(std::string_view name, ParameterValue& value) const;
private:
    std::map<std::string, ParameterValue, std::less<>> named_;
    std::vector<ParameterValue> indexed_;
};

struct PluralCountScan {
    bool has_integer = false; PluralOperands integer;
    bool has_marked = false; PluralOperands marked;
    [[nodiscard]] bool count(PluralOperands& out) const { if (has_marked) { out = marked; return true; } out = integer; return has_integer; }
};

[[nodiscard]] bool parameter_resolve(std::string_view name, const Parameters* local, const std::vector<const Parameters*>& globals, ParameterValue& value);
void parameter_scan_plural_count(std::string_view text, const Parameters* local, const std::vector<const Parameters*>& globals, bool marker_priority, PluralCountScan& scan);
[[nodiscard]] std::string parameter_apply(std::string_view text, const Parameters* local, const std::vector<const Parameters*>& globals, const std::function<std::string(std::string_view)>& localize_term, bool localize_string_values, std::string_view language = {});
[[nodiscard]] std::vector<std::string> parameter_referenced_names(std::string_view text);
[[nodiscard]] bool parameter_number(const ParameterValue& value, PluralOperands& operands);        // any numeric value
[[nodiscard]] bool parameter_i2_integer(const ParameterValue& value, PluralOperands& operands);    // the I2 rule: a 32-bit integer

}  // namespace jage::text

JAGE_FP_STRICT_END
