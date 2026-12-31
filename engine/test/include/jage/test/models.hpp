#pragma once
// Models a test writes into its project.
#include <string>
#include <utility>

#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::test {

// The text of an .obj file: a closed box of these sides round its own middle.
[[nodiscard]] inline std::string closed_box_obj(double x, double y, double z) {
    std::string out;
    for (const double side : {-0.5, 0.5})
        for (const auto& [u, v] : {std::pair{-0.5, -0.5}, std::pair{0.5, -0.5}, std::pair{0.5, 0.5}, std::pair{-0.5, 0.5}})
            out += "v " + std::to_string(u * x) + " " + std::to_string(v * y) + " " + std::to_string(side * z) + "\n";
    return out + "f 1 4 3 2\nf 5 6 7 8\nf 1 2 6 5\nf 4 8 7 3\nf 1 5 8 4\nf 2 3 7 6\n";
}

}  // namespace jage::test

JAGE_FP_STRICT_END
