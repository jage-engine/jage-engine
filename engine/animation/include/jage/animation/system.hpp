#pragma once
#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "jage/animation/animator.hpp"
#include "jage/animation/avatar.hpp"
#include "jage/animation/full_body_ik.hpp"
#include "jage/animation/modifiers.hpp"
#include "jage/animation/motion_matching.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/core/sha256.hpp"
#include "jage/core/fp_strict.hpp"

namespace jage::assets { struct AssetRecord; }

JAGE_FP_STRICT_BEGIN

// The animation system on the ECS (manual chapter 32, "The system"): tier A in the Predicted group of every Simulation,
// tier C in its Presentation group; the renderer reads the poses of skeletons without bone entities through `model_bones`.
namespace jage::animation {

using VoiceClock = double (*)(ecs::World&, std::uint64_t);
void set_voice_clock(VoiceClock clock);
void set_shape_weight(BlendShapes& shapes, std::string_view name, float weight);
void shape_weights(const ecs::World& world, ecs::Entity e, std::span<const schema::StringId> channels, std::span<float> weights);
[[nodiscard]] float shape_weight(const ecs::World& world, ecs::Entity e, std::string_view name, float initial = 0);
[[nodiscard]] float corrective_weight(const ShapeDriver& driver, Quat local, Quat rest) noexcept;
// A project folder and what its import index and its manifest say: the caches hold for this one alone.
struct ProjectVersion {
    std::string folder;
    core::Sha256 stamp{};
};
// Any thread: the version reads both files.
[[nodiscard]] ProjectVersion project_version(std::string_view folder);
[[nodiscard]] bool project_bound(const ProjectVersion& version);
// The project the graphs, clips, avatars, masks and part catalogs load from; empty unbinds. Another one, or another version of it, drops what
// every animator plays: only the thread that steps the worlds binds. By its folder: as its files are now.
void bind_project_version(const ProjectVersion& version);
void bind_project(std::string_view folder);
// Off the frame, prepare graphs, clips, avatars, masks, modifiers, catalogs, pose tables and their take bindings, and the joints of `skins`.
// A late table leaves the clip graph running until a tick can start matching.
void read_ahead(std::span<const std::uint64_t> ids, std::span<const std::uint64_t> skins = {});
// Any thread: joints a caller has read; what is there stays.
void take_skin(std::uint64_t mesh, const std::vector<std::string>& joints);
// Any thread but the frame's: what a re-imported model's `mesh` changes here, as a call that takes it over between two frames; empty for one
// without takes and joints (manual 32, "A model imported again while it plays").
[[nodiscard]] std::function<void()> read_model_reload(std::string_view folder, const assets::AssetRecord& model, std::uint64_t mesh, const std::vector<std::string>& joints);
// Assets registered in memory win over the project's (tools, tests, generated content).
void register_graph(std::uint64_t id, const Graph& graph);
// Registers the graph and gives it to the figures of `world` that play the one before it, themselves or in a Layer part, each at its place
// in it (carry_state). Those of other worlds keep the version they play.
void change_graph(ecs::World& world, std::uint64_t id, const Graph& graph);
void forget_graph(std::uint64_t id);  // the project's document counts again for animators to come
void register_clip(std::uint64_t id, const Clip& clip);
void register_avatar(std::uint64_t id, const Avatar& avatar);
void register_mask(std::uint64_t id, const AvatarMask& mask);
void register_skin(std::uint64_t mesh, std::vector<std::string> joint_names);
void unregister_avatar_skins(std::uint64_t avatar, std::span<const std::uint64_t> meshes);
void register_pose_database(std::uint64_t id, const PoseDatabase& db);
// Seconds ahead at which a pose database compares a trajectory; a document's defaults until it is loaded.
[[nodiscard]] std::array<float, 3> pose_horizons(std::uint64_t database);
// How bone entities are named (clips bind by name); the default reads EntityName.
using NameOf = std::function<std::string(const ecs::World&, ecs::Entity)>;
void set_name_resolver(NameOf name_of);
[[nodiscard]] NameOf name_resolver();  // the resolver set_name_resolver installed
// Names of one world's entities, a scene document's for example: asked before the resolver, gone with the world.
void name_entities(const ecs::World& world, std::span<const ecs::Entity> entities, std::span<const std::string> names);
// The ground the foot placement probes in every world, in place of the world's own; empty gives the worlds theirs back.
void set_ground_probe(GroundProbe probe);
// A world's own ground. An empty probe leaves feet on the character's plane.
using WorldGround = GroundProbe (*)(const ecs::World& world);
void register_world_ground(WorldGround ground);
namespace detail {
// One read-only picture for the pose jobs. A probe writes its moving support into the caller's own slot.
struct FootGround {
    std::function<GroundProbe(ecs::Entity, std::uint32_t, std::uint64_t&)> probe;
    std::function<const Bone*(std::uint64_t)> pose;
};
struct FootArea { Vec3 center; float reach; ecs::Entity actor; };
using DrawnGround = FootGround (*)(const ecs::World&, std::span<const FootArea>, std::span<const std::uint64_t>);
void register_foot_ground(DrawnGround ground, WorldGround statics);
bool probe_static_ground(const ecs::World& world, Vec3 from, Vec3 to, Vec3& hit, Vec3& normal);
}  // namespace detail

// The drawn ground beside the probed one (manual 42, "Relief"): the terrain's own height at a place of the world and the metres the drawn
// ground lies over it; false where that is not known yet. Feet that stand on the terrain stand on the drawn ground, eased in once it is known.
using GroundRelief = std::function<bool(double x, double z, float& ground, float& height)>;
using GroundReliefSource = std::function<GroundRelief(ecs::World&)>;
void set_ground_relief(GroundReliefSource source);
// One probe of the world's ground (tools and tests); false without any.
[[nodiscard]] bool probe_ground(const ecs::World& world, Vec3 from, Vec3 to, Vec3& hit, Vec3& normal);
// The viewer the pose rate and the IK distance are measured from (the main camera).
void set_viewer(Vec3 position);
struct LodProjection {
    float distance = 0;
    float height = 0;  // diameter as a fraction of screen height
    bool visible = true;
    bool shadow = false;
};
[[nodiscard]] LodProjection combine_views(LodProjection a, LodProjection b) noexcept;
using LodProjector = std::function<LodProjection(Vec3 center, float radius)>;
using LodViewSource = std::function<LodProjector(ecs::World&)>;
void set_lod_view_source(LodViewSource source);
void set_preview_view(const ecs::World& world, LodProjector view);

struct Budget {
    std::uint32_t full_characters = 200;    // characters posed every frame with every modifier, nearest first
    float full_distance = 25;               // beyond it the pose runs every second frame and IK is off
    float far_distance = 60;                // beyond it every fourth frame
    std::uint32_t probes_per_frame = 512;   // foot placement probes across every character
    float crowd_pose_rate = 30;             // crowd members of one clip share this many poses per second of it
    bool lod_enabled = true;
};
void set_budget(const Budget& b);

// Tier A by dt seconds for every animator of a world (what the Predicted system runs); `replay`: a tick run again after a networked client's
// correction, for the ones it predicts alone (replication's `Simulated` on them or above).
void tick_world(ecs::World& world, double dt, bool replay = false);
// Tier C at `alpha` between the last two ticks (what the Presentation system runs), `dt` the frame's real seconds.
void present_world(ecs::World& world, float alpha, float dt);
// Animator.Update: one tick of one animator by dt seconds now, with its events and root motion.
bool step_animator(ecs::World& world, ecs::Entity animator, double dt);
// The last present's presentation-only state (the worlds of bones, attachments, constraints and what a motor lowers, crowd keys), valid until
// the next present.
struct Presented {
    const std::unordered_map<std::uint64_t, Mat4>* worlds = nullptr;
    const std::unordered_map<std::uint64_t, std::uint64_t>* shares = nullptr;
    const std::unordered_map<std::uint64_t, std::uint32_t>* skin_limits = nullptr;
};
[[nodiscard]] Presented presented(const ecs::World& world);
// Where an animator's body is drawn: its world matrix, lower by the gap a CharacterMotor at it or above it keeps to the ground.
[[nodiscard]] Mat4 drawn_world(const ecs::World& world, ecs::Entity entity);
// The share key of a crowd member: the group whose pose it shows, which it keeps wherever its phase goes. 0 for any other entity.
[[nodiscard]] std::uint64_t crowd_share_key(const ecs::World& world, ecs::Entity entity);
// The rig an Animator on `root` poses in entity mode: the entities below it with a Transform, parent first, named by `name_of`.
void collect_entity_rig(const ecs::World& world, ecs::Entity root, const NameOf& name_of, Skeleton& rig, std::vector<ecs::Entity>& bones);
// That rig's presented worlds with `clip` at `clip_seconds` (cycle offset applied, wrapped or held by its loop), as play composes them.
void present_take(const ecs::World& world, ecs::Entity root, const Skeleton& rig, std::span<const ecs::Entity> bones, const Clip& clip, float clip_seconds,
                  std::unordered_map<std::uint64_t, Mat4>& worlds);
// The bones of the posed animator driving `skinned`, relative to it, in `mesh`'s joint order; false when none does.
[[nodiscard]] bool model_bones(const ecs::World& world, ecs::Entity skinned, std::uint64_t mesh, std::span<Mat4> out);
// The definition an animator runs (loads on first use); null while it cannot, the reason in `issues`.
[[nodiscard]] std::shared_ptr<const Definition> definition_of(ecs::World& world, ecs::Entity animator, std::vector<std::string>* issues = nullptr);
// An animator's state to read or set: its AnimatorState, or a value kept beside the world until the next tick adds the component with it,
// so a script that sets parameters in a loop over new animators moves no row. Null for a dead entity.
[[nodiscard]] AnimatorState* state_of(ecs::World& world, ecs::Entity animator);
// Adds the component with the value state_of kept; null when the row does not fit. A structural change: main thread, outside a loop.
AnimatorState* place_state(ecs::World& world, ecs::Entity animator);
// The bone entity of an avatar slot (or a bone name) below an animator in entity mode; invalid when none.
[[nodiscard]] ecs::Entity bone_entity(ecs::World& world, ecs::Entity animator, std::string_view slot_or_bone);
// The bones of an animator's body by FullBodyRig::Joint, -1 for a missing one, and its front in model space; false while it cannot run.
[[nodiscard]] bool body_roles(ecs::World& world, ecs::Entity animator, std::array<int, FullBodyRig::Count>& bones, Vec3& forward);
// The degrees the root still turns in the take an animator plays, up to where a search may last choose it; `ends` is false for a loop,
// a blend of clips, an animator that plays none and one that leaves the root motion in the pose.
struct TurnAhead {
    float degrees = 0;
    bool ends = false;
    std::uint32_t tags = 0;  // of the pose database's row that plays
};
[[nodiscard]] TurnAhead turn_ahead(const ecs::World& world, ecs::Entity animator);
// Fixed animation targets for simulation, before presentation modifiers and physical overrides.
[[nodiscard]] bool fixed_model_pose(ecs::World& world, ecs::Entity animator, Pose& model);
// Capture in the grounded character frame. Only presentation consumes this snapshot.
void capture_get_up(ecs::World& world, ecs::Entity actor, Pose model);
// The two foot contacts (left, right) the pose stage plants on, as FootLock gives them in either mode; false without a FootLock.
[[nodiscard]] bool foot_contacts(ecs::World& world, ecs::Entity entity, std::array<float, 2>& out);
// The last local pose of an animator (tier C) with its physical bones where their bodies are, empty before its first frame.
[[nodiscard]] Pose last_pose(const ecs::World& world, ecs::Entity animator);

struct Stats {
    std::uint32_t animators = 0, ticked = 0, evaluated = 0, reduced = 0, probes = 0, events = 0;
    std::uint32_t crowd = 0, crowd_poses = 0, constraints = 0, properties = 0, pose_layers = 0;
    std::uint32_t interpolated = 0, hidden = 0, postponed = 0, protected_poses = 0;
    std::int64_t budget_us = 0, reserved_us = 0;
    std::uint32_t mm_active = 0, mm_searches = 0, mm_jumps = 0, mm_blocks_pruned = 0, mm_blocks_scanned = 0;
    std::int64_t tick_ns = 0, pose_ns = 0, mm_search_ns = 0;
};
[[nodiscard]] Stats stats() noexcept;
// Forgets every world's instances and the loaded assets (a player reset, tests).
void reset_system();
void forget_world(const ecs::World& world);  // a destroyed world is forgotten by itself
[[nodiscard]] std::size_t kept_worlds() noexcept;  // the worlds whose instances and poses are kept now

}  // namespace jage::animation

JAGE_FP_STRICT_END
