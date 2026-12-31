#pragma once
#include "jage/schema/schema.hpp"
#include "jage/schema/types.hpp"

JAGE_FP_STRICT_BEGIN
namespace jage::roads {

enum class RoadAnswer : std::uint8_t { Auto, Round, Island, Split, Narrow, StepBack, Stand };

struct RoadNeeds {
    schema::StringId tag{};
    double clear = 0, lane = 2.75;
    RoadAnswer answer = RoadAnswer::Auto;
};

}  // namespace jage::roads
JAGE_SCHEMA_TRAITS_NAMED(jage::roads::RoadNeeds, "RoadNeeds");
JAGE_FP_STRICT_END
