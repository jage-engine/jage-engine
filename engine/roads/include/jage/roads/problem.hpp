#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN
namespace jage::roads {

enum class Level : std::uint8_t { error, warning, info };

struct Problem {
    std::string item, field, sentence;
    Level level = Level::error;
    struct {
        std::string way;
        double metre = 0, actual = 0, required = 0;
    } measure{};
};

using Problems = std::vector<Problem>;
[[nodiscard]] bool has_errors(const Problems& problems) noexcept;

}  // namespace jage::roads
JAGE_FP_STRICT_END
