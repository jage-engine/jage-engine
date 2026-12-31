// The most a gust field does to what stands in it, for boxes and shadows that must hold a swaying thing (manual 38).
#pragma once
#include "jage/core/fp_strict.hpp"
#include "jage/weather/gusts.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::weather {

// The greatest speed over the mean wind the field shows a reader anywhere, and the most that changes in a second.
struct GustBounds {
    float speed = 1, rate = 0;
};
// `exposure`: the greatest one of the ground in question; an inactive field gives 1 and 0.
[[nodiscard]] GustBounds gust_bounds(const GustField& field, GustReader reader, float exposure = 1);

}  // namespace jage::weather

JAGE_FP_STRICT_END
