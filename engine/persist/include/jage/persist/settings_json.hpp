// Numbers of a hosted server's settings object: one outside its range refuses the settings with the key and the range (manual 33).
#pragma once

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>

#include "jage/core/json.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::persist::detail {

inline bool read_number(const core::json::Value& settings, const char* key, double low, double high, double& dst, std::string& error) {
    const core::json::Value* x = settings.find(key);
    if (x == nullptr) return true;
    if (!x->is_number() || !(x->as_double() >= low && x->as_double() <= high)) {
        const auto limit = [](double d) {
            char text[32];
            std::snprintf(text, sizeof text, std::abs(d) < 1e16 && std::floor(d) == d ? "%.0f" : "%g", d);
            return std::string(text);
        };
        error = std::string(key) + " takes a number from " + limit(low) + " to " + limit(high);
        return false;
    }
    dst = x->as_double();
    return true;
}

template <class T>
bool read_count(const core::json::Value& settings, const char* key, double low, double high, T& dst, std::string& error) {
    double d = static_cast<double>(dst);
    if (!read_number(settings, key, low, high, d, error)) return false;
    dst = static_cast<T>(d);
    return true;
}

}  // namespace jage::persist::detail

JAGE_FP_STRICT_END
