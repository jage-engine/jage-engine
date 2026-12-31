#pragma once
#include <cstdint>

#include "jage/core/loop_time.hpp"
#include "jage/schema/schema.hpp"
#include "jage/schema/types.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// The simulation tier's tracks (manual chapter 43): enableable components on the entity they move, hashed, snapshotted
// and saved with it.
namespace jage::tween {

// How a tween repeats: Restart from the start, Yoyo back and forth, Incremental onward by the span each loop.
enum class Loop : std::uint8_t { Restart = 0, Yoyo = 1, Incremental = 2 };
// The lane of a track; Field is a slot of TweenFields, Delay is a slot of TweenDelays, Stage is a presentation-stage row.
enum class Lane : std::uint8_t { Position = 0, Rotation = 1, Scale = 2, Field = 3, Delay = 4, Stage = 0x80 };
// Coordinate space of a transform track: Local writes Transform directly; World resolves against the parent's transform of the step.
enum class Space : std::uint8_t { Local = 0, World = 1 };
enum class TweenEventKind : std::uint8_t { Started = 0, LoopDone = 1, Completed = 2, Killed = 3, Rewound = 4 };

// Axis mask bits for transform tracks: unmasked axes are never written, so disjoint tracks on one entity compose.
inline constexpr std::uint8_t kAxisX = 1;
inline constexpr std::uint8_t kAxisY = 2;
inline constexpr std::uint8_t kAxisZ = 4;
inline constexpr std::uint8_t kAxisXY = kAxisX | kAxisY;
inline constexpr std::uint8_t kAxisXZ = kAxisX | kAxisZ;
inline constexpr std::uint8_t kAxisYZ = kAxisY | kAxisZ;
inline constexpr std::uint8_t kAxisXYZ = kAxisX | kAxisY | kAxisZ;

// TweenClock::flags
inline constexpr std::uint8_t kFlagSnap = 1;          // values rounded to whole numbers
inline constexpr std::uint8_t kFlagPaused = 2;        // off by a pause: kept until resumed or killed
inline constexpr std::uint8_t kFlagEuler = 4;         // rotation: Euler degrees in from.xyz and to.xyz
inline constexpr std::uint8_t kFlagInstant = 8;       // zero duration after a delay: the end value lands when the delay ends
inline constexpr std::uint8_t kFlagActive = 16;       // a field or channel slot holds a running or paused track
inline constexpr std::uint8_t kFlagReverse = 32;      // negative combined time scale (plays backward)
inline constexpr std::uint8_t kFlagWatched = 64;      // events go to the world's ordered event list
inline constexpr std::uint8_t kFlagRecordEvents = 128;  // opt in to TweenEvents on the entity

// TweenClock::channel_flags
inline constexpr std::uint8_t kChanHasLoopDelay = 1;  // cold spec carries a non-zero per-loop delay
inline constexpr std::uint8_t kChanHasEndDelay = 2;   // cold spec carries a non-zero end delay
inline constexpr std::uint8_t kChanHoldingLoop = 4;   // holding at the previous loop's end until phase.fraction reaches 0
inline constexpr std::uint8_t kChanHoldingEnd = 8;    // holding at the final end value until phase.fraction reaches 0
inline constexpr std::uint8_t kChanWorld = 16;        // Space::World: stepped by tween.world against the parent's transform

inline constexpr std::uint16_t kDefaultKeepSteps = 64;
inline constexpr std::uint32_t kSweepEvery = 8;  // ended tracks are removed on steps divisible by it, once their window has passed
inline constexpr std::int64_t kTimeScaleOne = std::int64_t{1} << 32;  // time scales are signed 32.32

// One track's hot clock (48 B): everything the per-step kernel reads while a forward play stays inside its loop.
struct TweenClock {
    core::LoopTime phase{};       // whole loops plus the fraction; below zero while the delay runs
    core::LoopTime per_step{};    // loops per base step at the combined time scale, derived for `step_hz`
    std::int32_t loops = 1;       // loops to play, -1 endless
    std::uint32_t step_hz = 0;    // the base rate `per_step` was derived for; 0 until the first step
    std::uint16_t ease = 0;
    std::uint8_t loop = 0;        // Loop
    std::uint8_t flags = 0;
    std::uint8_t axis_mask = kAxisXYZ;  // subset of kAxisX | kAxisY | kAxisZ
    std::uint8_t channel_flags = 0;     // kChan*
};
static_assert(sizeof(TweenClock) == 48);

// One track's cold spec (48 B): held in a companion column that the kernel leaves untouched while the clock stays inside its loop.
struct TweenSpec {
    std::int64_t time_scale = kTimeScaleOne;      // the tween's time scale times its group's, 32.32
    std::int64_t own_time_scale = kTimeScaleOne;  // the tween's own time scale, 32.32
    float duration = 0;                           // seconds of one loop
    float delay = 0;                              // seconds before the first loop
    float loop_delay = 0;                         // seconds held between loops
    float end_delay = 0;                          // seconds held at the end value before Completed
    std::uint32_t serial = 0;                     // a handle names the track by it
    std::uint32_t tag = 0;
    std::uint32_t off_since = 0;                  // the world tick the track went off
    std::uint16_t group = 0;
    std::uint16_t keep = kDefaultKeepSteps;       // base steps an ended track stays before it is removed
};
static_assert(sizeof(TweenSpec) == 48);

struct TweenPosition {
    TweenClock clock{};
    schema::Vec3 from{}, to{};
};
static_assert(sizeof(TweenPosition) == 72);
struct TweenPositionSpec {
    TweenSpec spec{};
};
static_assert(sizeof(TweenPositionSpec) == 48);

struct TweenScale {
    TweenClock clock{};
    schema::Vec3 from{}, to{};
};
static_assert(sizeof(TweenScale) == 72);
struct TweenScaleSpec {
    TweenSpec spec{};
};
static_assert(sizeof(TweenScaleSpec) == 48);

// Shortest path at constant angular speed (`from` turned about `axis` by up to `angle`), or Euler degrees with kFlagEuler.
struct TweenRotation {
    TweenClock clock{};
    schema::Quat from{}, to{};
    schema::Vec3 axis{0, 1, 0};
    float angle = 0;  // radians, 0 to pi
};
static_assert(sizeof(TweenRotation) == 96);
struct TweenRotationSpec {
    TweenSpec spec{};
};
static_assert(sizeof(TweenRotationSpec) == 48);

// Extra concurrent transform tracks on one entity whose axis masks are disjoint from the primary lane track.
struct TweenChannelTrack {
    TweenClock clock{};
    schema::Quat from{};        // Position/Scale/Euler use x, y, z; Quat rotation uses x, y, z, w
    schema::Quat to{};
    schema::Vec3 axis{0, 1, 0};
    float angle = 0;
    std::uint8_t lane = 0;      // Lane::Position, Lane::Rotation or Lane::Scale
};
static_assert(sizeof(TweenChannelTrack) == 104);
struct TweenChannels {
    schema::Buffer<TweenChannelTrack, 2> tracks;
};
static_assert(sizeof(TweenChannels) == 224);
struct TweenChannelSpecs {
    schema::Buffer<TweenSpec, 2> specs;
};
static_assert(sizeof(TweenChannelSpecs) == 112);

// A reflected component field of the same entity: its type, its byte offset in the component and its schema kind.
struct TweenFieldTrack {
    TweenClock clock{};
    std::uint64_t type = 0;
    std::uint32_t offset = 0;
    std::uint8_t kind = 0;        // schema::Kind
    std::uint8_t components = 1;  // floats or doubles the field holds
    double from[4] = {};
    double to[4] = {};
};
static_assert(sizeof(TweenFieldTrack) == 128);
struct TweenFields {
    schema::Buffer<TweenFieldTrack, 2> tracks;
};
static_assert(sizeof(TweenFields) == 272);
struct TweenFieldSpecs {
    schema::Buffer<TweenSpec, 2> specs;
};
static_assert(sizeof(TweenFieldSpecs) == 112);

struct TweenEventRecord {
    std::uint32_t tick = 0;  // the step the record belongs to
    std::uint32_t serial = 0;
    std::int32_t loop = 0;  // LoopDone: the loop reached
    std::uint8_t lane = 0;  // Lane
    std::uint8_t slot = 0;  // the field or channel slot
    std::uint8_t kind = 0;  // TweenEventKind
};
// What the entity's tracks did in the last two steps; `tick` is the newest record's step.
struct TweenEvents {
    schema::Buffer<TweenEventRecord, 4> events;
    std::uint32_t tick = 0;
};

struct TweenGroupTimeScale {
    std::int64_t time_scale = kTimeScaleOne;
    std::uint16_t group = 0;
};
// One standalone delayed call (world state: hashed, snapshotted and rolled back with the settings entity).
struct TweenDelayTrack {
    TweenClock clock{};
    TweenSpec spec{};
};
static_assert(sizeof(TweenDelayTrack) == 96);
struct TweenDelays {
    schema::Buffer<TweenDelayTrack, 4> tracks;
};
// The world's tween settings, on one entity made by the first call that changes them.
struct TweenSettings {
    std::uint32_t keep_steps = kDefaultKeepSteps;
    std::int64_t world_time_scale = kTimeScaleOne;
    schema::Buffer<TweenGroupTimeScale, 8> groups;
};

}  // namespace jage::tween

JAGE_SCHEMA_TRAITS_NAMED(jage::tween::TweenClock, "TweenClock");
JAGE_SCHEMA_TRAITS_NAMED(jage::tween::TweenSpec, "TweenSpec");
JAGE_SCHEMA_TRAITS_NAMED(jage::tween::TweenPosition, "TweenPosition");
JAGE_SCHEMA_TRAITS_NAMED(jage::tween::TweenPositionSpec, "TweenPositionSpec");
JAGE_SCHEMA_TRAITS_NAMED(jage::tween::TweenScale, "TweenScale");
JAGE_SCHEMA_TRAITS_NAMED(jage::tween::TweenScaleSpec, "TweenScaleSpec");
JAGE_SCHEMA_TRAITS_NAMED(jage::tween::TweenRotation, "TweenRotation");
JAGE_SCHEMA_TRAITS_NAMED(jage::tween::TweenRotationSpec, "TweenRotationSpec");
JAGE_SCHEMA_TRAITS_NAMED(jage::tween::TweenChannelTrack, "TweenChannelTrack");
JAGE_SCHEMA_TRAITS_NAMED(jage::tween::TweenChannels, "TweenChannels");
JAGE_SCHEMA_TRAITS_NAMED(jage::tween::TweenChannelSpecs, "TweenChannelSpecs");
JAGE_SCHEMA_TRAITS_NAMED(jage::tween::TweenFieldTrack, "TweenFieldTrack");
JAGE_SCHEMA_TRAITS_NAMED(jage::tween::TweenFields, "TweenFields");
JAGE_SCHEMA_TRAITS_NAMED(jage::tween::TweenFieldSpecs, "TweenFieldSpecs");
JAGE_SCHEMA_TRAITS_NAMED(jage::tween::TweenEventRecord, "TweenEventRecord");
JAGE_SCHEMA_TRAITS_NAMED(jage::tween::TweenEvents, "TweenEvents");
JAGE_SCHEMA_TRAITS_NAMED(jage::tween::TweenGroupTimeScale, "TweenGroupTimeScale");
JAGE_SCHEMA_TRAITS_NAMED(jage::tween::TweenDelayTrack, "TweenDelayTrack");
JAGE_SCHEMA_TRAITS_NAMED(jage::tween::TweenDelays, "TweenDelays");
JAGE_SCHEMA_TRAITS_NAMED(jage::tween::TweenSettings, "TweenSettings");

JAGE_FP_STRICT_END
