#pragma once
#include <cstddef>
#include <span>
#include <vector>

#include "jage/animation/animator.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::animation::detail {

// Where the parts of a state stand in its next version, -1: gone.
struct PartPlaces {
    std::vector<int> same;                 // with the values it had, turned on or off
    std::vector<int> like;                 // else one of its kind at its place
};
[[nodiscard]] PartPlaces part_places(std::span<const MovePart> was, std::span<const MovePart> is);
// Where the layers and states of a graph stand in the one that takes its place, -1: gone.
struct GraphPlaces {
    std::vector<int> layers;
    std::vector<std::vector<int>> states;  // for each layer, those of the layer that drives it
    std::vector<std::vector<PartPlaces>> parts;  // of each of these states
};
// By name and path; what an edit gave another name or group is known by its own name, else by its place among as many.
[[nodiscard]] GraphPlaces places_in(const Graph& from, const Graph& to);
// A layer's clocks with the numbers its states have now; false when the state it was in is gone.
bool move_states(AnimatorLayerState& layer, std::span<const int> states);
void carry_state(const Graph& from, const Definition& to, const GraphPlaces& places, AnimatorState& s);

// Pairs what is in both lists and not paired yet; `same(i, k)` says what belongs together.
template <typename Same> void pair_up(std::vector<int>& places, std::vector<bool>& taken, Same&& same) {
    for (std::size_t i = 0; i < places.size(); ++i)
        for (std::size_t k = 0; places[i] < 0 && k < taken.size(); ++k)
            if (!taken[k] && same(i, k)) {
                places[i] = static_cast<int>(k);
                taken[k] = true;
            }
}

}  // namespace jage::animation::detail

JAGE_FP_STRICT_END
