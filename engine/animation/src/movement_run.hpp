#pragma once
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "graph_places.hpp"
#include "jage/animation/animator.hpp"
#include "jage/animation/movement.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// The clocks and the arbitration of a figure's movement modifiers, without a world or a library.
namespace jage::animation::detail {

using DocMap = std::map<std::uint64_t, std::shared_ptr<const MoveModifier>>;
struct ModifierDocs {
    const DocMap* all = nullptr;
    const DocMap* replaced = nullptr;     // what a file held until this tick
    [[nodiscard]] const MoveModifier* find(std::uint64_t id) const { return in(all, id); }
    [[nodiscard]] const MoveModifier* before(std::uint64_t id) const {
        const MoveModifier* was = in(replaced, id);
        return was != nullptr ? was : find(id);
    }

private:
    [[nodiscard]] static const MoveModifier* in(const DocMap* map, std::uint64_t id) {
        if (map == nullptr) return nullptr;
        const auto it = map->find(id);
        return it != map->end() ? it->second.get() : nullptr;
    }
};
// A part of a state of the figure's graph, with the state's weight.
struct StatePart {
    const MovePart* part = nullptr;
    std::uint32_t key = 0;                // the same in every tick: layer, state and place
    float weight = 0, weight_before = 0;
    float layer = 1;                      // the weight of its layer: the state's own when it is all there
    bool stays = false;                   // of the state its layer is in or goes to, not of one it leaves
};
struct WorkingPart {
    const MovePart* part = nullptr;
    std::uint32_t serial = 0, index = 0;
    std::int32_t rank = 0;
    std::uint32_t age = 0;
    float strength = 0, weight = 0;
    bool on = false;                      // works, or comes in
    float direction = 0;
    std::uint32_t seed = 0;
    std::uint64_t of = 0;                 // its modifier
    PartRests rests = PartRests::Works;   // without what lies over it
    bool fell = false;
};
// The state a layer is in or goes to, before it is known which parts work there.
struct LayerNow {
    LayerParts parts{};
    bool entered = false;                 // since the last tick, also from itself
};
struct FollowedStrength { std::uint64_t modifier = 0; float strength = 0; };
// Of a key: the part's layer, state and place.
[[nodiscard]] constexpr std::uint32_t key_of(std::size_t layer, std::size_t state, std::size_t part) noexcept { return static_cast<std::uint32_t>(layer << 21 | state << 5 | part); }
[[nodiscard]] constexpr std::uint32_t layer_of_key(std::uint32_t key) noexcept { return key >> 21; }
[[nodiscard]] constexpr std::uint32_t state_of_key(std::uint32_t key) noexcept { return key >> 5 & 0xFFFF; }
[[nodiscard]] constexpr std::uint32_t place_of_key(std::uint32_t key) noexcept { return key & 31; }
inline constexpr std::uint32_t kNoKey = ~std::uint32_t{0};  // of a part that is gone
static_assert(kMostParts == 32);
// The parts of a state of a layer, or of the one that drives the layer.
[[nodiscard]] std::span<const MovePart> parts_of_state(const Graph& graph, std::size_t layer, std::int32_t state) noexcept;
// A part this machine said had begun: enough to say that it ended, whatever has become of its figure.
struct ToldPart {
    MovePart part{};
    std::uint64_t of = 0;                 // its modifier, or the graph of its state
    std::uint32_t index = 0;              // its place there, of a state its key
    std::uint16_t entries = 0;            // of the layer that is in the state
    PartTurn last{};                      // as it stood in the last tick it worked
};
struct Told {
    std::uint64_t graph = 0;              // whose states it spoke of
    bool looked = false;                  // in this tick
    std::vector<ToldPart> parts;
};
struct FigureTick {
    float dt = 0;
    float speed = 0;                      // m/s over the ground
    float phase = -1;                     // in a pair of steps, below 0 without one
    std::uint8_t feet = 0;                // on the ground: 1 left, 2 right
    std::uint32_t recorded = 0;           // the serial of the modifier whose take plays, 0: none
    bool works = true;                    // its animator does: else no part does, and what goes by a take stays as it was
    bool falls = false, lies = false;     // it has a physical assembly; that lies or gets up
    std::span<const StatePart> states{};
    std::uint64_t graph = 0;              // whose states carry them, 0: none do
    std::span<const LayerNow> layers{};   // where each of its layers is
    const Graph* before = nullptr;        // the graph the figure's own record names
    std::span<const FollowedStrength> followed{};
};

// Nobody moves or steers a figure that lies in a fall of its own.
void hold_down(MovePace& pace) noexcept;

// Where in a pair of steps a figure is; a loop without marks is one only under a figure that moves.
[[nodiscard]] bool steps_at(const Clip& clip, float seconds, float speed, double& phase);
[[nodiscard]] std::string asset_text(std::uint64_t id);  // 16 hex digits, nothing for none
[[nodiscard]] std::string short_name(std::string_view name);  // LeftArm as files write it: left_arm

// How far a modifier has come in, `alpha` of the way through the tick `clock`.
[[nodiscard]] float presence(const ActiveModifier& a, std::uint32_t clock, float alpha, float tick_seconds) noexcept;
[[nodiscard]] ActiveModifier* find_active(MoveModifiers& m, std::uint64_t id) noexcept;
[[nodiscard]] const ActiveModifier* find_active(const MoveModifiers& m, std::uint64_t id) noexcept;
bool put_on(MoveModifiers& m, std::uint64_t id, const MoveModifier& doc, const PutOptions& options, bool follows);
bool take_off(MoveModifiers& m, std::uint64_t id, const MoveModifier& doc);
// Whether a modifier ends with its parts, as a reaction does.
[[nodiscard]] bool ends_itself(const MoveModifier& doc) noexcept;
// The parts at work `alpha` of the way through the last tick, the lowest first.
void working_parts(const MoveModifiers& m, const ModifierDocs& docs, std::span<const StatePart> states, float alpha, std::vector<WorkingPart>& out);
void step_modifiers(MoveModifiers& m, const ModifierDocs& docs, const FigureTick& in, std::vector<WorkingPart>& scratch, MoveEffect& out);

// Brings what this machine has said of a figure to what works on it after a tick. `graph`: the one the figure's record names; not `loud`: nothing is heard of it;
// `known`: it had a tick here before, else what works is there without a start, but for a modifier that came in this very tick.
void tell_parts(Told& told, const MoveModifiers& m, const ModifierDocs& docs, const Graph* graph, const AnimatorState* state, bool loud, bool known, std::vector<PartEvent>& out);
void tell_ends(Told& told, std::vector<PartEvent>& out);

// A figure's graph gave way to another version of it while it played.
struct GraphEdit {
    std::uint64_t id = 0;
    const Graph &from, &to;
    const GraphPlaces& places;
};
// The key a part has now, kNoKey when it is gone; `strict`: also when it has other values now.
[[nodiscard]] std::uint32_t moved_key(const GraphEdit& edit, std::uint32_t key, bool strict);
// Brings a figure's record of its parts, and what was said of them, to the places they have now: what goes on goes on, what came or went is news.
void move_record(const GraphEdit& edit, MoveModifiers& m);
void move_told(const GraphEdit& edit, Told& told);

// What the parts do by the ticks of their kinds: all of them, and each modifier by itself.
[[nodiscard]] std::uint64_t modifier_by(const MoveModifiers& m, std::uint32_t serial) noexcept;  // 0 for the states of the graph
void together(const MoveModifiers& m, std::span<const WorkingPart> parts, std::vector<TogetherRow>& out);

}  // namespace jage::animation::detail

JAGE_FP_STRICT_END
