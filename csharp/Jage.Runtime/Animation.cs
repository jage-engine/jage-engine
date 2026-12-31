// source: own, manual 32 "C#"
using System;
using System.Text;
using Jage.Components;

namespace Jage.Animation
{
    /// <summary>A state of a layer as the animator stands.</summary>
    public readonly struct StateInfo
    {
        public readonly uint NameHash, FullPathHash, TagHash;
        public readonly double NormalizedTime;  // whole loops plus the fraction
        public readonly float Length, Speed;
        public readonly bool Loop, Valid;
        internal StateInfo(uint name, uint path, uint tag, bool loop, double time, float length, float speed, bool valid)
        { NameHash = name; FullPathHash = path; TagHash = tag; Loop = loop; NormalizedTime = time; Length = length; Speed = speed; Valid = valid; }
        public bool IsName(string name) { uint h = Animator.StringToHash(name); return h == NameHash || h == FullPathHash; }
        public bool IsTag(string tag) => Animator.StringToHash(tag) == TagHash;
    }

    /// <summary>An event of the last tick: a clip's, or that a part of a movement modifier or a state began or ended.</summary>
    public readonly struct ClipEvent
    {
        public readonly string Name, StringValue;
        public readonly float FloatValue, Time, Weight;  // Weight: the clip's share when it fired
        public readonly int IntValue, Layer, State;
        /// <summary>a moment, or the start or the end of a part</summary>
        public readonly AnimationEventKind Kind;
        internal ClipEvent(string name, float f, int i, string s, int layer, int state, float time, float weight, AnimationEventKind kind) { Kind = kind; Name = name; FloatValue = f; IntValue = i; StringValue = s; Layer = layer; State = state; Time = time; Weight = weight; }
    }

    /// <summary>The controls of an entity's Animator component (chapter 32): parameters, triggers, states, layers, events and bones. The humanoid profile's slots.</summary>
    public enum HumanBone
    {
        Hips = 0,
        LeftUpperLeg = 1,
        RightUpperLeg = 2,
        LeftLowerLeg = 3,
        RightLowerLeg = 4,
        LeftFoot = 5,
        RightFoot = 6,
        Spine = 7,
        Chest = 8,
        Neck = 9,
        Head = 10,
        LeftShoulder = 11,
        RightShoulder = 12,
        LeftUpperArm = 13,
        RightUpperArm = 14,
        LeftLowerArm = 15,
        RightLowerArm = 16,
        LeftHand = 17,
        RightHand = 18,
        LeftToes = 19,
        RightToes = 20,
        LeftEye = 21,
        RightEye = 22,
        Jaw = 23,
        LeftThumbProximal = 24,
        LeftThumbIntermediate = 25,
        LeftThumbDistal = 26,
        LeftIndexProximal = 27,
        LeftIndexIntermediate = 28,
        LeftIndexDistal = 29,
        LeftMiddleProximal = 30,
        LeftMiddleIntermediate = 31,
        LeftMiddleDistal = 32,
        LeftRingProximal = 33,
        LeftRingIntermediate = 34,
        LeftRingDistal = 35,
        LeftLittleProximal = 36,
        LeftLittleIntermediate = 37,
        LeftLittleDistal = 38,
        RightThumbProximal = 39,
        RightThumbIntermediate = 40,
        RightThumbDistal = 41,
        RightIndexProximal = 42,
        RightIndexIntermediate = 43,
        RightIndexDistal = 44,
        RightMiddleProximal = 45,
        RightMiddleIntermediate = 46,
        RightMiddleDistal = 47,
        RightRingProximal = 48,
        RightRingIntermediate = 49,
        RightRingDistal = 50,
        RightLittleProximal = 51,
        RightLittleIntermediate = 52,
        RightLittleDistal = 53,
        UpperChest = 54,
        LastBone = 55
    }

    /// <summary>One entity's animator. A call whose text says that it adds a component changes the entity's rows the first time: in a loop over a query that
    /// holds the entity it throws at the loop's next step, so loop over Query.CollectEntities there or create the entity with the component.</summary>
    public readonly unsafe struct Animator
    {
        public readonly World World;
        public readonly Entity Entity;
        public Animator(World world, Entity entity) { World = world; Entity = entity; }

        public bool IsValid => World.Exists(Entity) && World.Has<Components.Animator>(Entity);
        public bool Enabled { get => Animators.IsEnabled(World, Entity); set => Animators.SetEnabled(World, Entity, value); }
        public float Speed { get => World.Read<Components.Animator>(Entity).speed; set => World.Get<Components.Animator>(Entity).speed = value; }
        public bool ApplyRootMotion { get => World.Read<Components.Animator>(Entity).apply_root_motion; set => World.Get<Components.Animator>(Entity).apply_root_motion = value; }

        /// <summary>Release the physical assembly with its current velocities.</summary>
        public void Fall()
        {
            ref var control = ref World.Get<PhysicalAnimation>(Entity);
            control.get_up = false;
            control.limp = true;
        }

        /// <summary>The step_angle of its PhysicalAnimation as its movement modifiers leave it: a lean beyond it is more than a step can catch.</summary>
        public float StepAngle
        {
            get
            {
                float own = World.Has<PhysicalAnimation>(Entity) ? World.Read<PhysicalAnimation>(Entity).step_angle : 0;
                return Math.Clamp(World.Has<MoveModifiers>(Entity) ? own * World.Read<MoveModifiers>(Entity).balance.footing : own, 0, 45);
            }
        }

        /// <summary>Request a rise once the limp assembly has settled.</summary>
        public void GetUp() => World.Get<PhysicalAnimation>(Entity).get_up = true;

        /// <summary>Apply a world-space impulse at a point and release the named bone's group for its recovery interval.</summary>
        public bool ApplyHit(string bone, Vec3 point, Vec3 impulse)
        {
            if (!Engine.Attached || string.IsNullOrEmpty(bone)) return false;
            int n = Encoding.UTF8.GetByteCount(bone);
            Span<byte> name = n <= 256 ? stackalloc byte[n] : new byte[n];
            Encoding.UTF8.GetBytes(bone, name);
            float* at = stackalloc float[3] { point.x, point.y, point.z };
            float* force = stackalloc float[3] { impulse.x, impulse.y, impulse.z };
            fixed (byte* p = name) return Engine.Api->physics_apply_hit(World.Checked, Entity.Id, p, (uint)n, at, force) != 0;
        }

        public static uint StringToHash(string text)
        {
            int n = Encoding.UTF8.GetByteCount(text);
            Span<byte> b = n <= 256 ? stackalloc byte[n] : new byte[n];
            Encoding.UTF8.GetBytes(text, b);
            fixed (byte* p = b) return Engine.Api->anim_hash(p, (uint)n);
        }

        int Parameter(string name)
        {
            int n = Encoding.UTF8.GetByteCount(name);
            Span<byte> b = n <= 256 ? stackalloc byte[n] : new byte[n];
            Encoding.UTF8.GetBytes(name, b);
            fixed (byte* p = b) return Engine.Api->anim_parameter(World.Checked, Entity.Id, p, (uint)n, 0);
        }
        int Parameter(int hash) => Engine.Api->anim_parameter(World.Checked, Entity.Id, null, 0, (uint)hash);

        public void SetFloat(string name, float value) => Engine.Api->anim_set(World.Checked, Entity.Id, Parameter(name), value);
        public void SetFloat(int hash, float value) => Engine.Api->anim_set(World.Checked, Entity.Id, Parameter(hash), value);
        public float GetFloat(string name) => Engine.Api->anim_get(World.Checked, Entity.Id, Parameter(name));
        public float GetFloat(int hash) => Engine.Api->anim_get(World.Checked, Entity.Id, Parameter(hash));
        /// <summary>the damped SetFloat: the value moves toward the target with a critically damped spring of dampTime seconds</summary>
        public void SetFloat(string name, float value, float dampTime, float deltaTime) => SetFloat(name, Damp(GetFloat(name), value, dampTime, deltaTime));
        public void SetFloat(int hash, float value, float dampTime, float deltaTime) => SetFloat(hash, Damp(GetFloat(hash), value, dampTime, deltaTime));
        static float Damp(float current, float target, float time, float dt)
        {
            if (time <= 0 || dt <= 0) return target;
            float omega = 2 / time, x = omega * dt;
            float e = 1 / (1 + x + 0.48f * x * x + 0.235f * x * x * x);
            return target + (current - target) * e;
        }
        public void SetInteger(string name, int value) => SetFloat(name, value);
        public void SetInteger(int hash, int value) => SetFloat(hash, value);
        public int GetInteger(string name) => (int)MathF.Round(GetFloat(name));
        public int GetInteger(int hash) => (int)MathF.Round(GetFloat(hash));
        public void SetBool(string name, bool value) => SetFloat(name, value ? 1 : 0);
        public void SetBool(int hash, bool value) => SetFloat(hash, value ? 1 : 0);
        public bool GetBool(string name) => GetFloat(name) != 0;
        public bool GetBool(int hash) => GetFloat(hash) != 0;
        public void SetTrigger(string name) => SetFloat(name, 1);
        public void SetTrigger(int hash) => SetFloat(hash, 1);
        public void ResetTrigger(string name) => SetFloat(name, 0);
        public void ResetTrigger(int hash) => SetFloat(hash, 0);
        public bool HasParameter(string name) => Parameter(name) >= 0;

        bool Play(string? state, int hash, int layer, float time, float fade, bool fixedTime)
        {
            if (state == null) return Engine.Api->anim_play(World.Checked, Entity.Id, null, 0, (uint)hash, layer, time, fade, fixedTime ? 1 : 0) != 0;
            int n = Encoding.UTF8.GetByteCount(state);
            Span<byte> b = n <= 256 ? stackalloc byte[n] : new byte[n];
            Encoding.UTF8.GetBytes(state, b);
            fixed (byte* p = b) return Engine.Api->anim_play(World.Checked, Entity.Id, p, (uint)n, 0, layer, time, fade, fixedTime ? 1 : 0) != 0;
        }
        public void Play(string state, int layer = -1, float normalizedTime = -1) => Play(state, 0, layer, normalizedTime, -1, false);
        public void Play(int stateHash, int layer = -1, float normalizedTime = -1) => Play(null, stateHash, layer, normalizedTime, -1, false);
        public void CrossFade(string state, float normalizedDuration, int layer = -1, float normalizedOffset = 0) => Play(state, 0, layer, normalizedOffset, normalizedDuration, false);
        public void CrossFade(int stateHash, float normalizedDuration, int layer = -1, float normalizedOffset = 0) => Play(null, stateHash, layer, normalizedOffset, normalizedDuration, false);
        public void CrossFadeInFixedTime(string state, float seconds, int layer = -1, float normalizedOffset = 0) => Play(state, 0, layer, normalizedOffset, seconds, true);
        /// <summary>Play at a time in seconds: the state's length turns it into a normalised time</summary>
        public void PlayInFixedTime(string state, int layer = -1, float fixedTime = 0)
        {
            Play(state, 0, layer, 0, -1, false);
            float length = GetCurrentStateInfo(layer < 0 ? 0 : layer).Length;
            if (length > 0) Play(state, 0, layer, fixedTime / length, -1, false);
        }
        public void PlayInFixedTime(int stateHash, int layer = -1, float fixedTime = 0)
        {
            Play(null, stateHash, layer, 0, -1, false);
            float length = GetCurrentStateInfo(layer < 0 ? 0 : layer).Length;
            if (length > 0) Play(null, stateHash, layer, fixedTime / length, -1, false);
        }
        public bool HasState(int layer, int stateHash) => Engine.Api->anim_has_state(World.Checked, Entity.Id, layer, (uint)stateHash) != 0;
        public string GetLayerName(int layer)
        {
            byte* data = null;
            uint n = Engine.Api->anim_layer_name_snapshot(World.Checked, Entity.Id, layer, &data);
            return NativeText.Take(data, n);
        }
        /// <summary>the bone entity of a humanoid slot or a bone name; Entity.Null when the rig has none</summary>
        public Entity BoneEntity(HumanBone bone) => BoneEntity(bone.ToString());
        public Entity BoneEntity(string slotOrBone)
        {
            int n = Encoding.UTF8.GetByteCount(slotOrBone);
            Span<byte> b = n <= 256 ? stackalloc byte[n] : new byte[n];
            Encoding.UTF8.GetBytes(slotOrBone, b);
            ulong id;
            fixed (byte* p = b) id = Engine.Api->anim_bone_entity(World.Checked, Entity.Id, p, (uint)n);
            return new Entity(id);
        }
        /// <summary>the last tick's root motion in the world frame</summary>
        public Vec3 DeltaPosition => World.Has<RootMotion>(Entity) ? Transforms.WorldRotation(World, Entity) * World.Read<RootMotion>(Entity).delta_position : default;
        public Quat DeltaRotation => World.Has<RootMotion>(Entity) ? World.Read<RootMotion>(Entity).delta_rotation : Quat.Identity;
        public bool HasRootMotion => World.Has<RootMotion>(Entity);
        public bool IsHuman => World.Read<Components.Animator>(Entity).avatar.id != 0;
        public AssetRef Graph { get => World.Read<Components.Animator>(Entity).graph; set => World.Get<Components.Animator>(Entity).graph = value; }
        public AssetRef Avatar { get => World.Read<Components.Animator>(Entity).avatar; set => World.Get<Components.Animator>(Entity).avatar = value; }
        public bool KeepStateOnDisable { get => World.Read<Components.Animator>(Entity).keep_state_on_disable; set => World.Get<Components.Animator>(Entity).keep_state_on_disable = value; }
        public AnimatorCulling CullingMode { get => World.Read<Components.Animator>(Entity).culling_mode; set => World.Get<Components.Animator>(Entity).culling_mode = value; }
        public AnimatorUpdate UpdateMode { get => World.Read<Components.Animator>(Entity).update_mode; set => World.Get<Components.Animator>(Entity).update_mode = value; }
        /// <summary>Apply: the root motion moves the entity; Expose: a controller reads DeltaPosition and moves it</summary>
        public RootMotionMode RootMotionMode { get => World.Read<Components.Animator>(Entity).root_motion_mode; set => World.Get<Components.Animator>(Entity).root_motion_mode = value; }
        /// <summary>the capsule's velocity in world space, metres per second: what StrideWarp and OrientationWarp follow (adds CapsuleMotion)</summary>
        public Vec3 CapsuleVelocity
        {
            get => World.Has<CapsuleMotion>(Entity) ? World.Read<CapsuleMotion>(Entity).velocity : default;
            set { if (!World.Has<CapsuleMotion>(Entity)) World.Add<CapsuleMotion>(Entity); World.Get<CapsuleMotion>(Entity).velocity = value; }
        }
        /// <summary>what the playing clips travel per second in the character's frame; zero reads their motion tables (adds CapsuleMotion)</summary>
        public Vec3 AnimationVelocity
        {
            get => World.Has<CapsuleMotion>(Entity) ? World.Read<CapsuleMotion>(Entity).animation_velocity : default;
            set { if (!World.Has<CapsuleMotion>(Entity)) World.Add<CapsuleMotion>(Entity); World.Get<CapsuleMotion>(Entity).animation_velocity = value; }
        }
        /// <summary>Drives base states with distance markers from the capsule inputs (adds DistanceMatch).</summary>
        public bool DistanceMatching
        {
            get => World.Has<Components.DistanceMatch>(Entity) && World.Read<Components.DistanceMatch>(Entity).enabled;
            set { if (!World.Has<Components.DistanceMatch>(Entity)) { if (!value) return; World.Add<Components.DistanceMatch>(Entity); } World.Get<Components.DistanceMatch>(Entity).enabled = value; }
        }
        /// <summary>Supply signed metres relative to the marker. Pass null to resume prediction (adds DistanceMatch).</summary>
        public void SetMatchDistance(float? metres)
        {
            DistanceMatching = true;
            ref Components.DistanceMatch m = ref World.Get<Components.DistanceMatch>(Entity);
            m.use_distance = metres.HasValue;
            m.distance = metres.GetValueOrDefault();
        }
        /// <summary>Point (in the entity's Transform frame) and seconds until the active marker from the last predicted tick.</summary>
        public bool TryGetDistancePrediction(out Vec3 point, out float seconds)
        {
            point = default;
            seconds = 0;
            if (!DistanceMatching) return false;
            var m = World.Read<Components.DistanceMatch>(Entity);
            if (m.state < 0 || m.use_distance) return false;
            point = World.GetParent(Entity).IsNull
                ? FloatingOrigins.ToLocal(World, m.point)
                : new Vec3((float)m.point.x, (float)m.point.y, (float)m.point.z);
            seconds = m.seconds;
            return true;
        }
        /// <summary>the stride follows the capsule's speed within StrideWarp's ratios (adds StrideWarp with its defaults)</summary>
        public bool StrideWarping
        {
            get => World.Has<Components.StrideWarp>(Entity) && World.Read<Components.StrideWarp>(Entity).enabled;
            set { if (!World.Has<Components.StrideWarp>(Entity)) { if (!value) return; World.Add<Components.StrideWarp>(Entity); } World.Get<Components.StrideWarp>(Entity).enabled = value; }
        }
        /// <summary>the lower body turns to the capsule's direction, the spine back to the facing (adds OrientationWarp with its defaults)</summary>
        public bool OrientationWarping
        {
            get => World.Has<Components.OrientationWarp>(Entity) && World.Read<Components.OrientationWarp>(Entity).enabled;
            set { if (!World.Has<Components.OrientationWarp>(Entity)) { if (!value) return; World.Add<Components.OrientationWarp>(Entity); } World.Get<Components.OrientationWarp>(Entity).enabled = value; }
        }
        /// <summary>a planted foot stays where it was planted until its lift (adds FootLock with its defaults)</summary>
        public bool FootLocking
        {
            get => World.Has<Components.FootLock>(Entity) && World.Read<Components.FootLock>(Entity).enabled;
            set { if (!World.Has<Components.FootLock>(Entity)) { if (!value) return; World.Add<Components.FootLock>(Entity); } World.Get<Components.FootLock>(Entity).enabled = value; }
        }
        /// <summary>the avatar's twist bones take their share of the roll IK gave a hand, a foot or a limb; on unless set to false (which adds TwistBones)</summary>
        public bool TwistFollowing
        {
            get => !World.Has<Components.TwistBones>(Entity) || World.Read<Components.TwistBones>(Entity).enabled;
            set { if (!World.Has<Components.TwistBones>(Entity)) { if (value) return; World.Add<Components.TwistBones>(Entity); } World.Get<Components.TwistBones>(Entity).enabled = value; }
        }
        /// <summary>the feet's contacts for FootLock's Curves source, above 0.5 planted; a clip's property curves write the same fields (adds FootLock)</summary>
        public void SetFootContacts(float left, float right)
        {
            if (!World.Has<Components.FootLock>(Entity)) World.Add<Components.FootLock>(Entity);
            ref Components.FootLock l = ref World.Get<Components.FootLock>(Entity);
            l.left_contact = left;
            l.right_contact = right;
        }
        public bool FireEvents { get => World.Read<Components.Animator>(Entity).fire_events; set => World.Get<Components.Animator>(Entity).fire_events = value; }
        /// <summary>Reach a world transform or an offset on a target entity or its animated socket. For an elbow or a knee the limb bends towards the position and its hand or foot stays (adds FullBodyIk).</summary>
        public void SetIkGoal(IkSlot slot, Vec3 position, Quat rotation, EntityRef target = default, string socket = "",
                              float positionWeight = 1, float rotationWeight = 0, float blendIn = 0, float blendOut = 0)
        {
            if (!World.Has<FullBodyIk>(Entity)) World.Add<FullBodyIk>(Entity);
            var goal = new IkEffector { slot = slot, active = true, target = target, socket = EngineMemory.Intern(socket),
                position = position, rotation = rotation, position_weight = positionWeight, rotation_weight = rotationWeight,
                blend_in = blendIn, blend_out = blendOut };
            Span<IkEffector> goals = World.GetBuffer<IkEffector>(Entity, FullBodyIk.effectorsField);
            for (int i = goals.Length - 1; i >= 0; --i)
                if (goals[i].slot == slot) { goals[i] = goal; return; }
            int n = goals.Length;
            World.ResizeBuffer<IkEffector>(Entity, FullBodyIk.effectorsField, n + 1)[n] = goal;
        }
        /// <summary>Release a goal over its blend-out interval.</summary>
        public void ClearIkGoal(IkSlot slot)
        {
            if (!World.Has<FullBodyIk>(Entity)) return;
            Span<IkEffector> goals = World.GetBuffer<IkEffector>(Entity, FullBodyIk.effectorsField);
            for (int i = 0; i < goals.Length; ++i) if (goals[i].slot == slot) goals[i].active = false;
        }
        /// <summary>Solve a chain of bones after the animation, one per tip: Fabrik and Ccd reach the target, Aim points the tip's aim axis at it. Without a target the position is in the world (adds IkChains).</summary>
        public void SetIkChain(ChainSolver solver, string root, string tip, Vec3 position, EntityRef target = default, string socket = "", float weight = 1, Vec3 pole = default)
        {
            if (!World.Has<IkChains>(Entity)) World.Add<IkChains>(Entity);
            StringId id = EngineMemory.Intern(tip);
            Span<IkChain> chains = World.GetBuffer<IkChain>(Entity, IkChains.chainsField);
            int at = 0;
            while (at < chains.Length && chains[at].tip.hash != id.hash) ++at;
            if (at == chains.Length)
            {
                chains = World.ResizeBuffer<IkChain>(Entity, IkChains.chainsField, at + 1);
                chains[at] = new IkChain { tip = id, rotation = Quat.Identity, aim_axis = new Vec3(0, 0, 1), up_axis = new Vec3(0, 1, 0), iterations = 16 };
            }
            ref IkChain c = ref chains[at];
            c.solver = solver;
            c.root = EngineMemory.Intern(root);
            c.position = position;
            c.target = target;
            c.socket = EngineMemory.Intern(socket);
            c.weight = weight;
            c.pole = pole;
        }
        /// <summary>The weight of the chain that ends at a bone; false when there is none.</summary>
        public bool SetIkChainWeight(string tip, float weight)
        {
            if (!World.Has<IkChains>(Entity)) return false;
            StringId id = EngineMemory.Intern(tip);
            foreach (ref IkChain c in World.GetBuffer<IkChain>(Entity, IkChains.chainsField))
                if (c.tip.hash == id.hash) { c.weight = weight; return true; }
            return false;
        }
        /// <summary>Remove the chain that ends at a bone.</summary>
        public void ClearIkChain(string tip)
        {
            if (!World.Has<IkChains>(Entity)) return;
            StringId id = EngineMemory.Intern(tip);
            Span<IkChain> chains = World.GetBuffer<IkChain>(Entity, IkChains.chainsField);
            int n = 0;
            for (int i = 0; i < chains.Length; ++i) if (chains[i].tip.hash != id.hash) chains[n++] = chains[i];
            World.ResizeBuffer<IkChain>(Entity, IkChains.chainsField, n);
        }
        /// <summary>Keep a bone within a cone of swing degrees about its own axis and between two twist angles from its rest; a swing of 0 makes a hinge about the axis (adds RotationLimits).</summary>
        public void SetRotationLimit(string bone, Vec3 axis, float swing, float twistMin, float twistMax)
        {
            if (!World.Has<RotationLimits>(Entity)) World.Add<RotationLimits>(Entity);
            var limit = new RotationLimit { bone = EngineMemory.Intern(bone), axis = axis, swing = swing, twist_min = twistMin, twist_max = twistMax };
            Span<RotationLimit> joints = World.GetBuffer<RotationLimit>(Entity, RotationLimits.jointsField);
            for (int i = 0; i < joints.Length; ++i) if (joints[i].bone.hash == limit.bone.hash) { joints[i] = limit; return; }
            int n = joints.Length;
            World.ResizeBuffer<RotationLimit>(Entity, RotationLimits.jointsField, n + 1)[n] = limit;
        }
        /// <summary>Reach for an entity's InteractionTarget with its own slot, touch it, hold it and let go as it says. False when it has none, or while the slot is busy and interrupt is off (adds Interactions).</summary>
        public bool StartInteraction(EntityRef target, bool interrupt = false)
        {
            var e = (Entity)target;
            return World.Has<InteractionTarget>(e) && StartInteraction(target, World.Read<InteractionTarget>(e).slot, interrupt);
        }
        /// <summary>The same with a slot of the character's choice (adds Interactions).</summary>
        public bool StartInteraction(EntityRef target, IkSlot slot, bool interrupt = false)
        {
            if (!World.Has<InteractionTarget>((Entity)target)) return false;
            if (IsInteracting(slot, out _)) { if (!interrupt) return false; StopInteraction(slot); }
            if (!World.Has<Interactions>(Entity)) World.Add<Interactions>(Entity);
            int n = World.GetBuffer<Interaction>(Entity, Interactions.activeField).Length;
            World.ResizeBuffer<Interaction>(Entity, Interactions.activeField, n + 1)[n] = new Interaction { target = target, slot = slot };
            return true;
        }
        /// <summary>Let go of what a slot reaches for or holds; false when it does neither.</summary>
        public bool StopInteraction(IkSlot slot)
        {
            int i = HeldInteraction(slot);
            if (i < 0) return false;
            ref Interaction x = ref World.GetBuffer<Interaction>(Entity, Interactions.activeField)[i];
            x.stopped = true;
            x.paused = false;
            return true;
        }
        /// <summary>Hold an interaction's time where it is, or go on.</summary>
        public bool PauseInteraction(IkSlot slot, bool paused = true)
        {
            int i = HeldInteraction(slot);
            if (i >= 0) World.GetBuffer<Interaction>(Entity, Interactions.activeField)[i].paused = paused;
            return i >= 0;
        }
        /// <summary>What a slot reaches for or holds now; a release that runs out does not count.</summary>
        public bool IsInteracting(IkSlot slot, out Interaction interaction)
        {
            int i = HeldInteraction(slot);
            interaction = i >= 0 ? World.GetBuffer<Interaction>(Entity, Interactions.activeField)[i] : default;
            return i >= 0;
        }
        private int HeldInteraction(IkSlot slot)
        {
            if (!World.Has<Interactions>(Entity)) return -1;
            Span<Interaction> active = World.GetBuffer<Interaction>(Entity, Interactions.activeField);
            for (int i = 0; i < active.Length; ++i) if (active[i].slot == slot && !active[i].stopped && active[i].phase != InteractionPhase.Release) return i;
            return -1;
        }
        /// <summary>Hold a hand clip at a time on one hand's fingers after full-body IK, weighted by that hand's IK fade with followIk; one grip per hand (adds HandPose).</summary>
        public void SetHandGrip(Hand hand, AssetRef clip, float time, float weight = 1, bool followIk = true)
        {
            if (!World.Has<HandPose>(Entity)) World.Add<HandPose>(Entity);
            var grip = new HandGrip { hand = hand, clip = clip, time = time, weight = weight, follow_ik = followIk };
            Span<HandGrip> grips = World.GetBuffer<HandGrip>(Entity, HandPose.handsField);
            for (int i = 0; i < grips.Length; ++i)
                if (grips[i].hand == hand) { grips[i] = grip; return; }
            int n = grips.Length;
            World.ResizeBuffer<HandGrip>(Entity, HandPose.handsField, n + 1)[n] = grip;
        }
        /// <summary>Remove a hand's grip at once (ClearIkGoal releases a following grip over the IK blend-out instead).</summary>
        public void ClearHandGrip(Hand hand)
        {
            if (!World.Has<HandPose>(Entity)) return;
            Span<HandGrip> grips = World.GetBuffer<HandGrip>(Entity, HandPose.handsField);
            int n = 0;
            for (int i = 0; i < grips.Length; ++i)
                if (grips[i].hand != hand) grips[n++] = grips[i];
            World.ResizeBuffer<HandGrip>(Entity, HandPose.handsField, n);
        }
        /// <summary>Limit rotation from local rest in degrees and set resistance to IK on a humanoid slot (adds FullBodyIk).</summary>
        public void SetIkJoint(string slot, float maxAngle, float stiffness = 0)
        {
            if (!World.Has<FullBodyIk>(Entity)) World.Add<FullBodyIk>(Entity);
            var joint = new IkJoint { slot = EngineMemory.Intern(slot), max_angle = maxAngle, stiffness = stiffness };
            Span<IkJoint> joints = World.GetBuffer<IkJoint>(Entity, FullBodyIk.jointsField);
            for (int i = joints.Length - 1; i >= 0; --i)
                if (joints[i].slot.hash == joint.slot.hash) { joints[i] = joint; return; }
            int n = joints.Length;
            World.ResizeBuffer<IkJoint>(Entity, FullBodyIk.jointsField, n + 1)[n] = joint;
        }
        /// <summary>Overrides a named shape until ClearShapeWeight. Zero overrides the imported default too (adds BlendShapes).</summary>
        public void SetShapeWeight(string name, float weight)
        {
            if (string.IsNullOrEmpty(name) || !float.IsFinite(weight)) return;
            if (!World.Has<BlendShapes>(Entity)) World.Add<BlendShapes>(Entity);
            StringId id = EngineMemory.Intern(name);
            Span<ShapeWeight> values = World.GetBuffer<ShapeWeight>(Entity, BlendShapes.weightsField);
            for (int i = 0; i < values.Length; ++i)
                if (values[i].name.hash == id.hash) { values[i].weight = weight; return; }
            int n = values.Length;
            World.ResizeBuffer<ShapeWeight>(Entity, BlendShapes.weightsField, n + 1)[n] = new ShapeWeight { name = id, weight = weight };
        }
        /// <summary>Reads the gameplay override or current graph weight before presentation.</summary>
        public float GetShapeWeight(string name, float fallback = 0)
        {
            if (!World.Has<BlendShapes>(Entity)) return fallback;
            StringId id = EngineMemory.Intern(name);
            foreach (ShapeWeight v in World.GetBuffer<ShapeWeight>(Entity, BlendShapes.weightsField))
                if (v.name.hash == id.hash) return v.weight;
            foreach (ShapeWeight v in World.GetBuffer<ShapeWeight>(Entity, BlendShapes.animatedField))
                if (v.name.hash == id.hash) return v.weight;
            return fallback;
        }
        public void ClearShapeWeight(string name)
        {
            if (!World.Has<BlendShapes>(Entity)) return;
            StringId id = EngineMemory.Intern(name);
            Span<ShapeWeight> values = World.GetBuffer<ShapeWeight>(Entity, BlendShapes.weightsField);
            for (int i = 0; i < values.Length; ++i)
            {
                if (values[i].name.hash != id.hash) continue;
                values.Slice(i + 1).CopyTo(values.Slice(i));
                World.ResizeBuffer<ShapeWeight>(Entity, BlendShapes.weightsField, values.Length - 1);
                return;
            }
        }
        /// <summary>sets where the warp windows naming the target land the root: position and facing as the mover's Transform names them now, so set WarpMover first (adds MotionWarp)</summary>
        public void SetWarpTarget(string name, Vec3 position, Quat facing)
        {
            if (!World.Has<Components.MotionWarp>(Entity)) World.Add<Components.MotionWarp>(Entity);
            Entity mover = WarpMover;
            bool carried = !World.GetParent(mover.IsNull ? Entity : mover).IsNull;
            var goal = carried ? new Components.WorldPosition { ecef = position, rotation = new Quatd { x = facing.x, y = facing.y, z = facing.z, w = facing.w } } : FloatingOrigins.ToWorld(World, position, facing);
            StringId id = EngineMemory.Intern(name);
            Span<WarpTarget> targets = World.GetBuffer<WarpTarget>(Entity, Components.MotionWarp.targetsField);
            for (int i = 0; i < targets.Length; i++)
            {
                if (targets[i].name.hash != id.hash) continue;
                targets[i].position = goal.ecef;
                targets[i].rotation = goal.rotation;
                targets[i].active = true;
                return;
            }
            int n = targets.Length;
            Span<WarpTarget> grown = World.ResizeBuffer<WarpTarget>(Entity, Components.MotionWarp.targetsField, n + 1);
            grown[n] = new WarpTarget { name = id, position = goal.ecef, rotation = goal.rotation, active = true, result = WarpResult.None, clip = -1, window = -1, scale = Vec3.One };
        }
        /// <summary>windows naming the target play their root motion unwarped until SetWarpTarget sets it again</summary>
        public void ClearWarpTarget(string name)
        {
            if (!World.Has<Components.MotionWarp>(Entity)) return;
            StringId id = EngineMemory.Intern(name);
            Span<WarpTarget> targets = World.GetBuffer<WarpTarget>(Entity, Components.MotionWarp.targetsField);
            for (int i = 0; i < targets.Length; i++) if (targets[i].name.hash == id.hash) targets[i].active = false;
        }
        /// <summary>what the last window naming the target did: Warping, Landed, Interrupted or a refusal (None before any)</summary>
        public WarpResult GetWarpResult(string name) => TryGetWarpTarget(name, out WarpTarget t) ? t.result : WarpResult.None;
        /// <summary>the target with what its window did: a refusal's axis and the scale, metres or degrees it needed</summary>
        public bool TryGetWarpTarget(string name, out WarpTarget target)
        {
            target = default;
            if (!World.Has<Components.MotionWarp>(Entity)) return false;
            StringId id = EngineMemory.Intern(name);
            Span<WarpTarget> targets = World.GetBuffer<WarpTarget>(Entity, Components.MotionWarp.targetsField);
            for (int i = 0; i < targets.Length; i++) if (targets[i].name.hash == id.hash) { target = targets[i]; return true; }
            return false;
        }
        /// <summary>the entity the warped root motion moves (Expose: the capsule); none: the animator's own (adds MotionWarp)</summary>
        public EntityRef WarpMover
        {
            get => World.Has<Components.MotionWarp>(Entity) ? World.Read<Components.MotionWarp>(Entity).mover : default;
            set { if (!World.Has<Components.MotionWarp>(Entity)) World.Add<Components.MotionWarp>(Entity); World.Get<Components.MotionWarp>(Entity).mover = value; }
        }
        /// <summary>off: every warp window plays its root motion unwarped; on adds MotionWarp</summary>
        public bool MotionWarping
        {
            get => World.Has<Components.MotionWarp>(Entity) && World.Read<Components.MotionWarp>(Entity).enabled;
            set { if (!World.Has<Components.MotionWarp>(Entity)) { if (!value) return; World.Add<Components.MotionWarp>(Entity); } World.Get<Components.MotionWarp>(Entity).enabled = value; }
        }
        /// <summary>Adds MotionMatcher when enabled. The clip graph keeps playing until the pose table is ready. Pose search then blends into layer 0 under the upper layers.</summary>
        public bool MotionMatching
        {
            get => World.Has<Components.MotionMatcher>(Entity) && World.Read<Components.MotionMatcher>(Entity).enabled;
            set { if (!World.Has<Components.MotionMatcher>(Entity)) { if (!value) return; World.Add<Components.MotionMatcher>(Entity); } World.Get<Components.MotionMatcher>(Entity).enabled = value; }
        }
        /// <summary>sets the desired future trajectory samples in character-local XZ space (adds MotionMatcher)</summary>
        public void SetMotionMatchTrajectory(ReadOnlySpan<TrajectoryPoint> points)
        {
            if (!World.Has<Components.MotionMatcher>(Entity)) World.Add<Components.MotionMatcher>(Entity);
            int n = Math.Min(points.Length, 4);
            Span<TrajectoryPoint> dst = World.ResizeBuffer<TrajectoryPoint>(Entity, Components.MotionMatcher.trajectoryField, n);
            for (int i = 0; i < n; i++) dst[i] = points[i];
        }
        /// <summary>chooser bitmask filtering which clips in the pose database may be matched (adds MotionMatcher)</summary>
        public uint MotionMatchTagMask
        {
            get => World.Has<Components.MotionMatcher>(Entity) ? World.Read<Components.MotionMatcher>(Entity).tag_mask : 0xFFFFFFFFu;
            set { if (!World.Has<Components.MotionMatcher>(Entity)) World.Add<Components.MotionMatcher>(Entity); World.Get<Components.MotionMatcher>(Entity).tag_mask = value; }
        }
        /// <summary>selected clip index in the active pose database, or -1 before the first match</summary>
        public int MotionMatchClipIndex => World.Has<Components.MotionMatchState>(Entity) ? World.Read<Components.MotionMatchState>(Entity).clip_index : -1;
        /// <summary>cost of the last winning pose match</summary>
        public float MotionMatchLastCost => World.Has<Components.MotionMatchState>(Entity) ? World.Read<Components.MotionMatchState>(Entity).last_cost : 0f;
        /// <summary>foot plant bits from the matched database frame (bit 0 left, bit 1 right)</summary>
        public byte MotionMatchFootContacts => World.Has<Components.MotionMatchState>(Entity) ? World.Read<Components.MotionMatchState>(Entity).foot_contacts : (byte)0;
        /// <summary>how many of this figure's last seconds a play in the editor keeps for the Animation Rewind window (1 to 300, adds AnimationWatch); 0: no mark of its own. A built game keeps nothing</summary>
        public float WatchSeconds
        {
            get => World.Has<Components.AnimationWatch>(Entity) && World.Read<Components.AnimationWatch>(Entity).enabled ? World.Read<Components.AnimationWatch>(Entity).seconds : 0f;
            set
            {
                if (!World.Has<Components.AnimationWatch>(Entity)) { if (!(value > 0)) return; World.Add<Components.AnimationWatch>(Entity); }
                ref Components.AnimationWatch watch = ref World.Get<Components.AnimationWatch>(Entity);
                watch.enabled = value > 0;
                if (value > 0) watch.seconds = Math.Clamp(value, 1f, 300f);
            }
        }
        public void CrossFadeInFixedTime(int stateHash, float seconds, int layer = -1, float normalizedOffset = 0) => Play(null, stateHash, layer, normalizedOffset, seconds, true);

        StateInfo State(int layer, bool next)
        {
            uint* h = stackalloc uint[4];
            float* v = stackalloc float[3];
            int ok = Engine.Api->anim_state(World.Checked, Entity.Id, layer, next ? 1 : 0, h, v);
            double time = Engine.Api->anim_state_time(World.Checked, Entity.Id, layer, next ? 1 : 0);
            return new StateInfo(h[0], h[1], h[2], h[3] != 0, time, v[1], v[2], ok != 0);
        }
        public StateInfo GetCurrentStateInfo(int layer) => State(layer, false);
        public StateInfo GetNextStateInfo(int layer) => State(layer, true);
        public bool IsInTransition(int layer) => Engine.Api->anim_in_transition(World.Checked, Entity.Id, layer) != 0;

        public int GetLayerIndex(string name)
        {
            int n = Encoding.UTF8.GetByteCount(name);
            Span<byte> b = n <= 256 ? stackalloc byte[n] : new byte[n];
            Encoding.UTF8.GetBytes(name, b);
            fixed (byte* p = b) return Engine.Api->anim_layer(World.Checked, Entity.Id, p, (uint)n);
        }
        public float GetLayerWeight(int layer) => Engine.Api->anim_layer_weight(World.Checked, Entity.Id, layer, -1);
        public void SetLayerWeight(int layer, float weight) => Engine.Api->anim_layer_weight(World.Checked, Entity.Id, layer, MathF.Max(0, weight));
        /// <summary>false while the layer is switched off: it stands still, fires no event, shows nothing and keeps its weight. The base layer is always on.</summary>
        public bool IsLayerEnabled(int layer) => Engine.Api->anim_layer_enabled(World.Checked, Entity.Id, layer, -1) != 0;
        /// <summary>switches a layer on or off; it goes on from where it stood</summary>
        public void SetLayerEnabled(int layer, bool enabled) => Engine.Api->anim_layer_enabled(World.Checked, Entity.Id, layer, enabled ? 1 : 0);
        public int LayerCount { get { uint* c = stackalloc uint[3]; return Engine.Api->anim_counts(World.Checked, Entity.Id, c) != 0 ? (int)c[1] : 0; } }
        public int ParameterCount { get { uint* c = stackalloc uint[3]; return Engine.Api->anim_counts(World.Checked, Entity.Id, c) != 0 ? (int)c[0] : 0; } }

        /// <summary>the parameter's name and type value (1 float, 3 int, 4 bool, 9 trigger)</summary>
        public (string Name, int Type) GetParameter(int index)
        {
            uint type = 0;
            byte* data = null;
            uint n = Engine.Api->anim_parameter_info_snapshot(World.Checked, Entity.Id, index, &type, &data);
            return (NativeText.Take(data, n), (int)type);
        }

        public void Rebind() => Engine.Api->anim_reset(World.Checked, Entity.Id);
        public void Update(float seconds) => Engine.Api->anim_step(World.Checked, Entity.Id, seconds);

        /// <summary>a bone's world matrix in the last pose, where the character is drawn (below a CharacterMotor lower by its skin), its body's place while physics moves the bone (skeletons without bone entities; with them read the bone entity's Transform)</summary>
        public bool TryGetBone(string name, out Mat4 world)
        {
            world = Mat4.Identity;
            int n = Encoding.UTF8.GetByteCount(name);
            Span<byte> b = n <= 256 ? stackalloc byte[n] : new byte[n];
            Encoding.UTF8.GetBytes(name, b);
            float* m = stackalloc float[16];
            int ok;
            fixed (byte* p = b) ok = Engine.Api->anim_bone(World.Checked, Entity.Id, p, (uint)n, m);
            if (ok == 0) return false;
            for (int c = 0; c < 4; ++c) for (int r = 0; r < 4; ++r) world[r, c] = m[c * 4 + r];
            return true;
        }

        /// <summary>the events of the last tick: the clips' and those of the parts of movement modifiers and states</summary>
        public ClipEvent[] Events
        {
            get
            {
                if (!World.Has<AnimationEvents>(Entity)) return Array.Empty<ClipEvent>();
                var ev = World.GetBuffer<AnimationEventRecord>(Entity, new FieldRef(AnimationEvents.TypeHash, 0));
                var outEvents = new ClipEvent[ev.Length];
                for (int i = 0; i < ev.Length; ++i)
                {
                    var e = ev[i];
                    outEvents[i] = new ClipEvent(EngineMemory.Text(e.name) ?? "", e.float_value, e.int_value, EngineMemory.Text(e.string_value) ?? "", e.layer, e.state, e.time, e.weight, e.kind);
                }
                return outEvents;
            }
        }
    }

    /// <summary>a warp target a traversal placed: the name of the clip's warp window, position and facing in the world</summary>
    public readonly struct TraversalPoint
    {
        public readonly string Name;
        public readonly Vec3 Position;
        public readonly Quat Rotation;
        public TraversalPoint(string name, Vec3 position, Quat rotation) { Name = name; Position = position; Rotation = rotation; }
    }

    /// <summary>what a traversal query measured and decided (manual 32)</summary>
    public sealed class TraversalFind
    {
        public TraversalAction Action;
        public TraversalRefusal Refusal;
        public Entity Obstacle, Body;
        public ulong StableId;
        public Vec3 Edge, TopNormal, Landing, FacePoint, FaceNormal, Direction;
        public float Height, Depth, Clearance, FaceDistance;
        public bool LandingFound;
        /// <summary>OutOfReach: the warp's axis (0 x, 1 y, 2 z, 3 turn) and what it asked</summary>
        public int Axis;
        public float Asked;
        public TraversalPoint[] Targets = Array.Empty<TraversalPoint>();
    }

    /// <summary>step, vault and mantle onto what lies ahead of a character (manual 32); the settings are the Traversal component</summary>
    public static unsafe class Traversal
    {
        static bool Query(World world, Entity entity, Vec3 forward, bool start, out TraversalFind find)
        {
            find = new TraversalFind();
            ulong* ids = stackalloc ulong[7];
            float* v = stackalloc float[54];
            float* f = stackalloc float[3] { forward.x, forward.y, forward.z };
            int r = Engine.Api->anim_traversal_find(world.Checked, entity.Id, f, start ? 1 : 0, ids, v);
            if (r < 0) { find.Refusal = TraversalRefusal.Disabled; return false; }
            find.Action = (TraversalAction)(r & 0xFF);
            find.Refusal = (TraversalRefusal)((r >> 8) & 0xFF);
            find.Obstacle = new Entity(ids[0]);
            find.Body = new Entity(ids[1]);
            find.StableId = ids[2];
            Vec3 At(int i) => new Vec3(v[i], v[i + 1], v[i + 2]);
            find.Edge = At(0); find.TopNormal = At(3); find.Landing = At(6); find.FacePoint = At(9); find.FaceNormal = At(12); find.Direction = At(15);
            find.Height = v[18]; find.Depth = v[19]; find.Clearance = v[20]; find.FaceDistance = v[21];
            find.LandingFound = v[22] != 0; find.Axis = (int)v[23]; find.Asked = v[24];
            int n = (int)v[25];
            find.Targets = new TraversalPoint[n];
            for (int i = 0; i < n; ++i)
            {
                float* t = v + 26 + 7 * i;
                find.Targets[i] = new TraversalPoint(EngineMemory.Text(new StringId { hash = ids[3 + i] }) ?? "", new Vec3(t[0], t[1], t[2]), new Quat(t[3], t[4], t[5], t[6]));
            }
            return find.Action != TraversalAction.None;
        }
        /// <summary>what the character could do looking along forward: true with the action and its targets, false with the refusal</summary>
        public static bool TryFind(World world, Entity entity, Vec3 forward, out TraversalFind find) => Query(world, entity, forward, false, out find);
        /// <summary>finds and starts the action: the clip plays, root motion moves the capsule and the CharacterMotor waits for the landing</summary>
        public static bool TryStart(World world, Entity entity, Vec3 forward, out TraversalFind find) => Query(world, entity, forward, true, out find);
        /// <summary>ends a running action: the capsule goes back to its CharacterMotor where it is; false when none runs</summary>
        public static bool Cancel(World world, Entity entity) => Engine.Api->anim_traversal_cancel(world.Checked, entity.Id) != 0;
        /// <summary>true while an action moves the capsule</summary>
        public static bool IsActive(World world, Entity entity) => world.Has<TraversalState>(entity) && world.Read<TraversalState>(entity).active;
        /// <summary>the last tick's events: Started, Landed, Refused, Cancelled, Finished</summary>
        public static TraversalEvent[] Events(World world, Entity entity)
        {
            uint n = Engine.Api->anim_traversal_events(world.Checked, entity.Id, null, 0);
            if (n == 0) return Array.Empty<TraversalEvent>();
            uint* w = stackalloc uint[(int)(3 * n)];
            n = System.Math.Min(n, Engine.Api->anim_traversal_events(world.Checked, entity.Id, w, n));
            var outEvents = new TraversalEvent[n];
            for (int i = 0; i < n; ++i) outEvents[i] = new TraversalEvent { kind = (TraversalEventKind)w[3 * i], action = (TraversalAction)w[3 * i + 1], refusal = (TraversalRefusal)w[3 * i + 2] };
            return outEvents;
        }
    }

    /// <summary>the start or the end of a part of a movement modifier or a state, as this machine shows it</summary>
    public readonly struct MovementSignal
    {
        /// <summary>it may be gone</summary>
        public readonly Entity Figure;
        public readonly string Name;
        public readonly float Value, Weight;
        /// <summary>true for a start, false for an end</summary>
        public readonly bool Begins;
        internal MovementSignal(Entity figure, string name, float value, float weight, bool begins) { Figure = figure; Name = name; Value = value; Weight = weight; Begins = begins; }
    }

    /// <summary>the movement modifiers on a figure: a limp, tired arms, a load on the back, over whatever its graph plays (manual 32, "Let a wounded leg limp")</summary>
    public readonly unsafe struct Movement
    {
        readonly World world;
        readonly Entity figure;
        Movement(World world, Entity figure) { this.world = world; this.figure = figure; }
        public static Movement Of(World world, Entity figure) => new(world, figure);
        /// <summary>puts a modifier on: it comes in over its own time. On again, it does what its file says under "again". False when the figure is gone, the asset does not load or 16 lie on the figure.</summary>
        public bool Put(AssetRef modifier, float strength = 1, float direction = 0, uint seed = 0)
        {
            float* values = stackalloc float[2] { strength, direction };
            return Engine.Api->move_put(world.Checked, figure.Id, modifier.id, values, seed) != 0;
        }
        /// <summary>A reaction: a modifier with the way of a force in the world, as a blow gives it. It throws, bends or staggers the figure by its strength and ends by itself. A way of zero length goes against the figure's facing. Call it in the simulation, on the server for what everybody sees (manual 32, "Let a blast throw a figure back").</summary>
        public bool React(AssetRef modifier, Vec3 way, float strength = 1, uint seed = 0) => React(modifier, way, strength, seed, 0);
        /// <summary>the same away from a place in the world, a blast's; nearer than 5 cm it goes against the figure's facing</summary>
        public bool ReactFrom(AssetRef modifier, Vec3 place, float strength = 1, uint seed = 0) => React(modifier, place, strength, seed, 1);
        bool React(AssetRef modifier, Vec3 at, float strength, uint seed, int from)
        {
            float* values = stackalloc float[4] { at.x, at.y, at.z, strength };
            return Engine.Api->move_react(world.Checked, figure.Id, modifier.id, values, from, seed) != 0;
        }
        /// <summary>Ends the reactions on the figure for a dodge or a roll, and its player has it back in the next tick. False while one of them does not allow it yet; true also when there is none.</summary>
        public bool BreakOff() => Engine.Api->move_break_off(world.Checked, figure.Id) != 0;
        /// <summary>a new strength from 0 to 1; false when the modifier is not on, or a component field holds its strength</summary>
        public bool SetStrength(AssetRef modifier, float strength) => Engine.Api->move_strength(world.Checked, figure.Id, modifier.id, strength) != 0;
        /// <summary>takes it off: it goes out over its own time; false when it is not on</summary>
        public bool Take(AssetRef modifier) => Engine.Api->move_take(world.Checked, figure.Id, modifier.id) != 0;
        /// <summary>how strongly it works now, 0 to 1, with how far it has come in; 0 when it is not on</summary>
        public float Strength(AssetRef modifier) => System.Math.Max(0, Engine.Api->move_share(world.Checked, figure.Id, modifier.id));
        /// <summary>The signals of starts and ends since the number in after, which goes on to the last one: for sounds, effects and the interface. Every start comes once and has its end, whatever a correction or a load takes back. Keep the number, 0 at first, and ask once a frame: a signal stays for a second of ticks. A system of the simulation is refused: it reads Animator.Events.</summary>
        public static MovementSignal[] Signals(World world, ref ulong after)
        {
            Dispatch.RefuseInSimulation("Movement.Signals", "Animator.Events");
            fixed (ulong* last = &after)
            {
                uint n = Engine.Api->move_signals(world.Checked, last, null, null, 0);
                if (n == 0) return Array.Empty<MovementSignal>();
                var names = new ulong[2 * n];
                var values = new float[3 * n];
                fixed (ulong* id = names)
                fixed (float* v = values)
                    if (Engine.Api->move_signals(world.Checked, last, id, v, n) != n) return Array.Empty<MovementSignal>();
                var signals = new MovementSignal[n];
                for (int i = 0; i < n; ++i)
                    signals[i] = new MovementSignal(new Entity(names[2 * i]), EngineMemory.Text(new StringId { hash = names[2 * i + 1] }) ?? "", values[3 * i], values[3 * i + 1], values[3 * i + 2] != 0);
                return signals;
            }
        }
        /// <summary>true while the modifier lies on the figure, also while it goes out</summary>
        public bool Has(AssetRef modifier) => Engine.Api->move_share(world.Checked, figure.Id, modifier.id) >= 0;
    }

    public static class Animators
    {
        public static Animator Of(World world, Entity entity) => new(world, entity);
        /// <summary>the component's own switch, the entity stays as it is</summary>
        public static void SetEnabled(World world, Entity entity, bool enabled) { if (world.Has<Components.Animator>(entity)) world.Get<Components.Animator>(entity).enabled = enabled; }
        public static bool IsEnabled(World world, Entity entity) => world.Has<Components.Animator>(entity) && world.Read<Components.Animator>(entity).enabled;
    }
}
