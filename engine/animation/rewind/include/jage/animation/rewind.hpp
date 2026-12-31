#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/animation/watch.hpp"
#include "jage/core/json.hpp"
#include "jage/core/lifetime.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// The last seconds of a figure: every tick with its reason, every frame as it was drawn (manual chapter 32, "Rewind").
// This library is part of `jage` and its editor alone; a player links none of it.
namespace jage::animation::rewind {

inline constexpr std::uint32_t kFileVersion = 2;
inline constexpr std::string_view kFileEnding = ".animrewind";
inline constexpr float kDefaultSeconds = 30, kMostSeconds = 300;
inline constexpr std::size_t kUnasked = 4;       // figures looked at when the scene marks none
inline constexpr float kFrameGap = 0.2f;         // of a tick, between two kept frames of it
inline constexpr std::size_t kLayers = 4, kEvents = 4, kModifiers = 4;
inline constexpr std::size_t kOpenRows = 5, kLeftOutRows = 3;

struct LayerSeen {
    std::int16_t state = -1, next = -1;
    float progress = 0, time = 0, weight = 0;    // the transition's share done, the state's time in loops
};
struct EventSeen {
    std::uint32_t name = 0;                      // in Recording::events
    float time = 0;
};
struct Ranked {
    std::int32_t take = -1;
    float time = 0, cost = 0, pose = 0, path = 0, bias = 0;
    RowRefusal refused = RowRefusal::None;
    bool goes_on = false;
};

// What a tick asked for, what it played and why.
// A movement modifier on the figure: `name` a place in Recording::modifiers, `share` how far it has come in.
struct ModifierSeen { std::uint32_t name = 0; float strength = 0, share = 0; bool leaving = false; };
struct Tick {
    std::uint64_t step = 0;
    std::int32_t take = -1, from_take = -1;      // now, and before the tick
    float time = 0, from_time = 0, cost = 0;
    bool matching = false, searched = false, cut = false, run_out = false;
    bool by_turn = false, other_kind = false, ranked = false;
    std::uint8_t contacts = 0;                   // bit 0 left, bit 1 right
    std::uint32_t tags = 0, playing_tags = 0, kind_tags = 0;
    bool kinds_only = false, from_start = false;
    float asked_turn = 0;
    std::uint8_t asked_count = 0, layer_count = 0, event_count = 0;
    std::array<TrajectoryPoint, 4> asked{};      // the path that was wanted
    std::array<TrajectoryPoint, 3> path{};       // the take's from here
    std::array<LayerSeen, kLayers> layers{};
    std::array<EventSeen, kEvents> events{};
    std::array<ModifierSeen, kModifiers> modifiers{};
    std::uint8_t modifier_count = 0;
    std::uint32_t first_row = 0, row_count = 0;  // of Recording::rows
    // what the search took besides, to rank its rows; no file holds it
    std::int32_t database = -1, from_frame = -1;
    float pose_weight = 1, trajectory_weight = 1, continuing_bias = 0;
};
struct Placed { Vec3 t{}; Quat r{}; };
struct Frame {
    std::uint64_t step = 0;
    float alpha = 0;
    Mat4 root;
    Vec3 scale{1, 1, 1};                         // every bone's, unless `scales`
    bool scales = false;
    std::array<float, 2> contacts{}, ground{};   // of the feet; the ground over the figure's origin
    std::uint32_t first_scale = 0, first_target = 0, target_count = 0;
};
struct Take { std::string name; float duration = 0; bool loop = false; std::uint32_t tags = 0, names = 0; };  // `names`: of tag_sets
struct LayerNames { std::string name; std::vector<std::string> states; };

// Complete in itself: neither the project nor its clips are needed to look at it.
struct Recording {
    std::string figure, engine;
    float tick_seconds = 1.0f / 60;
    Quat to_model{};                             // from the paths' space, which looks along +z, to the figure's
    std::vector<std::string> bones;
    std::vector<std::int32_t> parents;
    std::array<std::int32_t, 2> feet{-1, -1};
    std::array<std::array<Vec3, 2>, 2> soles{};  // under each foot's ankle and under its ball, in the foot's own space
    std::vector<Take> takes;
    std::vector<std::vector<std::string>> tag_sets;  // what each database calls the bits of its tags, the lowest first
    std::vector<LayerNames> layers;
    std::vector<std::string> events;
    std::vector<std::string> modifiers;
    std::vector<Tick> ticks;
    std::vector<Frame> frames;
    std::vector<Placed> placed;                  // bones.size() a frame, in the figure's space
    std::vector<Vec3> scales;
    std::vector<SolverTarget> targets;
    std::vector<Ranked> rows;
    std::vector<std::shared_ptr<const PoseDatabase>> databases;  // while it is live; no file holds them
    std::vector<std::int32_t> first_take;        // per database its first row in `takes`

    [[nodiscard]] float seconds() const noexcept;
    // Seconds of a place on the recording's own clock, 0 at its first tick.
    [[nodiscard]] double at(std::uint64_t step, float alpha) const noexcept;
    [[nodiscard]] double at(const Frame& f) const noexcept { return at(f.step, f.alpha); }
    void pose(std::size_t frame, Pose& model) const;
    // The tick a frame shows, its last one done; -1 without one.
    [[nodiscard]] std::ptrdiff_t tick_of(std::size_t frame) const noexcept;
    // The frame nearest to a step, the last one that shows it; -1 without frames.
    [[nodiscard]] std::ptrdiff_t frame_of(std::uint64_t step) const noexcept;
    // The tick that brought what plays in one, its last change up to there; -1 when it lies before the recording.
    [[nodiscard]] std::ptrdiff_t change_of(std::size_t tick) const noexcept;
    [[nodiscard]] std::span<const Ranked> rows_of(const Tick& t) const noexcept JAGE_LIFETIMEBOUND;
};

// The place on the ground under the sole of a foot of `feet`, in the world.
[[nodiscard]] Vec3 under_foot(const Recording& r, const Frame& f, const Pose& model, std::size_t side);
// Ranks the rows of a tick's search, and of the one that brought what plays, from what the ticks kept; false when it made none or the recording is no longer live.
bool rank(Recording& r, std::size_t tick);
void rank_all(Recording& r);
void rank_cuts(Recording& r);

struct Cut {
    std::size_t tick = 0;
    std::int32_t layer = -1;                     // of the graph; -1: a take of the matcher
    std::string what, why;                       // one sentence each
};
[[nodiscard]] std::vector<Cut> cuts(const Recording& r);
[[nodiscard]] std::string take_name(const Recording& r, std::int32_t take);
// "tag walk": the names the database of `take` gives them, and the number of one it does not name.
[[nodiscard]] std::string tag_names(const Recording& r, std::int32_t take, std::uint32_t tags);
// Why a row of a tick's search was left out: "not allowed: tag fight"; empty for one that was open.
[[nodiscard]] std::string refusal_text(const Recording& r, const Ranked& row);
[[nodiscard]] std::string_view solver_text(SolverKind kind) noexcept;
struct Fact { std::string label, text; };
// A tick in words. The first says what plays instead of what since when and has no label; then why, its time, the tags, the layers, the events.
[[nodiscard]] std::vector<Fact> describe(const Recording& r, std::size_t tick);
// One row of a tick's search in a sentence: its take, its cost and the parts of it, and why it was left out.
[[nodiscard]] std::string row_text(const Recording& r, const Tick& t, const Ranked& row);
[[nodiscard]] core::json::Value tick_json(const Recording& r, std::size_t tick);
[[nodiscard]] core::json::Value summary_json(const Recording& r);

// Little endian, versioned; only the takes, rows and names the ticks use go into it.
[[nodiscard]] std::vector<std::uint8_t> write(const Recording& r);
[[nodiscard]] bool read(std::span<const std::uint8_t> bytes, Recording& out, std::string& error);

// The recorder of the program: off until a world starts.
struct Figure {
    ecs::Entity entity;
    std::string name;
    float seconds = 0;                           // kept now
    std::size_t ticks = 0, frames = 0, bytes = 0;
    bool marked = false;                         // by AnimationWatch or by `watch`
};
void start(std::uint64_t world, float seconds = kDefaultSeconds);
void stop(std::uint64_t world);                  // and gives back what it kept
[[nodiscard]] bool recording(std::uint64_t world);
// Marks one figure, as its AnimationWatch would; `seconds` 0 takes the mark away.
void watch(std::uint64_t world, ecs::Entity entity, float seconds);
[[nodiscard]] std::vector<Figure> figures(std::uint64_t world);
// A copy to look at. `poses` off leaves the frames' bones out.
[[nodiscard]] bool snapshot(std::uint64_t world, ecs::Entity entity, Recording& out, bool poses = true);
// Draws every figure of the world as it stood; the next tick or `live` ends it.
void show(std::uint64_t world, std::uint64_t step, float alpha);
void live(std::uint64_t world);
struct Place { std::uint64_t step = 0; float alpha = 0; };
[[nodiscard]] std::optional<Place> shown(std::uint64_t world);

}  // namespace jage::animation::rewind

JAGE_FP_STRICT_END
