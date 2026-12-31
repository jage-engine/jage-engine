#include "jage/animation/components.hpp"
#include "jage/animation/loop_time.hpp"

using AnimationBudget = jage::animation::AnimationBudget;
using AnimationWatch = jage::animation::AnimationWatch;
using AnimationLodTier = jage::animation::AnimationLodTier;
using AnimationLod = jage::animation::AnimationLod;
using Animator = jage::animation::Animator;
using AnimatorCulling = jage::animation::AnimatorCulling;
using AnimatorUpdate = jage::animation::AnimatorUpdate;
using AnimatorLayerState = jage::animation::AnimatorLayerState;
using AnimatorState = jage::animation::AnimatorState;
using ShapeWeight = jage::animation::ShapeWeight;
using ShapeDriver = jage::animation::ShapeDriver;
using BlendShapes = jage::animation::BlendShapes;
using RootMotion = jage::animation::RootMotion;
using AnimationEventRecord = jage::animation::AnimationEventRecord;
using AnimationEvents = jage::animation::AnimationEvents;
using TwoBoneIk = jage::animation::TwoBoneIk;
using IkGoals = jage::animation::IkGoals;
using IkSlot = jage::animation::IkSlot;
using IkEffector = jage::animation::IkEffector;
using IkJoint = jage::animation::IkJoint;
using FullBodyIk = jage::animation::FullBodyIk;
using ChainSolver = jage::animation::ChainSolver;
using IkChain = jage::animation::IkChain;
using IkChains = jage::animation::IkChains;
using RotationLimit = jage::animation::RotationLimit;
using RotationLimits = jage::animation::RotationLimits;
using BoneSpace = jage::animation::BoneSpace;
using BoneSpaceAdjuster = jage::animation::BoneSpaceAdjuster;
using TwistBones = jage::animation::TwistBones;
using InteractionTarget = jage::animation::InteractionTarget;
using InteractionPhase = jage::animation::InteractionPhase;
using Interaction = jage::animation::Interaction;
using Interactions = jage::animation::Interactions;
using Hand = jage::animation::Hand;
using HandGrip = jage::animation::HandGrip;
using HandPose = jage::animation::HandPose;
using LookAt = jage::animation::LookAt;
using GroundLeg = jage::animation::GroundLeg;
using FootPlacement = jage::animation::FootPlacement;
using CapsuleMotion = jage::animation::CapsuleMotion;
using DistanceMatch = jage::animation::DistanceMatch;
using StrideWarp = jage::animation::StrideWarp;
using OrientationWarp = jage::animation::OrientationWarp;
using FootContactSource = jage::animation::FootContactSource;
using AnimationEventKind = jage::animation::AnimationEventKind;
using FootLock = jage::animation::FootLock;
using WarpResult = jage::animation::WarpResult;
using WarpTarget = jage::animation::WarpTarget;
using MotionWarp = jage::animation::MotionWarp;
using SpringChain = jage::animation::SpringChain;
using SpringChains = jage::animation::SpringChains;
using SpringCollider = jage::animation::SpringCollider;
using SpringColliders = jage::animation::SpringColliders;
using ConstraintKind = jage::animation::ConstraintKind;
using ConstraintUp = jage::animation::ConstraintUp;
using ConstraintSource = jage::animation::ConstraintSource;
using TransformConstraint = jage::animation::TransformConstraint;
using Appearance = jage::animation::Appearance;
using PhysicalAnimation = jage::animation::PhysicalAnimation;
using RagdollDrive = jage::animation::RagdollDrive;
using RagdollBone = jage::animation::RagdollBone;
using Attachment = jage::animation::Attachment;
using CrowdMember = jage::animation::CrowdMember;
using TrajectoryPoint = jage::animation::TrajectoryPoint;
using MotionMatcher = jage::animation::MotionMatcher;
using MotionMatchState = jage::animation::MotionMatchState;

JAGE_ENUM(AnimatorCulling, {"AlwaysAnimate", 0}, {"CullUpdateTransforms", 1}, {"CullCompletely", 2});
JAGE_ENUM(AnimatorUpdate, {"Normal", 0}, {"Fixed", 1}, {"UnscaledTime", 2});
using RootMotionMode = jage::animation::RootMotionMode;
JAGE_ENUM(RootMotionMode, {"Apply", 0}, {"Expose", 1});
JAGE_ENUM(IkSlot, {"LeftHand", 0}, {"RightHand", 1}, {"LeftFoot", 2}, {"RightFoot", 3}, {"Hips", 4}, {"Head", 5}, {"LeftElbow", 6}, {"RightElbow", 7}, {"LeftKnee", 8}, {"RightKnee", 9});
JAGE_ENUM(ChainSolver, {"Fabrik", 0}, {"Ccd", 1}, {"Aim", 2});
JAGE_ENUM(InteractionPhase, {"Reach", 0}, {"Hold", 1}, {"Release", 2});
JAGE_ENUM(Hand, {"Left", 0}, {"Right", 1});
JAGE_ENUM(FootContactSource, {"Curves", 0}, {"Markers", 1});
JAGE_ENUM(AnimationEventKind, {"Moment", 0}, {"Start", 1}, {"End", 2});
JAGE_ENUM(WarpResult, {"None", 0}, {"Warping", 1}, {"Landed", 2}, {"Interrupted", 3}, {"RefusedScale", 4}, {"RefusedOffset", 5}, {"RefusedTurn", 6});
JAGE_ENUM(ConstraintKind, {"Position", 0}, {"Rotation", 1}, {"Aim", 2}, {"Parent", 3}, {"Scale", 4}, {"LookAt", 5});
JAGE_ENUM(ConstraintUp, {"Vector", 0}, {"Object", 1}, {"ObjectRotation", 2}, {"None", 3});

JAGE_SCHEMA_IMPL(AnimationWatch, 1, true) {
    b.doc("Keeps the last seconds of this figure while the game plays in the editor, to step back through them. A built game does nothing with it.");
    JAGE_FIELD(enabled);
    JAGE_FIELD(seconds).range(1, 300).doc("how much is kept");
}

JAGE_SCHEMA_IMPL(AnimationBudget, 1, true) {
    JAGE_FIELD(frame_us).range(0, 1000000).doc("pose budget per frame in microseconds, zero for unlimited");
    JAGE_FIELD(local_player).doc("always at full quality, even outside the camera");
    JAGE_FIELD(camera_target).doc("always at full quality, even outside the camera");
    JAGE_FIELD(full_distance).range(0, 100000).doc("close tier within this distance in metres");
    JAGE_FIELD(far_distance).range(0, 100000).doc("distant tier beyond this distance in metres when screen height is unavailable or disabled");
    JAGE_FIELD(full_height).range(0, 1).doc("promote to close at this fraction of screen height, zero disables");
    JAGE_FIELD(far_height).range(0, 1).doc("use distant below this fraction of screen height, zero disables");
}
JAGE_STRUCT_IMPL(AnimationLodTier, 1) {
    JAGE_FIELD(period).range(1, 60).doc("frames per pose evaluation");
    JAGE_FIELD(layers).range(0, 64).doc("first layers to pose, zero for all");
    JAGE_FIELD(influences).range(0, 8).doc("maximum joint weights per vertex, zero keeps mesh quality");
    JAGE_FIELD(modifiers).doc("run pose modifiers on evaluated frames");
}
JAGE_SCHEMA_IMPL(AnimationLod, 1, true) {
    b.client_chunk();
    JAGE_FIELD(center).doc("local centre of the character bounds");
    JAGE_FIELD(radius).range(0.001, 10000).doc("local bounds radius in metres");
    JAGE_FIELD(priority).range(0, 100).doc("higher gives a larger share of pose updates under load");
    JAGE_FIELD(cost_us).range(0, 1000000).doc("reserve microseconds per evaluation, zero estimates from the rig and tier");
    JAGE_FIELD(close); JAGE_FIELD(medium); JAGE_FIELD(distant);
}

JAGE_SCHEMA_IMPL(Animator, 1, true) {
    b.client_chunk();
    JAGE_FIELD(graph).doc("the animator graph (.animgraph.json): parameters, layers, state machines and blend trees");
    JAGE_FIELD(avatar).doc("the rig's avatar document (.avatar.json): the skeleton profile mapping for retargeting");
    JAGE_FIELD(enabled).replicated().doc("off: the state machines stand still and the bones keep what code sets");
    JAGE_FIELD(apply_root_motion).doc("the states' root motion moves the entity (per-state opt-in in the graph)");
    JAGE_FIELD(culling_mode).doc("AlwaysAnimate uses the distant tier offscreen. Both cull modes skip unseen poses. Tier A always runs.");
    JAGE_FIELD(update_mode).doc("Normal: scaled time, Fixed: the fixed step, UnscaledTime: real time");
    JAGE_FIELD(speed).range(-100, 100).doc("playback speed of every layer");
    JAGE_FIELD(keep_state_on_disable).doc("disabling keeps the state machines where they are instead of resetting them");
    JAGE_FIELD(fire_events).doc("the clips' events land in AnimationEvents");
    JAGE_FIELD(root_motion_mode).doc("Apply: the root motion moves the entity; Expose: RootMotion alone, a controller moves it (OnAnimatorMove)");
}
JAGE_STRUCT_IMPL(AnimatorLayerState, 2) {
    JAGE_FIELD(state).doc("current state index in the layer");
    JAGE_FIELD(next).doc("the transition's destination, -1 outside a transition");
    JAGE_FIELD(transition).doc("the transition taken");
    JAGE_FIELD(frozen); JAGE_FIELD(frozen_next); JAGE_FIELD(entries).doc("a state entered, also the same one again, counts one on"); JAGE_FIELD(noted).doc("the entries the parts of the states have seen"); JAGE_FIELD(loops).doc("completed loops of the current state");
    JAGE_FIELD(time).doc("normalised time of the current state");
    JAGE_FIELD(next_time); JAGE_FIELD(progress).range(0, 1); JAGE_FIELD(duration);
    JAGE_FIELD(frozen_time); JAGE_FIELD(frozen_next_time); JAGE_FIELD(frozen_blend); JAGE_FIELD(frozen_weight);
    JAGE_FIELD(previous_time); JAGE_FIELD(previous_next_time); JAGE_FIELD(previous_progress);
    JAGE_FIELD(weight).range(-1, 1).doc("the layer's weight; negative while the layer is off, which keeps its weight");
}
JAGE_MIGRATION(AnimatorLayerState, 1)(jage::core::json::Value& v) {
    using jage::core::json::Value;
    for (const char* k : {"time", "next_time", "frozen_time", "frozen_next_time", "previous_time", "previous_next_time"}) {
        const Value* old = v.find(k);
        if (old == nullptr || !old->is_number()) continue;
        const jage::core::LoopTime t = jage::animation::loop_time(old->as_double());
        Value o{jage::core::json::Object{}};
        o.set("loops", Value(t.loops));
        o.set("fraction", Value(t.fraction));
        v.set(k, o);
    }
}
JAGE_SCHEMA_IMPL(AnimatorState, 3, true) {
    JAGE_FIELD(graph).read_only().doc("the graph the values belong to");
    JAGE_FIELD(parameters).predicted().doc("parameter values in the graph's order (bools and triggers 0 or 1)");
    JAGE_FIELD(layers).predicted().doc("each layer's place in its state machine");
    JAGE_FIELD(tick).predicted().read_only().doc("animator step that stamps the clip events");
}
// version 2 holds the exact layer times; the layers migrate by their own version
JAGE_MIGRATION(AnimatorState, 1)(jage::core::json::Value&) {}
JAGE_MIGRATION(AnimatorState, 2)(jage::core::json::Value&) {}
JAGE_STRUCT_IMPL(ShapeWeight, 1) {
    JAGE_FIELD(name).doc("imported shape channel");
    JAGE_FIELD(weight).range(0, 1).doc("zero is the base, one is the full shape");
}
JAGE_STRUCT_IMPL(ShapeDriver, 1) {
    JAGE_FIELD(name).doc("corrective shape channel");
    JAGE_FIELD(bone).doc("bone whose local turn from rest drives this channel");
    JAGE_FIELD(start).range(0, 180).doc("angle at zero weight in degrees");
    JAGE_FIELD(end).range(0, 180).doc("angle at full weight in degrees");
}
JAGE_SCHEMA_IMPL(BlendShapes, 1, true) {
    b.client_chunk();
    JAGE_FIELD(weights).predicted().doc("named overrides, including the inspector sliders");
    JAGE_FIELD(animated).predicted().read_only().doc("graph curves and shape parameters from the current tick");
    JAGE_FIELD(drivers).doc("pose space correctives in evaluation order");
    JAGE_FIELD(lip_track).doc("viseme clip baked by jage anim lipsync bake");
    JAGE_FIELD(voice).doc("AudioSource whose clock plays the visemes, empty for this entity");
}
JAGE_SCHEMA_IMPL(RootMotion, 1, true) {
    JAGE_FIELD(delta_position).doc("the last tick's root motion in the entity's frame");
    JAGE_FIELD(delta_rotation);
}
JAGE_STRUCT_IMPL(AnimationEventRecord, 1) {
    JAGE_FIELD(name); JAGE_FIELD(float_value); JAGE_FIELD(int_value); JAGE_FIELD(string_value); JAGE_FIELD(layer); JAGE_FIELD(state); JAGE_FIELD(time); JAGE_FIELD(weight);
    JAGE_FIELD(kind).doc("a moment, or that a part of a movement modifier or a state began or ended");
}
JAGE_SCHEMA_IMPL(AnimationEvents, 1, true) {
    JAGE_FIELD(events).doc("the events of the last tick: the clips' in timeline order, then those of the movement modifiers and the states' parts; empty while the animator is off");
    JAGE_FIELD(tick).read_only();
}
JAGE_STRUCT_IMPL(TwoBoneIk, 1) {
    JAGE_FIELD(tip).doc("the end bone (a hand or a foot); its parent and grandparent bend");
    JAGE_FIELD(target).doc("an entity to reach; none: position and rotation in the character's frame");
    JAGE_FIELD(position); JAGE_FIELD(rotation);
    JAGE_FIELD(match_rotation).doc("the tip takes the goal's rotation");
    JAGE_FIELD(pole).doc("the bend direction in the character's frame");
    JAGE_FIELD(weight).range(0, 1);
}
JAGE_SCHEMA_IMPL(IkGoals, 1, true) { b.client_chunk(); JAGE_FIELD(goals).doc("two-bone IK goals applied after the layers"); }
JAGE_STRUCT_IMPL(IkEffector, 1) {
    JAGE_FIELD(slot).doc("a hand, a foot, the hips or the head reaches the goal, an elbow or a knee bends towards it; one goal per slot");
    JAGE_FIELD(active).doc("fade the effector in or out");
    JAGE_FIELD(target).doc("entity or animator to follow, empty for a world target");
    JAGE_FIELD(socket).doc("bone on the target animator, empty for its origin");
    JAGE_FIELD(position).doc("metres in the target frame or world");
    JAGE_FIELD(rotation).doc("orientation in the target frame or world");
    JAGE_FIELD(position_weight).range(0, 1);
    JAGE_FIELD(rotation_weight).range(0, 1);
    JAGE_FIELD(blend_in).range(0, 10).doc("seconds from released to engaged");
    JAGE_FIELD(blend_out).range(0, 10).doc("seconds from engaged to released");
}
JAGE_STRUCT_IMPL(IkJoint, 1) {
    JAGE_FIELD(slot).doc("humanoid slot such as LeftShoulder or Spine");
    JAGE_FIELD(max_angle).range(0, 180).doc("total local rotation from rest in degrees including twist, applied with the strongest goal weight");
    JAGE_FIELD(stiffness).range(0, 1).doc("resistance to correction, one holds the animated joint");
}
JAGE_SCHEMA_IMPL(FullBodyIk, 1, true) {
    b.client_chunk();
    JAGE_FIELD(enabled).doc("solve the humanoid pose after ground contact and before spring bones");
    JAGE_FIELD(max_shift).range(0, 2).doc("maximum hip travel from the sampled pose in model metres, including the Hips goal");
    JAGE_FIELD(iterations).range(1, 16).doc("maximum reach passes");
    JAGE_FIELD(effectors).doc("world, entity or socket targets for hands, feet, hips and head");
    JAGE_FIELD(joints).doc("local angle limits and stiffness by humanoid slot");
}
JAGE_STRUCT_IMPL(IkChain, 1) {
    JAGE_FIELD(solver).doc("Fabrik: an even curve through the chain; Ccd: bends from the tip, holds hinges best; Aim: turns the chain until the tip's aim axis points at the target");
    JAGE_FIELD(root).doc("first bone of the chain");
    JAGE_FIELD(tip).doc("last bone, the one that reaches or points; it lies below the root");
    JAGE_FIELD(target).doc("entity or animator to follow, empty for a world target");
    JAGE_FIELD(socket).doc("bone on the target animator, empty for its origin");
    JAGE_FIELD(position).doc("metres in the target frame or world");
    JAGE_FIELD(rotation).shown_when("solver=Fabrik|Ccd").doc("the tip's orientation in the target frame or world, by rotation_weight");
    JAGE_FIELD(weight).range(0, 1);
    JAGE_FIELD(rotation_weight).range(0, 1).shown_when("solver=Fabrik|Ccd");
    JAGE_FIELD(pole).doc("direction in the character's frame: the side a straight chain bends to; for Aim where up_axis turns, zero leaves the roll");
    JAGE_FIELD(aim_axis).shown_when("solver=Aim").doc("the tip's own axis that points at the target");
    JAGE_FIELD(up_axis).shown_when("solver=Aim").doc("the tip's own axis that leans to the pole");
    JAGE_FIELD(iterations).range(1, 64).doc("maximum passes; a solve ends when the target is met or a pass brings nothing");
}
JAGE_SCHEMA_IMPL(IkChains, 1, true) {
    b.client_chunk();
    JAGE_FIELD(enabled).doc("solve the chains after foot placement and before full-body IK");
    JAGE_FIELD(chains).doc("tails, necks, tentacles, more arms and aimed weapons, solved in this order");
}
JAGE_STRUCT_IMPL(RotationLimit, 1) {
    JAGE_FIELD(bone);
    JAGE_FIELD(axis).doc("the bone's own axis the cone opens about and the twist turns about, for a hinge its axle");
    JAGE_FIELD(swing).range(0, 180).doc("degrees the axis may lean from rest, zero for a hinge");
    JAGE_FIELD(twist_min).range(-180, 0).doc("degrees about the axis from rest");
    JAGE_FIELD(twist_max).range(0, 180).doc("degrees about the axis from rest");
}
JAGE_SCHEMA_IMPL(RotationLimits, 1, true) {
    b.client_chunk();
    JAGE_FIELD(enabled).doc("hold the limits in IkGoals, IkChains and FootPlacement");
    JAGE_FIELD(joints).doc("one limit per bone");
}
JAGE_STRUCT_IMPL(BoneSpace, 1) {
    JAGE_FIELD(bone);
    JAGE_FIELD(offset).doc("metres in the parent bone's frame, added to the animated place");
    JAGE_FIELD(rotation).doc("turn in the bone's own frame after the animated one");
    JAGE_FIELD(scale).doc("thickness and length; the children move out with it and keep their own size");
    JAGE_FIELD(scale_children).doc("hand the scale on to every bone below");
}
JAGE_SCHEMA_IMPL(BoneSpaceAdjuster, 1, true) {
    b.client_chunk();
    JAGE_FIELD(enabled).doc("adjust the bones before every other pose modifier, so IK reaches with the new lengths");
    JAGE_FIELD(weight).range(0, 1);
    JAGE_FIELD(bones).doc("body proportions per bone: longer arms, thicker legs, a creature's variants on one rig");
}
JAGE_SCHEMA_IMPL(TwistBones, 1, true) {
    b.client_chunk();
    JAGE_FIELD(enabled).doc("after the last solver the avatar's twist bones take their share of the roll it gave the hand, the foot or the limb, as they do in retargeting; off keeps them where the clip has them. A character without this component has it on");
}
JAGE_SCHEMA_IMPL(InteractionTarget, 1, true) {
    JAGE_FIELD(slot).replicated().doc("what reaches for it unless the start names another");
    JAGE_FIELD(position).replicated().doc("the grip, metres in this entity's frame");
    JAGE_FIELD(rotation).replicated().doc("the hand's or foot's orientation in this entity's frame");
    JAGE_FIELD(position_weight).replicated().range(0, 1);
    JAGE_FIELD(rotation_weight).replicated().range(0, 1);
    JAGE_FIELD(reach).replicated().range(0, 60).doc("seconds from the start to the touch");
    JAGE_FIELD(hold).replicated().range(0, 3600).doc("seconds held after the touch, zero until it is stopped");
    JAGE_FIELD(release).replicated().range(0, 60).doc("seconds back to the animation");
    JAGE_FIELD(on_touch).replicated().doc("event the character fires at the touch");
    JAGE_FIELD(on_release).replicated().doc("event the character fires when it lets go");
    JAGE_FIELD(bend_position).replicated().doc("what the elbow or knee of the hand or foot bends towards, metres in this entity's frame");
    JAGE_FIELD(bend_weight).replicated().range(0, 1).doc("zero keeps the animation's bend");
}
JAGE_STRUCT_IMPL(Interaction, 1) {
    JAGE_FIELD(target).doc("the entity with the InteractionTarget");
    JAGE_FIELD(slot).doc("what takes it: a hand, a foot, the hips, the head, an elbow or a knee");
    JAGE_FIELD(paused).doc("the time stands still, the weight stays");
    JAGE_FIELD(stopped).doc("let go; the entry is removed when the release ends");
    JAGE_FIELD(phase).read_only();
    JAGE_FIELD(time).read_only().doc("seconds in the phase");
    JAGE_FIELD(weight).read_only().doc("share of the target this tick");
    JAGE_FIELD(previous_weight).read_only().doc("the tick before, for the frames between");
    JAGE_FIELD(from).read_only().doc("the weight the release began at");
    JAGE_FIELD(release).read_only().doc("seconds the release takes, the target's own, kept when it goes");
}
JAGE_SCHEMA_IMPL(Interactions, 1, true) { JAGE_FIELD(active).predicted().doc("what the character reaches for, holds and lets go, layered over the FullBodyIk goals in this order"); }
JAGE_STRUCT_IMPL(HandGrip, 1) {
    JAGE_FIELD(hand).doc("the bones below this hand's bone take the clip; one grip per hand");
    JAGE_FIELD(clip).doc("a hand clip, such as one anim.hands.import writes");
    JAGE_FIELD(time).range(0, 600).doc("seconds into the clip the grip holds");
    JAGE_FIELD(weight).range(0, 1);
    JAGE_FIELD(follow_ik).doc("scale the weight by the FullBodyIk effector's fade on that hand");
}
JAGE_SCHEMA_IMPL(HandPose, 1, true) {
    b.client_chunk();
    JAGE_FIELD(enabled).doc("pose the fingers after full-body IK and before spring bones");
    JAGE_FIELD(hands).doc("one held finger pose per hand");
}
JAGE_SCHEMA_IMPL(LookAt, 1, true) {
    b.client_chunk();
    JAGE_FIELD(target).doc("an entity to look at; none: position in world space");
    JAGE_FIELD(position); JAGE_FIELD(weight).range(0, 1); JAGE_FIELD(body_weight).range(0, 1); JAGE_FIELD(head_weight).range(0, 1); JAGE_FIELD(eyes_weight).range(0, 1);
    JAGE_FIELD(clamp_degrees).range(0, 180).doc("the largest turn from the animated pose");
}
JAGE_STRUCT_IMPL(GroundLeg, 1) {
    JAGE_FIELD(foot).doc("the bone that stands on the ground");
    JAGE_FIELD(root).doc("the leg's first bone when more than two bend, empty for the foot's parent and grandparent");
}
JAGE_SCHEMA_IMPL(FootPlacement, 1, true) {
    b.client_chunk();
    JAGE_FIELD(enabled); JAGE_FIELD(probe_height).range(0, 10); JAGE_FIELD(probe_depth).range(0, 10); JAGE_FIELD(max_step).range(0, 10);
    JAGE_FIELD(foot_height).range(0, 1).doc("metres the ankles stand above the character's base in the avatar's rest pose");
    JAGE_FIELD(layers).doc("the physics layers the probes hit");
    JAGE_FIELD(body).doc("the bone the legs hang from, empty for the avatar's hips");
    JAGE_FIELD(body_tilt).range(0, 1).doc("share of the slope under the feet the body leans with");
    JAGE_FIELD(max_tilt).range(0, 90).doc("largest lean in degrees");
    JAGE_FIELD(settle).range(0, 10).doc("seconds the body's drop and lean take to follow the ground, zero for at once");
    JAGE_FIELD(legs).doc("the feet of a creature, four or more, empty for the avatar's two");
}
JAGE_SCHEMA_IMPL(CapsuleMotion, 2, true) {
    JAGE_FIELD(velocity).predicted().doc("world velocity in metres per second at the start of animation.tick, including replay");
    JAGE_FIELD(animation_velocity).doc("what the playing clips travel per second in the character's frame; zero: read from their motion tables");
    JAGE_FIELD(turn).predicted().doc("degrees the drawn body stands turned from the entity's facing after this tick; ThirdPerson writes it from its body_turn");
    JAGE_FIELD(previous_turn).predicted().doc("the turn after the tick before, frames go from it to turn");
}
JAGE_MIGRATION(CapsuleMotion, 1)(jage::core::json::Value&) {}
JAGE_SCHEMA_IMPL(DistanceMatch, 1, true) {
    JAGE_FIELD(enabled).predicted().doc("play base graph states with a distance marker by capsule travel");
    JAGE_FIELD(braking).predicted().doc("positive horizontal stopping deceleration in metres per second squared");
    JAGE_FIELD(start_distance).predicted().doc("horizontal path length covered since the start marker in metres");
    JAGE_FIELD(turn_acceleration).predicted().doc("horizontal acceleration through the pivot in metres per second squared");
    JAGE_FIELD(ground_height).predicted().doc("height of the capsule origin above touchdown in metres");
    JAGE_FIELD(gravity).predicted().doc("positive downward acceleration in metres per second squared");
    JAGE_FIELD(use_distance).predicted().doc("use the supplied signed distance instead of predicting it");
    JAGE_FIELD(distance).predicted().doc("metres relative to the marker, negative before it");
    JAGE_FIELD(state).predicted().read_only().doc("matched base state index, or -1 during ordinary playback");
    JAGE_FIELD(point).predicted().read_only().doc("predicted marker position in the world's coordinates, as WorldPosition.ecef");
    JAGE_FIELD(seconds).read_only().doc("seconds until the marker");
    JAGE_FIELD(metres).predicted().read_only().doc("signed distance used to sample the clip");
    JAGE_FIELD(leaving).predicted().read_only().doc("the capsule has crossed the pivot");
    JAGE_FIELD(previous_position).predicted().read_only().doc("last position in the world's coordinates for outgoing pivot travel");
    JAGE_FIELD(sample_time).predicted().read_only().doc("matched clip time in seconds, 0 while nothing is matched");
    JAGE_FIELD(clip_velocity).read_only().doc("travel per second over the matched tick in the clip frame, zero on entry");
    JAGE_FIELD(planar_velocity).predicted().read_only().doc("the motor's own planar velocity at the last tick, whose change is the turn's acceleration");
}
JAGE_SCHEMA_IMPL(StrideWarp, 1, true) {
    JAGE_FIELD(enabled);
    JAGE_FIELD(min_ratio).range(0.1, 1).doc("the shortest stride against the clip's");
    JAGE_FIELD(max_ratio).range(1, 3).doc("the longest stride against the clip's");
    JAGE_FIELD(max_pelvis_drop).range(0, 1).doc("metres the hips sink at most as the stride lengthens");
    JAGE_FIELD(rate).range(0, 100).doc("the ratio's change per second towards the capsule's speed; 0: at once");
    JAGE_FIELD(weight).range(0, 1);
}
JAGE_SCHEMA_IMPL(OrientationWarp, 1, true) {
    JAGE_FIELD(enabled);
    JAGE_FIELD(max_degrees).range(0, 180).doc("the largest turn of the lower body from the clip's direction");
    JAGE_FIELD(spine_counter).range(0, 1).doc("the share of the turn the spine takes back; 1 keeps the chest on the facing");
    JAGE_FIELD(rate).range(0, 3600).doc("degrees per second the turn follows a new direction; 0: at once");
    JAGE_FIELD(weight).range(0, 1);
}
JAGE_SCHEMA_IMPL(FootLock, 1, true) {
    b.client_chunk();
    JAGE_FIELD(enabled);
    JAGE_FIELD(source).doc("Curves: left_contact and right_contact (a clip's property curves or code); Markers: the clips' plant.L, lift.L, plant.R, lift.R");
    JAGE_FIELD(left_contact).range(0, 1).doc("above 0.5 the left foot is planted");
    JAGE_FIELD(right_contact).range(0, 1).doc("above 0.5 the right foot is planted");
    JAGE_FIELD(blend_in).range(0, 2).doc("seconds the lock takes to hold fully after the plant");
    JAGE_FIELD(blend_out).range(0, 2).doc("seconds the foot takes back to the animation after the lift");
    JAGE_FIELD(max_distance).range(0, 10).doc("metres the animated foot may leave the lock before it breaks");
    JAGE_FIELD(max_turn).range(0, 180).doc("degrees the animated foot may turn about the vertical from the lock before it breaks");
    JAGE_FIELD(step_distance).range(0, 10).doc("metres a character that stands may leave a planted foot behind before the foot steps after it, one foot at a time; 0: never");
    JAGE_FIELD(step_turn).range(0, 180).doc("degrees a character that stands may turn over a planted foot before the foot steps after it; 0: never");
    JAGE_FIELD(step_seconds).range(0.05, 2).doc("seconds such a step takes");
    JAGE_FIELD(step_height).range(0, 1).doc("metres such a step lifts the foot");
    JAGE_FIELD(release_height).range(0, 1).doc("metres the toes of a released foot rise at least on their way back to a clip place farther off than step_distance; 0: as low as the clip has them");
}
JAGE_STRUCT_IMPL(WarpTarget, 1) {
    JAGE_FIELD(name).doc("the target a clip's warp window names");
    JAGE_FIELD(position).doc("where the root lands at the window's end: in the world's coordinates, as WorldPosition.ecef, or under a parent in the parent's space");
    JAGE_FIELD(rotation).doc("the facing there, as WorldPosition.rotation or in the parent's space; its turn about the vertical counts");
    JAGE_FIELD(active).doc("off: windows naming the target play their root motion unwarped");
    JAGE_FIELD(result).read_only().doc("what the window did: Warping, Landed, Interrupted (its clip stopped before the end), RefusedScale, RefusedOffset, RefusedTurn (outside the window's limits, played unwarped)");
    JAGE_FIELD(axis).read_only().doc("a refused scale or offset: 0 x, 1 y, 2 z of the character's frame");
    JAGE_FIELD(clip).read_only().doc("the clip of the animator's definition whose window took the target");
    JAGE_FIELD(window).read_only().doc("that window's index in the clip");
    JAGE_FIELD(asked).read_only().doc("a refusal: the scale, metres or degrees the target needed");
    JAGE_FIELD(start).read_only().doc("the clip time warping began");
    JAGE_FIELD(reached).read_only().doc("the clip time the warp has reached; a window continues from it");
    JAGE_FIELD(scale).read_only().doc("the clip's travel per axis times this lands the root");
    JAGE_FIELD(offset).read_only().doc("metres added along axes the clip travels less than 0.1 m along");
    JAGE_FIELD(turn).read_only().doc("radians added to the clip's own turn over the window");
}
JAGE_SCHEMA_IMPL(MotionWarp, 1, true) {
    JAGE_FIELD(enabled).doc("off: every warp window plays its root motion unwarped");
    JAGE_FIELD(mover).doc("the entity the root motion moves (Expose: the capsule the controller moves); none: the animator's own entity");
    JAGE_FIELD(targets).predicted().doc("the targets the clips' warp windows name, with what each window did");
}
JAGE_STRUCT_IMPL(SpringChain, 1) {
    JAGE_FIELD(root).doc("the first bone; every descendant follows");
    JAGE_FIELD(stiffness).range(0, 1); JAGE_FIELD(damping).range(0, 1); JAGE_FIELD(gravity).range(-100, 100); JAGE_FIELD(drag).range(0, 1); JAGE_FIELD(radius).range(0, 1);
    JAGE_FIELD(max_angle).range(0, 180).doc("degrees from the animated pose");
}
JAGE_SCHEMA_IMPL(SpringChains, 1, true) { b.client_chunk(); JAGE_FIELD(chains).doc("spring-bone chains (garments, hair, tails) after the IK stage"); }
JAGE_STRUCT_IMPL(SpringCollider, 1) { JAGE_FIELD(bone); JAGE_FIELD(offset); JAGE_FIELD(offset_end); JAGE_FIELD(radius).range(0, 10); }
JAGE_SCHEMA_IMPL(SpringColliders, 1, true) { b.client_chunk(); JAGE_FIELD(colliders).doc("capsules on bones the spring chains stay out of"); }
JAGE_STRUCT_IMPL(ConstraintSource, 1) {
    JAGE_FIELD(entity).doc("the entity the constraint follows");
    JAGE_FIELD(weight).range(0, 1).doc("its share against the other sources");
    JAGE_FIELD(position_offset).doc("Parent: the entity's position in this source's frame");
    JAGE_FIELD(rotation_offset).doc("Parent: the entity's rotation in this source's frame");
}
JAGE_SCHEMA_IMPL(TransformConstraint, 2, true) {
    b.client_chunk();
    JAGE_FIELD(kind).doc("Position, Rotation, Aim, Parent, Scale or LookAt");
    JAGE_FIELD(sources).doc("up to four entities the constraint blends by their weights; offsets of a source serve Parent");
    JAGE_FIELD(weight).range(0, 1).doc("the constraint's share against the entity's own placement");
    JAGE_FIELD(active).doc("off: the entity keeps its own placement");
    JAGE_FIELD(position_offset).doc("Position: added to the blended sources' position");
    JAGE_FIELD(rotation_offset).doc("Rotation, Aim, LookAt: applied after the blended or aimed rotation");
    JAGE_FIELD(aim_axis).shown_when("kind=Aim").doc("Aim: the entity's axis that points at the sources");
    JAGE_FIELD(up_axis).shown_when("kind=Aim").doc("Aim: the entity's axis turned towards the up direction");
    JAGE_FIELD(up).shown_when("kind=Aim|LookAt").doc("Vector: world_up; Object: towards up_object; ObjectRotation: world_up turned by up_object; None: no roll correction");
    JAGE_FIELD(world_up).shown_when("kind=Aim|LookAt");
    JAGE_FIELD(up_object).shown_when("kind=Aim|LookAt");
    JAGE_FIELD(roll).range(-180, 180).shown_when("kind=Aim|LookAt").doc("degrees about the aim axis");
    JAGE_FIELD(axes).doc("translation and scale axes the constraint sets: bit 0 x, 1 y, 2 z (world space)");
    JAGE_FIELD(rotation_axes).doc("rotation axes the constraint sets: bit 0 x, 1 y, 2 z of the z-x-y Euler angles in world space");
}
// version 1 held one source; its offsets were a parent constraint's offsets in that source's frame
JAGE_MIGRATION(TransformConstraint, 1)(jage::core::json::Value& v) {
    using jage::core::json::Value;
    const Value* old = v.find("source");
    if (old == nullptr && v.find("sources") != nullptr) return;  // written without a version stamp in the new form
    Value src{jage::core::json::Object{}};
    const bool has = old != nullptr && !old->is_null() && !(old->is_number() && old->as_double() == 0) && !(old->type() == jage::core::json::Type::String && old->as_string().empty());
    if (has) src.set("entity", *old);
    src.set("weight", Value(1.0));
    const Value* kind = v.find("kind");
    const bool parent = kind != nullptr && ((kind->type() == jage::core::json::Type::String && kind->as_string() == "Parent") || (kind->is_number() && kind->as_double() == 3));
    if (parent) {
        for (const char* k : {"position_offset", "rotation_offset"}) if (const Value* o = v.find(k)) src.set(k, *o);
        v.erase("position_offset");
        v.erase("rotation_offset");
    }
    jage::core::json::Array a;
    if (has) a.emplace_back(std::move(src));
    v.erase("source");
    v.set("sources", Value(std::move(a)));
}
JAGE_SCHEMA_IMPL(Appearance, 1, true) {
    b.client_chunk();
    JAGE_FIELD(catalog).doc("the part catalog (.parts.json)");
    JAGE_FIELD(parts).replicated().doc("part ids applied in order; what a later part hides, the catalog's masks decide");
    JAGE_FIELD(revision).replicated();
    JAGE_FIELD(applied).read_only().doc("revision + 1 once the part entities follow it");
}
JAGE_SCHEMA_IMPL(PhysicalAnimation, 1, true) {
    b.doc("Controls the jointed bodies of an Animator. Get-up states play on layer zero.");
    JAGE_FIELD(face_up).doc("state to enter from the back");
    JAGE_FIELD(face_down).doc("state to enter from the stomach");
    JAGE_FIELD(pelvis).doc("bone mapped to Hips, defaults to Hips");
    JAGE_FIELD(pelvis_up).doc("character up in the pelvis body's local axes");
    JAGE_FIELD(pelvis_forward).doc("front of the character in the pelvis body's local axes");
    JAGE_FIELD(blend_seconds).range(0.1, 2).doc("seconds for the resting pose to converge to the clip");
    JAGE_FIELD(rest_linear).range(0, 10).doc("maximum linear speed at rest in m/s");
    JAGE_FIELD(rest_angular).range(0, 10).doc("maximum angular speed at rest in rad/s");
    JAGE_FIELD(rest_seconds).range(0.01, 30).doc("continuous time at rest before a rise");
    JAGE_FIELD(ground_distance).range(0.1, 100).doc("downward get-up probe length in metres");
    JAGE_FIELD(limp).predicted().doc("release all bodies with their momentum");
    JAGE_FIELD(get_up).doc("request a rise once the limp assembly rests on ground");
    JAGE_FIELD(rising).predicted().read_only();
    JAGE_FIELD(supine).replicated().read_only().doc("pelvis faced up at the last rise");
    JAGE_FIELD(rise_serial).replicated().read_only();
    JAGE_FIELD(applied_serial).read_only();
    JAGE_FIELD(resume_matcher).read_only();
    JAGE_FIELD(rest_ticks).read_only();
    JAGE_FIELD(rise_ticks).read_only();
    JAGE_FIELD(step_angle).range(0, 45).doc("degrees: a hit that tips a standing character no further is caught with a step (FootLock's), a harder one with the step this angle allows; zero for none");
    JAGE_FIELD(brace).range(0, 1).doc("how hard a limp body protects itself in the fall: it bends, curls, holds its head away and reaches for the ground; zero for a lifeless one");
    JAGE_FIELD(lean).read_only().replicated().doc("degrees the last hit tips a standing character; beyond step_angle a step does not hold it");
    JAGE_FIELD(push).read_only().replicated().doc("metres that hit still moves it");
    JAGE_FIELD(fall).read_only().doc("the way a limp body falls, in the world");
    JAGE_FIELD(fall_ticks).read_only();
    JAGE_FIELD(touch_ticks).read_only();
}
JAGE_SCHEMA_IMPL(RagdollDrive, 1, true) {
    b.doc("One group's motor settings on a RagdollBone. Use the same group name along the hit chain.");
    JAGE_FIELD(group).doc("name of the chain that reacts together");
    JAGE_FIELD(strength).range(0, 60).doc("motor frequency in Hz, zero for free motion");
    JAGE_FIELD(damping).range(0, 4).doc("damping ratio, one for critical damping");
    JAGE_FIELD(max_force).range(0, 1000000).doc("limit per axis in N for translation and Nm for rotation");
    JAGE_FIELD(weight).range(0, 1).doc("zero follows animation kinematically, one shows the simulated body");
    JAGE_FIELD(recovery).range(0.01, 30).doc("seconds from a hit to the authored weight");
    JAGE_FIELD(hit_tick).read_only().doc("next recovery tick, zero outside a hit");
    JAGE_FIELD(blend).read_only();
    JAGE_FIELD(powered).read_only();
    JAGE_FIELD(sampled).read_only();
}
JAGE_SCHEMA_IMPL(RagdollBone, 1, true) {
    JAGE_FIELD(character).doc("the character whose presented pose follows this body");
    JAGE_FIELD(bone).doc("the name of the bone in the avatar skeleton");
}
JAGE_SCHEMA_IMPL(Attachment, 1, true) {
    b.client_chunk();
    JAGE_FIELD(character).doc("the entity with the Animator"); JAGE_FIELD(bone); JAGE_FIELD(position); JAGE_FIELD(rotation);
}
JAGE_SCHEMA_IMPL(CrowdMember, 2, true) {
    b.client_chunk();
    JAGE_FIELD(clip).doc("the clip the crowd member plays"); JAGE_FIELD(avatar).doc("the skeleton the clip plays on; the mesh's joints by name");
    JAGE_FIELD(phase).loop_fraction().doc("the fraction of the clip in 2^-64"); JAGE_FIELD(speed).range(0, 10);
}
JAGE_MIGRATION(CrowdMember, 1)(jage::core::json::Value& v) {
    using jage::core::json::Value;
    if (const Value* old = v.find("phase"); old != nullptr && old->is_number()) v.set("phase", Value(jage::animation::loop_fraction(old->as_double())));
}
JAGE_STRUCT_IMPL(TrajectoryPoint, 1) {
    JAGE_FIELD(time).range(0, 5).doc("future horizon in seconds");
    JAGE_FIELD(position).doc("desired future offset in character-local XZ metres");
    JAGE_FIELD(facing_deg).range(-360, 360).doc("desired future facing offset in degrees about +Y");
}
JAGE_SCHEMA_IMPL(MotionMatcher, 1, true) {
    JAGE_FIELD(database).doc("the pose table (.posedb.json) for base locomotion. While it loads the clip graph keeps playing, then layer 0 blends into the match");
    JAGE_FIELD(enabled).predicted().doc("on: pose search drives layer 0 while upper layers compose on top; off: graph layer 0 runs");
    JAGE_FIELD(blend_seconds).range(0.02, 1.0).doc("critically damped spring inertialization duration on pose jumps");
    JAGE_FIELD(search_interval).range(0, 1).doc("minimum seconds between periodic pose searches");
    JAGE_FIELD(continuing_bias).range(0, 10).doc("cost discount applied to the continuing clip window; once a take has run out, how much more a loop's path may cost and still follow it");
    JAGE_FIELD(trajectory_weight).range(0, 100).doc("multiplier on future trajectory cost channels");
    JAGE_FIELD(pose_weight).range(0, 100).doc("multiplier on current pose cost channels");
    JAGE_FIELD(tag_mask).predicted().doc("chooser bitmask selecting allowed clips in the pose database");
    JAGE_FIELD(playing_tags).predicted().doc("tags by which the take that plays goes on although tag_mask has none of its own: a search keeps it and chooses none anew by them");
    JAGE_FIELD(kind_tags).predicted().doc("tags that name a kind of row, as a start, a turn or a stop: such a row is chosen only while tag_mask has its kind and, where the row has other tags too, one of those; zero: one shared tag chooses any row");
    JAGE_FIELD(kinds_only).predicted().doc("rows without one of kind_tags are out, unless no row of the asked kind goes the way the path does");
    JAGE_FIELD(from_start).predicted().doc("a row of the asked kind is entered at the end of its exclude_start and nowhere later, as a take that begins with an event is");
    JAGE_FIELD(asked_turn).range(-180, 180).predicted().doc("degrees a take has to turn: rows of the asked kind whose root turns by another angle, more than 45 degrees off, are out while one fits; with from_start the nearest row is entered at its start, whatever its pose costs; zero lets the path and the pose choose");
    JAGE_FIELD(trajectory).predicted().doc("desired future trajectory points in character-local XZ");
}
JAGE_SCHEMA_IMPL(MotionMatchState, 1, true) {
    JAGE_FIELD(database).read_only().doc("the pose database asset id bound to this state");
    JAGE_FIELD(clip_index).predicted().doc("selected clip index in the pose database, -1 before first match");
    JAGE_FIELD(clip_time).predicted().doc("monotonic exact normalised phase of the active clip");
    JAGE_FIELD(previous_clip_index).predicted();
    JAGE_FIELD(previous_clip_time).predicted();
    JAGE_FIELD(jump_serial).predicted().doc("monotonic counter incremented on every clip cut or mode switch");
    JAGE_FIELD(last_cost).read_only().doc("cost of the last winning pose match");
    JAGE_FIELD(search_cooldown).predicted().range(0, 1).doc("seconds remaining until the next periodic pose search");
    JAGE_FIELD(last_tag_mask).predicted().doc("tag_mask with playing_tags at the last pose search");
    JAGE_FIELD(foot_contacts).predicted().doc("foot plant bits from the matched frame (bit 0 left, bit 1 right)");
    JAGE_FIELD(active).predicted().doc("true while motion matching owns layer 0");
}

namespace jage::animation {
void link_animation_components() noexcept {}
}  // namespace jage::animation
