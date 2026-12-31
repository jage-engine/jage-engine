#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <functional>
#include <vector>

#include "jage/renderer/scene_clipmap.hpp"

// The scene clipmap's light walk (manual 15, "Scene clipmap", the light walk): which bricks a frame lights, on the CPU and in integers.
namespace jage::renderer {

// A brick of a level in absolute brick coordinates with its Chebyshev distance from the camera's brick.
struct ClipmapWalkBrick {
    std::uint32_t level = 0;
    ClipmapInt3 brick;
    std::int32_t distance = 0;
    [[nodiscard]] bool operator==(const ClipmapWalkBrick&) const noexcept = default;
};
// The walk's order: level, then distance, then coordinate.
[[nodiscard]] bool clipmap_walk_before(const ClipmapWalkBrick& a, const ClipmapWalkBrick& b) noexcept;

// The queue a set is lit from.
// Arrived: the bricks round geometry at rest that came, went or changed; what it shadows is a set of Events.
enum class ClipmapWalkQueue : std::uint8_t { Moving = 0, Arrived = 1, Events = 2, Scrolled = 3 };
// A brick this frame: lit now, passed in this round, or not ready, which holds its set.
enum class ClipmapWalkState : std::uint8_t { Take = 0, Skip = 1, Wait = 2 };

inline constexpr std::uint32_t kClipmapEventWalks = 2;  // full background walks an event owes until set_refine_walks names the tier's
inline constexpr std::uint32_t kClipmapNearWalks = 3;   // walks of the bricks round the camera between two full ones while a window moves
inline constexpr std::uint32_t kClipmapNearRest = 4;    // bricks a frame that what scrolled in leaves the background while near walks are owed
inline constexpr std::uint32_t kClipmapEventSets = 16;  // sets of a queue at most, the moving boxes' apart

// Rounds of a set: 1 + ceil(ln 0.03 / ln albedo), the albedo capped at 0.9, between 4 and 16.
[[nodiscard]] std::uint32_t clipmap_event_rounds(double albedo) noexcept;
// The events' share of a frame of `bricks` with every box moving: bricks - floor(bricks / 4) - 1, at least 1.
[[nodiscard]] std::uint32_t clipmap_event_share(std::uint32_t bricks) noexcept;
// The response model: 1 + ceil(ln 0.1 / ln albedo) rounds of ceil(set / share) frames.
[[nodiscard]] std::uint32_t clipmap_response_frames(std::uint32_t set_bricks, std::uint32_t bricks, double albedo) noexcept;

inline constexpr std::uint32_t kClipmapMeanSets = 31;  // ray sets a cell's mean counts at most: the newest weighs 2 / (n + 1), a sixteenth
inline constexpr std::uint32_t kClipmapTurns = 16;     // turns of a cell's ray set, one after the other
// The mean of ray sets a brick's cells keep: sets in it, the turn of the one taken last, and sets that still replace it while light passes from cell to cell.
struct ClipmapRaySets {
    std::uint8_t sets = 0, turn = 0, renew = 0, blend = 0;
    // Let the first full walk take over the preview gradually.
    void restart() noexcept { renew = kClipmapLightWalks; blend = std::min<std::uint8_t>(sets, kClipmapLightWalks / 2); }
    // The brick's next set, into a mean of at most `most`.
    void take(std::uint32_t most) noexcept;
    // the mean counts `most` sets at most from here on and its turns begin anew, as after light that jumped
    void cut(std::uint32_t most) noexcept { if (sets > most) { sets = static_cast<std::uint8_t>(most); turn = 0; } }
};

struct ClipmapWalkShares {
    std::uint32_t moving = 0, events = 0, background = 0;
    [[nodiscard]] bool operator==(const ClipmapWalkShares&) const noexcept = default;
};
// A sphere around a set that owes rounds: centre in world metres and radius.
struct ClipmapEventBound {
    std::array<double, 3> centre{};
    double radius = 0;
};

class ClipmapLightWalk {
public:
    using State = std::function<ClipmapWalkState(const ClipmapWalkBrick&)>;
    using Order = std::function<void(std::vector<ClipmapWalkBrick>&)>;

    void clear();
    // Full background walks an event owes and the last of a change of all light, each one more ray set of the cells' mean.
    void set_refine_walks(std::uint32_t walks) noexcept { refine_ = walks; }
    // Marks set `id` of a queue with its bricks: it owes its full rounds again, `most` at most, and a round that runs goes on from the brick it reached.
    void mark(ClipmapWalkQueue queue, std::uint64_t id, std::vector<ClipmapWalkBrick> bricks, double albedo, const ClipmapEventBound& bound, std::uint32_t most = 16);
    // The background owes at least `walks` full walks behind the one that runs.
    void owe_walks(std::uint32_t walks);
    // Out of the background's share `walks` more over the camera's brick and its neighbours on the two finest levels, kClipmapNearWalks between two full ones.
    void owe_near_walks(std::uint32_t walks) noexcept { near_owed_ = std::max(near_owed_, walks); }
    // One frame of `bricks` bricks into `out`: the queues by their shares; `order` gives a new background walk its bricks.
    ClipmapWalkShares take(std::uint32_t bricks, const State& state, const Order& order, std::vector<ClipmapWalkBrick>& out);

    [[nodiscard]] std::uint32_t walks_owed() const noexcept { return owed_; }
    [[nodiscard]] std::uint32_t background_bricks() const noexcept { return static_cast<std::uint32_t>(background_.size()); }
    // Sets of a queue that owe rounds, and their bricks together.
    [[nodiscard]] std::uint32_t sets_owing(ClipmapWalkQueue queue) const noexcept;
    [[nodiscard]] std::uint32_t bricks_owing(ClipmapWalkQueue queue) const noexcept;
    [[nodiscard]] std::uint32_t rounds_owing(ClipmapWalkQueue queue, std::uint64_t id) const noexcept;
    [[nodiscard]] std::uint32_t most_rounds(ClipmapWalkQueue queue) const noexcept;
    [[nodiscard]] bool idle() const noexcept;
    // Up to four bounds of the sets that owe rounds, nearest `camera` first; more than four sets give one sphere around all.
    [[nodiscard]] std::vector<ClipmapEventBound> bounds(const std::array<double, 3>& camera) const;

private:
    struct Set {
        ClipmapWalkQueue queue = ClipmapWalkQueue::Events;
        std::uint64_t id = 0;
        std::vector<ClipmapWalkBrick> bricks, carry;  // carry: bricks of the set before a mark that the running round still owes
        std::uint32_t rounds = 0, full = 0;           // owed, and as last marked
        bool started = false;                         // `reached` is a brick of the running round
        bool ended = false;                           // a round ended this frame
        ClipmapWalkBrick reached;
        ClipmapEventBound bound;
    };
    std::uint32_t take_sets(ClipmapWalkQueue queue, std::uint32_t limit, const State& state, std::vector<ClipmapWalkBrick>& out);
    std::uint32_t take_background(std::uint32_t limit, const State& state, const Order& order, std::vector<ClipmapWalkBrick>& out);
    [[nodiscard]] bool taken(const ClipmapWalkBrick& b) const;

    std::vector<Set> sets_;
    std::vector<ClipmapWalkBrick> background_, frame_;
    std::size_t cursor_ = 0;
    std::uint32_t owed_ = 0, all_owed_ = 0;  // walks owed with the one that runs; those of them a change of all light owes
    std::uint32_t refine_ = kClipmapEventWalks;
    std::uint32_t near_owed_ = 0, near_row_ = 0;  // near walks owed; those behind the last full one
    bool running_ = false, near_ = false, walk_ended_ = false;
    std::size_t next_set_ = 0;
};

}  // namespace jage::renderer
