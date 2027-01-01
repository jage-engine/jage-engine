#pragma once
#include "detail.hpp"
#include "jage/roads/railway.hpp"
#include <memory>
#include "jage/scripting/text_output.hpp"

namespace jage::roads::detail {
struct Departure {
    Railway railway;
    std::vector<RailRoute> routes;
    Document network;
    double ground = 0;
};
std::shared_ptr<const Departure> rail_departure(std::uint64_t id);
Value rail_report(const Document& d, Kinds kinds, Problems& problems, double ground, double seconds, bool keep);
std::uint32_t rail_sample(scripting::TextOutput out, Text request);
bool rail_release(std::uint64_t id);
}  // namespace jage::roads::detail
