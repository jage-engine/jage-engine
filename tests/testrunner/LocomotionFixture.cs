using Jage;
using Jage.Animation;
using Jage.Testing;

namespace RunnerFixture
{
    // The animator's locomotion members add and write the components the warps read (manual 32, "Locomotion warping")
    public class RunnerPassingLocomotion
    {
        [Test]
        public void AHitReleasesTheBoundGroupAndARiseRequiresPermission()
        {
            World w = TestRun.World;
            Entity e = w.Create<Jage.Components.Animator, Jage.Components.PhysicalAnimation>();
            Entity arm = w.Create<Jage.Components.RagdollBone, Jage.Components.RagdollDrive, Jage.Components.RigidBody>();
            Expect.True(w.SetParent(arm, e));
            w.Get<Jage.Components.RagdollBone>(arm).character = e;
            w.Get<Jage.Components.RagdollBone>(arm).bone = EngineMemory.Intern("Elbow");
            Animator a = Animators.Of(w, e);
            Expect.False(a.ApplyHit("Head", Vec3.Zero, Vec3.Up));
            Expect.False(a.ApplyHit("Elbow", Vec3.Zero, new Vec3(float.NaN, 0, 0)));
            Expect.Equal(0u, w.Read<Jage.Components.RagdollDrive>(arm).hit_tick);
            Expect.True(a.ApplyHit("Elbow", Vec3.Zero, Vec3.Up));
            Expect.Equal(1u, w.Read<Jage.Components.RagdollDrive>(arm).hit_tick);
            a.Fall();
            Expect.True(w.Read<Jage.Components.PhysicalAnimation>(e).limp && !w.Read<Jage.Components.PhysicalAnimation>(e).get_up);
            a.GetUp();
            Expect.True(w.Read<Jage.Components.PhysicalAnimation>(e).get_up);
        }

        [Test]
        public void PoseBudgetAndLodTiersUseTheSceneDefaults()
        {
            World w = TestRun.World;
            Entity e = w.Create<Jage.Components.AnimationLod>();
            Entity settings = w.Create<Jage.Components.AnimationBudget>();
            w.Get<Jage.Components.AnimationBudget>(settings).frame_us = 1750;
            w.Get<Jage.Components.AnimationLod>(e).distant.period = 6;
            var lod = w.Read<Jage.Components.AnimationLod>(e);
            Expect.True(w.Read<Jage.Components.AnimationBudget>(settings).frame_us == 1750);
            Expect.True(lod.close.modifiers && lod.medium.period == 2 && !lod.distant.modifiers);
            Expect.True(lod.distant.period == 6 && lod.distant.layers == 1 && lod.distant.influences == 2);
        }

        [Test]
        public void ShapeOverridesGrowReplaceAndClearByName()
        {
            World w = TestRun.World;
            Animator a = Animators.Of(w, w.Create<Jage.Components.Animator>());
            for (int i = 0; i < 80; ++i) a.SetShapeWeight("face" + i, 0.75f);
            a.SetShapeWeight("face4", 0.25f);
            Expect.Equal(0.25f, a.GetShapeWeight("face4"));
            a.ClearShapeWeight("face4");
            Expect.Equal(0.1f, a.GetShapeWeight("face4", 0.1f));
            Expect.Equal(0.75f, a.GetShapeWeight("face79"));
        }

        [Test]
        public void TheAnimatorsWarpMembersAddAndWriteTheirComponents()
        {
            World w = TestRun.World;
            Entity e = w.Create<Jage.Components.Animator>();
            Animator a = Animators.Of(w, e);
            // reading adds nothing, and switching off what is not there adds nothing either
            Expect.True(a.CapsuleVelocity.x == 0 && a.AnimationVelocity.z == 0 && !a.StrideWarping && !a.OrientationWarping && !a.FootLocking);
            a.StrideWarping = false;
            a.OrientationWarping = false;
            a.FootLocking = false;
            Expect.False(w.Has<Jage.Components.CapsuleMotion>(e) || w.Has<Jage.Components.StrideWarp>(e) || w.Has<Jage.Components.OrientationWarp>(e) || w.Has<Jage.Components.FootLock>(e));
            // the first write adds the component with its defaults
            a.CapsuleVelocity = new Vec3(1, 0, 2);
            a.AnimationVelocity = new Vec3(0, 0, 1.5f);
            Jage.Components.CapsuleMotion motion = w.Read<Jage.Components.CapsuleMotion>(e);
            Expect.True(motion.velocity.x == 1 && motion.velocity.z == 2 && motion.animation_velocity.z == 1.5f);
            Expect.True(a.CapsuleVelocity.z == 2 && a.AnimationVelocity.z == 1.5f);
            a.StrideWarping = true;
            a.OrientationWarping = true;
            a.FootLocking = true;
            Expect.True(a.StrideWarping && a.OrientationWarping && a.FootLocking);
            Expect.Equal(1.5f, w.Read<Jage.Components.StrideWarp>(e).max_ratio);
            Expect.Equal(90f, w.Read<Jage.Components.OrientationWarp>(e).max_degrees);
            Expect.Equal(0.35f, w.Read<Jage.Components.FootLock>(e).max_distance);
            a.SetFootContacts(1, 0.25f);
            Expect.True(w.Read<Jage.Components.FootLock>(e).left_contact == 1 && w.Read<Jage.Components.FootLock>(e).right_contact == 0.25f);
            // switching off keeps the component and its settings
            w.Get<Jage.Components.StrideWarp>(e).max_ratio = 1.25f;
            a.StrideWarping = false;
            a.FootLocking = false;
            Expect.True(w.Has<Jage.Components.StrideWarp>(e) && !a.StrideWarping && w.Read<Jage.Components.StrideWarp>(e).max_ratio == 1.25f);
            Expect.True(w.Has<Jage.Components.FootLock>(e) && !a.FootLocking && a.OrientationWarping);
        }

        [Test]
        public void TwistBonesFollowUntilTheyAreSwitchedOff()
        {
            World w = TestRun.World;
            Entity e = w.Create<Jage.Components.Animator>();
            Animator a = Animators.Of(w, e);
            Expect.True(a.TwistFollowing);
            a.TwistFollowing = true;
            Expect.False(w.Has<Jage.Components.TwistBones>(e));
            a.TwistFollowing = false;
            Expect.True(w.Has<Jage.Components.TwistBones>(e) && !a.TwistFollowing);
            a.TwistFollowing = true;
            Expect.True(a.TwistFollowing);
        }

        [Test]
        public void FullBodyGoalsUpdateBySlotAndReleaseWithoutRemovingTheFade()
        {
            World w = TestRun.World;
            Entity e = w.Create<Jage.Components.Animator>();
            Entity rifle = w.Create<Jage.Components.Transform>();
            Animator a = Animators.Of(w, e);
            a.SetIkGoal(Jage.Components.IkSlot.LeftHand, Vec3.Zero, Quat.Identity);
            a.SetIkGoal(Jage.Components.IkSlot.LeftHand, new Vec3(0, 0, .1f), Quat.Identity, rifle, "grip", 1, .5f, .1f, .2f);
            a.SetIkJoint("Spine", 20, .25f);
            a.SetIkJoint("Spine", 15, .5f);
            a.ClearIkGoal(Jage.Components.IkSlot.LeftHand);
            var goals = w.GetBuffer<Jage.Components.IkEffector>(e, Jage.Components.FullBodyIk.effectorsField);
            var joints = w.GetBuffer<Jage.Components.IkJoint>(e, Jage.Components.FullBodyIk.jointsField);
            Expect.True(goals.Length == 1 && !goals[0].active && goals[0].target == (EntityRef)rifle);
            Expect.True(goals[0].position.z == .1f && goals[0].rotation_weight == .5f && goals[0].blend_out == .2f);
            Expect.True(joints.Length == 1 && joints[0].max_angle == 15 && joints[0].stiffness == .5f);
            a.SetIkGoal(Jage.Components.IkSlot.LeftElbow, new Vec3(1, 1, 0), Quat.Identity, blendIn: .2f);
            goals = w.GetBuffer<Jage.Components.IkEffector>(e, Jage.Components.FullBodyIk.effectorsField);
            Expect.True(goals.Length == 2 && goals[1].slot == Jage.Components.IkSlot.LeftElbow && goals[1].position_weight == 1 && goals[1].blend_in == .2f);
        }

        [Test]
        public void ChainsUpdateByTipAndInteractionsTakeOneSlotAtATime()
        {
            World w = TestRun.World;
            Entity e = w.Create<Jage.Components.Animator>();
            Entity cup = w.Create<Jage.Components.Transform>();
            Entity door = w.Create<Jage.Components.Transform>();
            Animator a = Animators.Of(w, e);
            a.SetIkChain(Jage.Components.ChainSolver.Fabrik, "tail_a", "tail_d", Vec3.Zero, cup);
            a.SetIkChain(Jage.Components.ChainSolver.Ccd, "tail_a", "tail_d", new Vec3(0, 1, 0), default, "", .5f);
            a.SetIkChain(Jage.Components.ChainSolver.Aim, "neck", "head", Vec3.Zero, cup, "", 1, new Vec3(0, 1, 0));
            var chains = w.GetBuffer<Jage.Components.IkChain>(e, Jage.Components.IkChains.chainsField);
            Expect.True(chains.Length == 2 && chains[0].solver == Jage.Components.ChainSolver.Ccd && chains[0].weight == .5f && chains[0].iterations == 16);
            Expect.True(chains[1].target == (EntityRef)cup && chains[1].aim_axis.z == 1 && chains[1].pole.y == 1);
            Expect.True(a.SetIkChainWeight("head", .25f) && !a.SetIkChainWeight("hand", 1));
            a.ClearIkChain("tail_d");
            chains = w.GetBuffer<Jage.Components.IkChain>(e, Jage.Components.IkChains.chainsField);
            Expect.True(chains.Length == 1 && chains[0].weight == .25f);
            a.SetRotationLimit("knee", new Vec3(1, 0, 0), 0, 0, 120);
            a.SetRotationLimit("knee", new Vec3(1, 0, 0), 0, -5, 130);
            var joints = w.GetBuffer<Jage.Components.RotationLimit>(e, Jage.Components.RotationLimits.jointsField);
            Expect.True(joints.Length == 1 && joints[0].twist_min == -5 && joints[0].twist_max == 130);

            Expect.False(a.StartInteraction(cup));
            w.Add<Jage.Components.InteractionTarget>(cup);
            w.Add<Jage.Components.InteractionTarget>(door);
            w.Get<Jage.Components.InteractionTarget>(door).slot = Jage.Components.IkSlot.LeftHand;
            Expect.True(a.StartInteraction(cup) && a.StartInteraction(door) && !a.StartInteraction(cup));
            Expect.True(a.IsInteracting(Jage.Components.IkSlot.RightHand, out var held) && held.target == (EntityRef)cup);
            Expect.True(a.PauseInteraction(Jage.Components.IkSlot.RightHand) && a.StartInteraction(door, Jage.Components.IkSlot.RightHand, true));
            var active = w.GetBuffer<Jage.Components.Interaction>(e, Jage.Components.Interactions.activeField);
            Expect.True(active.Length == 3 && active[0].stopped && !active[0].paused && active[2].target == (EntityRef)door);
            Expect.True(a.StopInteraction(Jage.Components.IkSlot.LeftHand) && !a.StopInteraction(Jage.Components.IkSlot.LeftHand));
        }

        [Test]
        public void HandGripsUpdateByHandAndClearOneHand()
        {
            World w = TestRun.World;
            Entity e = w.Create<Jage.Components.Animator>();
            Animator a = Animators.Of(w, e);
            a.SetHandGrip(Jage.Components.Hand.Left, new AssetRef { id = 4 }, .5f);
            a.SetHandGrip(Jage.Components.Hand.Right, new AssetRef { id = 5 }, 1.2f, .5f, false);
            a.SetHandGrip(Jage.Components.Hand.Left, new AssetRef { id = 6 }, .75f);
            var grips = w.GetBuffer<Jage.Components.HandGrip>(e, Jage.Components.HandPose.handsField);
            Expect.True(grips.Length == 2 && grips[0].clip.id == 6 && grips[0].time == .75f && grips[0].follow_ik);
            Expect.True(grips[1].hand == Jage.Components.Hand.Right && grips[1].weight == .5f && !grips[1].follow_ik);
            a.ClearHandGrip(Jage.Components.Hand.Left);
            grips = w.GetBuffer<Jage.Components.HandGrip>(e, Jage.Components.HandPose.handsField);
            Expect.True(grips.Length == 1 && grips[0].hand == Jage.Components.Hand.Right);
        }

        [Test]
        public void DistanceMatchingSwitchesBetweenSignedTravelAndPrediction()
        {
            World w = TestRun.World;
            Entity e = w.Create<Jage.Components.Animator>();
            Animator a = Animators.Of(w, e);
            a.DistanceMatching = false;
            Expect.False(w.Has<Jage.Components.DistanceMatch>(e));
            a.SetMatchDistance(-0.25f);
            var m = w.Read<Jage.Components.DistanceMatch>(e);
            Expect.True(a.DistanceMatching && m.use_distance && m.distance == -0.25f && m.braking == 8f);
            a.SetMatchDistance(null);
            Expect.False(w.Read<Jage.Components.DistanceMatch>(e).use_distance);
            Expect.False(a.TryGetDistancePrediction(out _, out _));
            a.DistanceMatching = false;
            Expect.False(a.DistanceMatching);
        }

        [Test]
        public void SetFootContactsAddsTheLockItWrites()
        {
            World w = TestRun.World;
            Entity e = w.Create<Jage.Components.Animator>();
            Animators.Of(w, e).SetFootContacts(0.75f, 1);
            Jage.Components.FootLock l = w.Read<Jage.Components.FootLock>(e);
            Expect.True(l.enabled && l.left_contact == 0.75f && l.right_contact == 1);
        }

        // The warp members (manual 32, "Motion warping"): SetWarpTarget adds MotionWarp and one target per name
        [Test]
        public void SetWarpTargetAddsOneTargetPerNameAndClearKeepsIt()
        {
            World w = TestRun.World;
            Entity e = w.Create<Jage.Components.Animator>();
            Animator a = Animators.Of(w, e);
            Expect.False(a.MotionWarping || a.TryGetWarpTarget("ledge", out _));
            a.SetWarpTarget("ledge", new Vec3(0, 1.5f, 0.65f), Quat.Identity);
            a.SetWarpTarget("ledge", new Vec3(0, 2.25f, 0.65f), Quat.Identity);
            a.SetWarpTarget("landing", new Vec3(0, 0, 2.1f), Quat.Identity);
            Expect.True(a.MotionWarping && a.TryGetWarpTarget("ledge", out Jage.Components.WarpTarget t) && t.position.y == 2.25 && t.rotation.w == 1 && t.active && t.clip == -1 && t.scale.x == 1);
            Expect.Equal(Jage.Components.WarpResult.None, a.GetWarpResult("landing"));
            a.ClearWarpTarget("ledge");
            Expect.True(a.TryGetWarpTarget("ledge", out Jage.Components.WarpTarget cleared) && !cleared.active && a.TryGetWarpTarget("landing", out _));
            // through the world's origin for a mover without a parent, as it is under one
            Entity origin = w.Create<Jage.Components.SceneOrigin>(), deck = w.Create<Jage.Components.Transform>(), child = w.Create<Jage.Components.Transform>();
            w.Get<Jage.Components.SceneOrigin>(origin) = new Jage.Components.SceneOrigin { ecef = new Vec3d(700000, 0, 400000), space = Jage.Components.WorldSpace.Flat };
            a.SetWarpTarget("ledge", new Vec3(0.5f, 1.5f, 2), Quat.Identity);
            Expect.True(a.TryGetWarpTarget("ledge", out t) && t.position.x == 700000.5 && t.position.y == 1.5 && t.position.z == 400002);
            w.SetParent(child, deck);
            a.WarpMover = child;
            a.SetWarpTarget("ledge", new Vec3(0.5f, 1.5f, 2), Quat.Identity);
            Expect.True(a.TryGetWarpTarget("ledge", out t) && t.position.x == 0.5 && t.position.z == 2);
            w.Destroy(origin);
            Entity capsule = w.Create<Jage.Components.Transform>();
            a.WarpMover = capsule;
            Expect.True(a.WarpMover == (EntityRef)capsule);
            a.MotionWarping = false;
            Expect.True(w.Has<Jage.Components.MotionWarp>(e) && !a.MotionWarping);
        }

        // The motion matching members (manual 32, "Motion matching"): read defaults without adding, write adds MotionMatcher
        [Test]
        public void MotionMatchingMembersAddAndWriteMotionMatcher()
        {
            World w = TestRun.World;
            Entity e = w.Create<Jage.Components.Animator>();
            Animator a = Animators.Of(w, e);
            Expect.False(a.MotionMatching);
            Expect.Equal(~0u, a.MotionMatchTagMask);
            Expect.Equal(-1, a.MotionMatchClipIndex);
            Expect.Equal(0f, a.MotionMatchLastCost);
            Expect.Equal((byte)0, a.MotionMatchFootContacts);
            a.MotionMatching = false;
            Expect.False(w.Has<Jage.Components.MotionMatcher>(e));
            a.MotionMatchTagMask = 3u;
            a.SetMotionMatchTrajectory(new[]
            {
                new Jage.Components.TrajectoryPoint { time = 0.2f, position = new Vec2(0f, 0.5f), facing_deg = 10f },
                new Jage.Components.TrajectoryPoint { time = 0.4f, position = new Vec2(0.1f, 1.0f), facing_deg = 20f },
            });
            a.MotionMatching = true;
            Expect.True(w.Has<Jage.Components.MotionMatcher>(e) && a.MotionMatching && a.MotionMatchTagMask == 3u);
            var pts = w.GetBuffer<Jage.Components.TrajectoryPoint>(e, Jage.Components.MotionMatcher.trajectoryField);
            Expect.Equal(2, pts.Length);
            Expect.Equal(0.2f, pts[0].time);
            Expect.Equal(1.0f, pts[1].position.y);
            a.MotionMatching = false;
            Expect.True(w.Has<Jage.Components.MotionMatcher>(e) && !a.MotionMatching);
        }

        // The mark of a watched figure (manual 32, "Rewind"): reading adds nothing, seconds add AnimationWatch, 0 switches it off
        [Test]
        public void WatchSecondsMarksAFigure()
        {
            World w = TestRun.World;
            Entity e = w.Create<Jage.Components.Animator>();
            Animator a = Animators.Of(w, e);
            Expect.Equal(0f, a.WatchSeconds);
            a.WatchSeconds = 0f;
            Expect.False(w.Has<Jage.Components.AnimationWatch>(e));
            a.WatchSeconds = 12f;
            Expect.True(w.Has<Jage.Components.AnimationWatch>(e));
            Expect.Equal(12f, a.WatchSeconds);
            a.WatchSeconds = 1000f;
            Expect.Equal(300f, a.WatchSeconds);
            a.WatchSeconds = 0f;
            Expect.True(w.Has<Jage.Components.AnimationWatch>(e) && !w.Read<Jage.Components.AnimationWatch>(e).enabled);
        }

        // Traversal (manual 32, "Traversal"): TryFind from an entity without an animator answers the queries and the decision alone
        [Test]
        public void TraversalTryFindMeasuresABlockAndRefusesATallOne()
        {
            World w = TestRun.World;
            Entity Box(Vec3 at, Vec3 size)
            {
                Entity b = w.Create<Jage.Components.Transform, Jage.Components.Collider>();
                w.Get<Jage.Components.Transform>(b).position = at;
                w.Get<Jage.Components.Collider>(b).size = size;
                return b;
            }
            Box(new Vec3(200, -0.25f, 0), new Vec3(10, 0.5f, 10));
            Entity block = Box(new Vec3(200, 0.75f, 1.6f), new Vec3(3, 1.5f, 2));
            Box(new Vec3(203.5f, 1.4f, 1.6f), new Vec3(3, 2.8f, 2));
            Jage.Physics.Sync(w);
            Entity c = w.Create<Jage.Components.Transform, Jage.Components.Traversal>();
            w.Get<Jage.Components.Transform>(c).position = new Vec3(200, 0, 0);
            Expect.True(Traversal.TryFind(w, c, new Vec3(0, 0, 1), out TraversalFind f));
            Expect.True(f.Action == Jage.Components.TraversalAction.Mantle && f.Obstacle == block && System.Math.Abs(f.Height - 1.5f) < 1e-4f && System.Math.Abs(f.Edge.z - 0.6f) < 1e-4f);
            Expect.True(f.Targets.Length == 2 && f.Targets[0].Name == "ledge_reach" && f.Targets[1].Name == "ledge" && System.Math.Abs(f.Targets[1].Position.y - 1.5f) < 1e-4f);
            w.Get<Jage.Components.Transform>(c).position = new Vec3(203.5f, 0, 0);
            Expect.False(Traversal.TryFind(w, c, new Vec3(0, 0, 1), out TraversalFind tall));
            Expect.Equal(Jage.Components.TraversalRefusal.TooHigh, tall.Refusal);
            Expect.True(Traversal.Events(w, c).Length == 0 && !Traversal.Cancel(w, c) && !Traversal.IsActive(w, c));
        }
    }
}
