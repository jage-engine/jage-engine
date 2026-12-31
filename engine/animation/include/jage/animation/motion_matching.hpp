#pragma once
#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/animation/avatar.hpp"
#include "jage/animation/clip.hpp"
#include "jage/animation/components.hpp"
#include "jage/animation/pose.hpp"
#include "jage/animation/skeleton.hpp"
#include "jage/core/fp_strict.hpp"
#include "jage/core/json.hpp"

JAGE_FP_STRICT_BEGIN

// Motion matching and critically damped spring inertialization (manual chapter 32, "Motion matching").
namespace jage::animation {

constexpr std::uint32_t kPoseFeatureDim = 15;
constexpr std::uint32_t kTrajFeatureDim = 12;
constexpr std::uint32_t kFeatureDim = kPoseFeatureDim + kTrajFeatureDim;
constexpr std::uint32_t kPoseDbBlockSize = 64;
constexpr std::uint32_t kPoseDbEncoderVersion = 6;
constexpr std::uint32_t kPoseDbMaxClips = 65535;

struct PoseDbWeights {
    float foot_pos = 1.0f;
    float foot_vel = 1.0f;
    float hips_vel = 0.75f;
    float traj_pos = 1.5f;
    float traj_facing = 1.0f;
};

struct PoseDbClipEntry {
    std::string clip;                     // 16-hex asset id in .posedb.json
    std::uint32_t tag_mask = 1;
    bool loop = true;
    float cost_bias = 0.0f;
    float exclude_start = 0.0f;
    float exclude_end = 0.0f;
    bool no_reselection = false;          // while this take plays, a search chooses no other frame of it
    float continuing_bias = -1.0f;        // the matcher's own while this take plays; below 0 the component's
};

struct PoseDbDocument {
    std::string name;
    std::string avatar;                   // 16-hex asset id of the rig's avatar
    float sample_rate = 30.0f;
    std::array<float, 3> horizons = {0.20f, 0.40f, 0.60f};
    PoseDbWeights weights{};
    float foot_contact_speed = 0.35f;
    std::vector<std::string> tags;        // the names of tag_mask's bits, the lowest first; an empty one stays a number
    std::vector<PoseDbClipEntry> clips;
};

struct PoseDbClipInfo {
    std::uint64_t asset_id = 0;
    float duration = 0.0f;
    float sample_rate = 30.0f;
    std::uint32_t tag_mask = 1;
    std::uint32_t first_frame = 0;
    std::uint32_t frame_count = 0;
    float cost_bias = 0.0f;
    float continuing_bias = -1.0f;
    bool loop = true;
    bool no_reselection = false;
};

struct PoseDbFrame {
    std::array<float, kFeatureDim> features{};
    std::uint16_t clip_index = 0;
    std::uint8_t foot_contacts = 0;       // bit 0: left planted, bit 1: right planted
    std::uint8_t selectable = 1;
    float time = 0.0f;
};

struct PoseDbBlock {
    std::array<float, kFeatureDim> min_f{};
    std::array<float, kFeatureDim> max_f{};
    std::uint32_t tag_mask_union = 0;
    float min_cost_bias = 0.0f;
    std::uint32_t first_frame = 0;
    std::uint32_t frame_count = 0;
    bool has_selectable = false;
};

struct PoseDatabase {
    std::string name;
    std::uint64_t avatar_id = 0;
    float sample_rate = 30.0f;
    std::array<float, 3> horizons = {0.20f, 0.40f, 0.60f};
    std::array<float, kFeatureDim> mean{};
    std::array<float, kFeatureDim> inv_std{};
    std::array<float, kFeatureDim> sqrt_weight{};
    std::vector<PoseDbClipInfo> clip_infos;
    std::vector<PoseDbFrame> frames;
    std::vector<PoseDbBlock> blocks;
    // Runtime payload: bound clips and source skeleton/avatar (populated on build or load).
    Skeleton skeleton;
    Avatar avatar;
    bool has_avatar = false;
    std::vector<Clip> clips;
    std::vector<std::string> tags;        // the document's names: people and the takes of a movement modifier go by them
};

struct PoseSearchParams {
    float pose_weight = 1.0f;
    float trajectory_weight = 1.0f;
    float continuing_bias = 0.15f;
    std::uint32_t tag_mask = 0xFFFFFFFFu;
    std::uint32_t playing_tags = 0;       // the current take goes on by these too
    std::uint32_t kind_tags = 0;          // tags that name a kind of row: a start, a turn, a stop
    bool kinds_only = false;              // rows of no kind are out while a row of an asked kind goes the path's way
    bool from_start = false;              // a row of an asked kind is entered at its first frame that may be entered
    float asked_turn = 0;                 // degrees the root of a row of the asked kind turns in all, within 45; with from_start the row nearest to it
    bool either_side = false;             // half a turn to the left is one to the right; a search by kinds_only takes it for one where no row goes round the asked side
    bool nearer = false;                  // any other angle will do that leaves 45 degrees less over than no turn; a search by kinds_only takes it for that where no row fits
    std::int32_t current_clip = -1;
    std::int32_t current_frame = -1;
    // The current take has nothing left to play: a loop whose path fits as well follows it, and its row's rules end.
    bool run_out = false;
    // A row of a kind needs its kind in `tags` and, where it has others beside it, one of those too; any other row needs one tag.
    [[nodiscard]] bool takes(std::uint32_t row, std::uint32_t tags) const noexcept {
        const std::uint32_t kind = row & kind_tags, others = row & ~kind_tags;
        if (kind == 0) return !kinds_only && (others & tags) != 0;
        return (kind & tags) != 0 && (others == 0 || (others & tags) != 0);
    }
};

struct PoseSearchResult {
    std::int32_t frame_index = -1;
    std::int32_t clip_index = -1;
    float time = 0.0f;
    float cost = 0.0f;
    std::uint32_t blocks_pruned = 0;
    std::uint32_t blocks_scanned = 0;
};

[[nodiscard]] core::json::Value pose_database_to_json(const PoseDbDocument& doc);
[[nodiscard]] bool pose_database_from_json(const core::json::Value& v, PoseDbDocument& out, std::string& error);

// Builds a compiled pose database from source clips, skeleton and optional avatar.
[[nodiscard]] bool build_pose_database(const PoseDbDocument& doc, const Skeleton& skeleton, const Avatar* avatar,
                                       std::span<const Clip* const> clips, PoseDatabase& out, std::vector<std::string>& warnings, std::string& error);

// Deterministic binary blob (JAGEPDB1) holding compiled features, normalization, blocks and clip ids.
[[nodiscard]] std::vector<std::uint8_t> serialize_pose_database(const PoseDatabase& db);
[[nodiscard]] bool deserialize_pose_database(std::span<const std::uint8_t> bytes, PoseDatabase& out, std::string& error);

// Builds a normalized, sqrt-weighted query vector from current pose features and desired trajectory.
void build_pose_query(const PoseDatabase& db, std::int32_t current_frame, std::span<const TrajectoryPoint> trajectory,
                      std::array<float, kFeatureDim>& out_query);

// Exact AABB-pruned search and brute-force reference search (identical results and tie-breaking).
[[nodiscard]] PoseSearchResult search_pose_database(const PoseDatabase& db, const std::array<float, kFeatureDim>& query, const PoseSearchParams& params);
[[nodiscard]] PoseSearchResult search_pose_database_brute(const PoseDatabase& db, const std::array<float, kFeatureDim>& query, const PoseSearchParams& params);

// Why a search left a row out.
enum class RowRefusal : std::uint8_t { None, Tags, Kind, NotEntered, OtherWay, TooLate, OtherTurn, PlaysOn, PathTooFar };
// A row of a search at its best frame; the cost is its pose's, its path's and its bias together, or the degrees it is off in a search that chose by the turn.
struct RankedRow {
    std::int32_t clip = -1, frame = -1;
    float cost = 0, pose = 0, path = 0, bias = 0;
    RowRefusal refused = RowRefusal::None;
    bool goes_on = false;                 // the take that played, from where it was
};
struct SearchReport {
    PoseSearchResult result;              // search_pose_database's
    bool by_turn = false;                 // the row that turns nearest to asked_turn, whatever it costs
    bool other_kind = false;              // no row of the asked kind fitted as it was asked for
    std::vector<RankedRow> rows;          // the ones that were open by cost, then the ones left out by cost
};
// Whether a frame's path sets out the way the asked one does, within 45 degrees, and stands where that stands.
[[nodiscard]] bool goes_the_way(const PoseDatabase& db, const std::array<float, kFeatureDim>& query, std::int32_t frame) noexcept;
// The same search again, by hand: every row with its cost, or why it was left out.
[[nodiscard]] SearchReport explain_pose_search(const PoseDatabase& db, const std::array<float, kFeatureDim>& query, const PoseSearchParams& params);
// Where a frame's root goes, at the database's horizons, in the space of a trajectory.
[[nodiscard]] std::array<TrajectoryPoint, 3> path_of_frame(const PoseDatabase& db, std::int32_t frame) noexcept;
// Turns that space, which looks along +z, into the character's own.
[[nodiscard]] Quat from_path_space(const Avatar* avatar);

// Frame index closest to `clip_seconds` inside clip `clip_index`, or -1 when invalid.
[[nodiscard]] std::int32_t database_frame_at(const PoseDatabase& db, std::int32_t clip_index, float clip_seconds) noexcept;

// `pose` is the first of three poses a step apart: takes it `steps` back, its change of speed held.
void step_before_start(Pose& pose, const Pose& second, const Pose& third, float steps) noexcept;

// Holden (2020) exact critically damped spring inertializer (tier C presentation state, zero float clocks).
struct Inertializer {
    struct BoneSpring {
        Vec3 xt{}, vt{};
        Vec3 xr{}, vr{};
        Vec3 xs{}, vs{};
    };
    std::vector<BoneSpring> springs;
    Pose prev_pose;
    std::vector<Vec3> prev_vt, prev_vr, prev_vs;
    bool initialized = false;
    bool active = false;

    // The feet of a rig and the bones of their balls, left and right; -1: none.
    struct Feet {
        const Skeleton* rig = nullptr;
        int foot[2] = {-1, -1}, ball[2] = {-1, -1};
    };
    // A leg as drawn at the last cut: the height of its ankle and ball in the figure's space, its knee's bend and its front in the thigh's.
    struct Stood {
        float ankle = 0, ball = 0;
        Vec3 bend{}, front{};
    };
    Stood stood[2];
    Pose held;  // the drawn pose of the old source at a cut

    // A cut to another source: the old one played on to this frame, and what both do over `seconds` of the frame's clock.
    struct Cut {
        const Pose& from;
        const Pose &from_begin, &from_end;
        const Pose &to_begin, &to_end;
        float seconds = 0, from_seconds = 0;
    };

    void reset() noexcept;
    // Where the drawn pose goes in `dt` when its source cannot be played on; what was in flight is part of it.
    void carry_on(float dt, Pose& out) noexcept;
    // Lets what is in flight decay by `dt`, adds the offset between a cut's two sources and lays the sum on `pose`.
    // While it decays none of the `feet` is lower, and no knee bent farther back, than both at the cut and in the source.
    void step(Pose& pose, float dt, float half_life, const Cut* cut = nullptr, const Feet* feet = nullptr) noexcept;
};

}  // namespace jage::animation

JAGE_FP_STRICT_END
