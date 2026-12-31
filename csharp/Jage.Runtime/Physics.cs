// source: own, manual 35 "C#"
using System;
using System.Collections.Generic;
using System.Globalization;
using System.Runtime.InteropServices;
using System.Text.Json;
using Jage.Components;
using Jage.Native;

namespace Jage
{
    /// <summary>Physics from C# (chapter 35): forces at points, body state, ray, sweep and overlap queries, character moves and motor steps, contact events. Bodies are the RigidBody and Collider components; a simulation steps them every base step.</summary>
    public static unsafe partial class Physics
    {
        private static Vec3? _gravity;

        /// <summary>the gravity the default world steps with: its PhysicsSettings', else the project's (settings.physics.gravity); without a default world the value set last, else the project's.</summary>
        public static Vec3 Gravity
        {
            get => WorldSims.HasDefault ? GravityOf(World.Default) : _gravity ?? GravityOf(default);
            set
            {
                _gravity = value;
                if (WorldSims.HasDefault) Settings(World.Default).gravity = value;
            }
        }

        /// <summary>The gravity a world steps with: its PhysicsSettings', else the project's (settings.physics.gravity).</summary>
        public static Vec3 GravityOf(World world)
        {
            if (!Engine.Attached) return new Vec3(0, -9.81f, 0);
            float* g = stackalloc float[3];
            Engine.Api->physics_gravity(world.IsValid ? world.Checked : null, g);
            return new Vec3(g[0], g[1], g[2]);
        }

        /// <summary>The world's PhysicsSettings, created on the first call with the project's gravity.</summary>
        public static ref PhysicsSettings Settings(World world)
        {
            if (!world.TryGetSingletonEntity<PhysicsSettings>(out var e))
            {
                Vec3 gravity = GravityOf(world);
                e = world.Create<PhysicsSettings>();
                world.Get<PhysicsSettings>(e).gravity = gravity;
            }
            return ref world.Get<PhysicsSettings>(e);
        }

        public static bool AddForce(World world, Entity body, Vec3 force, ForceMode mode = ForceMode.Force) => Force(world, body, 0, mode, force, default);
        public static bool AddForceAtPosition(World world, Entity body, Vec3 force, Vec3 point, ForceMode mode = ForceMode.Force) => Force(world, body, 1, mode, force, point);
        public static bool AddForceAtWorldPosition(World world, Entity body, Vec3 force, Vec3d point, ForceMode mode = ForceMode.Force)
        {
            if (!Engine.Attached) return false;
            float* f = stackalloc float[3] { force.x, force.y, force.z };
            double* p = stackalloc double[3] { point.x, point.y, point.z };
            return Engine.Api->physics_force_at_world(world.Checked, body.Id, (uint)mode, f, p) != 0;
        }
        public static bool AddTorque(World world, Entity body, Vec3 torque, ForceMode mode = ForceMode.Force) => Force(world, body, 2, mode, torque, default);

        private static bool Force(World world, Entity body, uint kind, ForceMode mode, Vec3 v, Vec3 p)
        {
            if (!Engine.Attached) return false;
            float* vector = stackalloc float[3] { v.x, v.y, v.z };
            float* point = stackalloc float[3] { p.x, p.y, p.z };
            return Engine.Api->physics_force(world.Checked, body.Id, kind, (uint)mode, vector, point) != 0;
        }

        public readonly record struct BodyState(MotionType Motion, float Mass, Vec3 CenterOfMass, Vec3 Position, Quat Rotation, Vec3 LinearVelocity, Vec3 AngularVelocity, Vec3 Inertia, bool Sleeping);

        /// <summary>The simulated body of an entity with a RigidBody or a Collider; false before the first sync or step.</summary>
        public static bool TryGetState(World world, Entity body, out BodyState state)
        {
            state = default;
            if (!Engine.Attached) return false;
            float* o = stackalloc float[22];
            if (Engine.Api->physics_state(world.Checked, body.Id, o) == 0) return false;
            state = new BodyState((MotionType)(int)o[0], o[1], new Vec3(o[2], o[3], o[4]), new Vec3(o[5], o[6], o[7]), new Quat(o[8], o[9], o[10], o[11]),
                                  new Vec3(o[12], o[13], o[14]), new Vec3(o[15], o[16], o[17]), new Vec3(o[18], o[19], o[20]), o[21] != 0);
            return true;
        }

        /// <summary>Where a joint stands (Hinge: degrees; Slider and Distance: metres; else 0) and the force in N and torque in N m it carried in the last step.</summary>
        public readonly record struct JointState(float Position, float Force, float Torque);

        /// <summary>The state of an entity's Joint; false while it is not in the simulation: before the first step, disabled, broken or without its bodies.</summary>
        public static bool TryGetJointState(World world, Entity joint, out JointState state)
        {
            state = default;
            if (!Engine.Attached) return false;
            float* o = stackalloc float[3];
            if (Engine.Api->physics_joint_state(world.Checked, joint.Id, o) == 0) return false;
            state = new JointState(o[0], o[1], o[2]);
            return true;
        }

        /// <summary>The velocity of the body's material at a world point.</summary>
        public static Vec3 VelocityAt(World world, Entity body, Vec3 point)
        {
            if (!Engine.Attached) return default;
            float* p = stackalloc float[3] { point.x, point.y, point.z };
            float* o = stackalloc float[3];
            Engine.Api->physics_velocity_at(world.Checked, body.Id, p, o);
            return new Vec3(o[0], o[1], o[2]);
        }

        // The velocity of the body's material at a double world point.
        public static Vec3 VelocityAtWorld(World world, Entity body, Vec3d point)
        {
            if (!Engine.Attached) return default;
            double* p = stackalloc double[3] { point.x, point.y, point.z };
            float* o = stackalloc float[3];
            Engine.Api->physics_velocity_at_world(world.Checked, body.Id, p, o);
            return new Vec3(o[0], o[1], o[2]);
        }

        public readonly record struct HitWorld(Entity Collider, Entity Body, double Distance, Vec3d Point, Vec3 Normal);

        public static bool RaycastWorld(World world, Vec3d origin, Vec3 direction, double maxDistance, out HitWorld hit, uint layers = 0xFFFF, QueryFlags flags = QueryFlags.Default, Entity ignore = default)
        {
            hit = default;
            if (!Engine.Attached) return false;
            double* o = stackalloc double[3] { origin.x, origin.y, origin.z };
            float* d = stackalloc float[3] { direction.x, direction.y, direction.z };
            ulong* e = stackalloc ulong[2];
            double* pd = stackalloc double[4];
            float* n = stackalloc float[3];
            if (Engine.Api->physics_raycast_world(world.Checked, o, d, maxDistance, layers, (uint)flags, ignore.Id, e, pd, n) == 0) return false;
            hit = new HitWorld(new Entity(e[0]), new Entity(e[1]), pd[0], new Vec3d(pd[1], pd[2], pd[3]), new Vec3(n[0], n[1], n[2]));
            return true;
        }

        public static bool SweepWorld(World world, QueryShape shape, Vec3 size, Quat rotation, Vec3d origin, Vec3 direction, double maxDistance, out HitWorld hit, uint layers = 0xFFFF, QueryFlags flags = QueryFlags.Default, Entity ignore = default)
        {
            hit = default;
            if (!Engine.Attached) return false;
            float* s = stackalloc float[3] { size.x, size.y, size.z };
            float* r = stackalloc float[4] { rotation.x, rotation.y, rotation.z, rotation.w };
            double* o = stackalloc double[3] { origin.x, origin.y, origin.z };
            float* d = stackalloc float[3] { direction.x, direction.y, direction.z };
            ulong* e = stackalloc ulong[2];
            double* pd = stackalloc double[4];
            float* n = stackalloc float[3];
            if (Engine.Api->physics_sweep_world(world.Checked, (uint)shape, s, r, o, d, maxDistance, layers, (uint)flags, ignore.Id, e, pd, n) == 0) return false;
            hit = new HitWorld(new Entity(e[0]), new Entity(e[1]), pd[0], new Vec3d(pd[1], pd[2], pd[3]), new Vec3(n[0], n[1], n[2]));
            return true;
        }

        public static List<Entity> OverlapWorld(World world, QueryShape shape, Vec3 size, Quat rotation, Vec3d center, uint layers = 0xFFFF, QueryFlags flags = QueryFlags.Default, Entity ignore = default)
        {
            var list = new List<Entity>();
            if (!Engine.Attached) return list;
            float* s = stackalloc float[3] { size.x, size.y, size.z };
            float* r = stackalloc float[4] { rotation.x, rotation.y, rotation.z, rotation.w };
            double* c = stackalloc double[3] { center.x, center.y, center.z };
            void* data = null;
            uint n = Engine.Api->physics_overlap_world_snapshot(world.Checked, (uint)shape, s, r, c, layers, (uint)flags, ignore.Id, &data);
            foreach (ulong id in NativeData.Take<ulong>(data, n)) list.Add(new Entity(id));
            return list;
        }

        /// <summary>Which bodies a query sees; the default is every non-trigger collider.</summary>
        [Flags]
        public enum QueryFlags : uint { Statics = 1, Kinematics = 2, Dynamics = 4, Triggers = 8, Plane2D = 16, Default = Statics | Kinematics | Dynamics, All = 15 }

        public enum QueryShape : uint { Sphere, Box, Capsule }

        [StructLayout(LayoutKind.Explicit, Size = 64)]
        public readonly record struct Hit(
            [field: FieldOffset(0)] Entity Collider,
            [field: FieldOffset(8)] Entity Body,
            [field: FieldOffset(16)] float Distance,
            [field: FieldOffset(20)] Vec3 Point,
            [field: FieldOffset(32)] Vec3 Normal)
        {
            [field: FieldOffset(48)] public ulong StableId { get; init; }
            [field: FieldOffset(56)] public uint Chunk { get; init; } = uint.MaxValue;
        }

        public enum Shape2D { Box, Circle, Capsule }

        private static Vec3 XY(Vec2 v) => new(v.x, v.y, 0);
        private static Vec3 Size2D(Shape2D kind, Vec2 size) => new(size.x, kind == Shape2D.Circle ? size.x : size.y, 1);
        private static QueryShape Query2D(Shape2D kind) => kind == Shape2D.Circle ? QueryShape.Sphere : kind == Shape2D.Capsule ? QueryShape.Capsule : QueryShape.Box;

        /// <summary>Set the XY shape on an existing collider without changing its material or filtering.</summary>
        public static void SetCollider2D(ref Collider collider, Shape2D kind, Vec2 size, Vec2 center = default)
        {
            collider.shape = kind == Shape2D.Circle ? ShapeKind.Sphere : kind == Shape2D.Capsule ? ShapeKind.Capsule : ShapeKind.Box;
            collider.size = Size2D(kind, size);
            collider.center = XY(center);
        }

        public static bool Raycast2D(World world, Vec2 origin, Vec2 direction, float distance, out Hit hit, uint layers = 0xFFFF, QueryFlags flags = QueryFlags.Default, Entity ignore = default)
            => Raycast(world, XY(origin), XY(direction), distance, out hit, layers, flags | QueryFlags.Plane2D, ignore);

        public static bool Sweep2D(World world, Shape2D kind, Vec2 size, Vec2 origin, Vec2 direction, float distance, out Hit hit, uint layers = 0xFFFF, QueryFlags flags = QueryFlags.Default, Entity ignore = default)
            => Sweep(world, Query2D(kind), Size2D(kind, size), Quat.Identity, XY(origin), XY(direction), distance, out hit, layers, flags | QueryFlags.Plane2D, ignore);

        public static uint Overlap2D(World world, Shape2D kind, Vec2 size, Vec2 center, Span<Hit> hits, uint layers = 0xFFFF, QueryFlags flags = QueryFlags.Default, Entity ignore = default)
            => Overlap(world, Query2D(kind), Size2D(kind, size), Quat.Identity, XY(center), hits, layers, flags | QueryFlags.Plane2D, ignore);

        public static bool Raycast(World world, Vec3 origin, Vec3 direction, float maxDistance, out Hit hit, uint layers = 0xFFFF, QueryFlags flags = QueryFlags.Default, Entity ignore = default)
            => Raycast(world, new RayQuery(origin, direction, maxDistance, LegacyFilter(layers, flags, ignore)), out hit);

        public static bool Sweep(World world, QueryShape shape, Vec3 size, Quat rotation, Vec3 origin, Vec3 direction, float maxDistance, out Hit hit, uint layers = 0xFFFF, QueryFlags flags = QueryFlags.Default, Entity ignore = default)
            => Sweep(world, new ShapeQuery(shape, size, rotation, origin, direction, maxDistance, LegacyFilter(layers, flags, ignore)), out hit);

        private static QueryFilter LegacyFilter(uint layers, QueryFlags flags, Entity ignore) => new(layers, flags, ignore);

        public static bool SphereCast(World world, Vec3 origin, float radius, Vec3 direction, float maxDistance, out Hit hit, uint layers = 0xFFFF, QueryFlags flags = QueryFlags.Default, Entity ignore = default)
            => Sweep(world, QueryShape.Sphere, new Vec3(2 * radius, 2 * radius, 2 * radius), Quat.Identity, origin, direction, maxDistance, out hit, layers, flags, ignore);

        /// <summary>The collider entities a shape overlaps, in id order.</summary>
        public static List<Entity> Overlap(World world, QueryShape shape, Vec3 size, Quat rotation, Vec3 center, uint layers = 0xFFFF, QueryFlags flags = QueryFlags.Default, Entity ignore = default)
        {
            var list = new List<Entity>();
            if (!Engine.Attached) return list;
            float* s = stackalloc float[3] { size.x, size.y, size.z };
            float* r = stackalloc float[4] { rotation.x, rotation.y, rotation.z, rotation.w };
            float* c = stackalloc float[3] { center.x, center.y, center.z };
            void* data = null;
            uint n = Engine.Api->physics_overlap_snapshot(world.Checked, (uint)shape, s, r, c, layers, (uint)flags, ignore.Id, &data);
            foreach (ulong id in NativeData.Take<ulong>(data, n)) list.Add(new Entity(id));
            return list;
        }

        public static List<Entity> OverlapSphere(World world, Vec3 center, float radius, uint layers = 0xFFFF, QueryFlags flags = QueryFlags.Default)
            => Overlap(world, QueryShape.Sphere, new Vec3(2 * radius, 2 * radius, 2 * radius), Quat.Identity, center, layers, flags);

        /// <summary>A capsule character's move settings; position is the capsule's lowest point.</summary>
        public struct MoveSettings
        {
            public float Radius, Height, MaxSlope, StepHeight, GroundSnap, Skin;
            public bool StaticsOnly;
            public Entity Ignore;
            public MoveSettings() { Radius = 0.4f; Height = 1.8f; MaxSlope = 50; StepHeight = 0.35f; GroundSnap = 0.25f; Skin = 0.01f; StaticsOnly = false; Ignore = default; }
        }

        /// <summary>Pinched: caught between opposing colliders it does not fit between; it kept its footing on PinchFloor and overlaps PinchBody by PinchDepth metres (manual 35, "Characters").</summary>
        public readonly record struct MoveResult(Vec3 Position, bool Grounded, bool Stepped, Vec3 GroundNormal, Vec3 GroundVelocity, Entity Ground, bool Pinched = false, Entity PinchFloor = default, Entity PinchBody = default, float PinchDepth = 0);

        /// <summary>Moves a capsule by a displacement: slides along walls, climbs steps and walkable slopes, snaps to the ground below.</summary>
        public static MoveResult Move(World world, Vec3 position, Vec3 displacement, in MoveSettings settings)
        {
            if (!Engine.Attached) return new MoveResult(position + displacement, false, false, default, default, Entity.Null);
            float* i = stackalloc float[12] { position.x, position.y, position.z, displacement.x, displacement.y, displacement.z, settings.Radius, settings.Height, settings.MaxSlope, settings.StepHeight, settings.GroundSnap, settings.Skin };
            float* o = stackalloc float[10];
            ulong* b = stackalloc ulong[3];
            uint r = Engine.Api->physics_move_pinch(world.Checked, i, settings.StaticsOnly ? 1u : 0u, settings.Ignore.Id, o, b);
            return new MoveResult(new Vec3(o[0], o[1], o[2]), (r & 1) != 0, (r & 2) != 0, new Vec3(o[3], o[4], o[5]), new Vec3(o[6], o[7], o[8]), new Entity(b[0]), (r & 4) != 0, new Entity(b[1]), new Entity(b[2]), o[9]);
        }

        /// <summary>A stick's sideways axis, right positive, as MotorInput.x and CharacterCommand.x take it for a camera behind the character.</summary>
        public static float StickX(float right) => -Maths.Clamp(right, -1f, 1f);

        /// <summary>One step of an entity's CharacterMotor: reads the input, writes its Transform and state.</summary>
        public static bool MotorStep(World world, Entity character, in MotorInput input, float dt)
        {
            if (!Engine.Attached) return false;
            float* i = stackalloc float[6] { input.x, input.y, input.yaw, input.speed_bonus, input.jump_bonus, input.turn_side };
            return Engine.Api->physics_motor_step_turn(world.Checked, character.Id, i, (uint)input.gait, input.jump ? 1 : 0, dt) != 0;
        }

        /// <summary>One step of an entity's FollowCamera (a world stepped by hand; every Simulation steps its cameras itself).</summary>
        public static bool FollowStep(World world, Entity camera, float dt) => Engine.Attached && Engine.Api->physics_follow_step(world.Checked, camera.Id, dt) != 0;

        public enum EventKind { CollisionEnter, CollisionExit, TriggerEnter, TriggerExit, JointBreak }

        /// <summary>A contact event: for collisions a and b in id order with the normal from a to b; for triggers a is the trigger; for a JointBreak a is the joint, b its second body (none: the world), Point its anchor and Speed the force in N that broke it.</summary>
        public readonly record struct ContactEvent(EventKind Kind, Entity A, Entity B, Vec3 Point, Vec3 Normal, float Speed);

        /// <summary>The contact events since the last call, in a fixed order (kind, then the entities). The world's list, filled anew by each take (copy what you keep past the next one): a step without contacts allocates nothing.</summary>
        public static List<ContactEvent> TakeEvents(World world)
        {
            if (!Engine.Attached) return new List<ContactEvent>();
            ulong id = (ulong)world.Checked;
            var list = TakenEvents.GetOrAdd(id, static _ => new List<ContactEvent>());
            list.Clear();
            byte* data = null;
            uint n = Engine.Api->physics_events_snapshot(world.Checked, &data);
            if (NativeText.IsEmptyArray(data, n))
            {
                using var empty = new NativeSnapshot(data);
                return list;
            }
            using var doc = JsonDocument.Parse(NativeText.Take(data, n));
            foreach (var e in doc.RootElement.EnumerateArray())
            {
                var kind = e.GetProperty("kind").GetString() switch
                {
                    "collision_exit" => EventKind.CollisionExit, "trigger_enter" => EventKind.TriggerEnter, "trigger_exit" => EventKind.TriggerExit, "joint_break" => EventKind.JointBreak, _ => EventKind.CollisionEnter,
                };
                list.Add(new ContactEvent(kind, Id(e, "a"), Id(e, "b"), Vec(e, "point"), Vec(e, "normal"), e.GetProperty("speed").GetSingle()));
            }
            return list;
        }

        /// <summary>A physics material as a query resolved it: the asset (empty: the default material), its surface name, friction and restitution, and its weight in a terrain blend (1 otherwise).</summary>
        public readonly record struct PhysicsMaterialInfo(AssetRef Material, StringId Surface, float Friction, float Restitution, float Weight = 1);

        private static PhysicsMaterialInfo Info(in JagePhysicsMaterial m) => new(new AssetRef { id = m.material }, new StringId { hash = m.surface }, m.friction, m.restitution, m.weight);
        private static PhysicsMaterialInfo DefaultMaterial => new(default, default, 0.5f, 0, 1);

        /// <summary>The physics material of what a query hit: the collider's, the static record's, or the terrain quad under the hit point.</summary>
        public static PhysicsMaterialInfo MaterialOf(World world, in Hit hit)
        {
            if (!Engine.Attached) return DefaultMaterial;
            JagePhysicsMaterial m = default;
            fixed (Hit* h = &hit) return Engine.Api->physics_material_of(world.Checked, (JagePhysicsHit*)h, &m) != 0 ? Info(m) : DefaultMaterial;
        }

        /// <summary>The physics material of a batch query's hit; the default material for a miss.</summary>
        public static PhysicsMaterialInfo MaterialOf(World world, in QueryResult result) => result.HasHit ? MaterialOf(world, result.Hit) : DefaultMaterial;

        /// <summary>The physics material under a move's result: the ground collider's, the static record's or the terrain quad's; the default material when it found no ground.</summary>
        public static PhysicsMaterialInfo GroundMaterial(World world, in MoveResult result)
        {
            if (!Engine.Attached) return DefaultMaterial;
            float* p = stackalloc float[3] { result.Position.x, result.Position.y, result.Position.z };
            JagePhysicsMaterial m = default;
            return Engine.Api->physics_ground_material(world.Checked, p, result.Ground.Id, &m) != 0 ? Info(m) : DefaultMaterial;
        }

        /// <summary>Up to four terrain materials at a world point with bilinear weights over the quads around it, cut quads skipped, summing to 1; empty off the resident terrain.</summary>
        public static PhysicsMaterialInfo[] TerrainMaterials(World world, double x, double z)
        {
            if (!Engine.Attached) return Array.Empty<PhysicsMaterialInfo>();
            JagePhysicsMaterial* m = stackalloc JagePhysicsMaterial[4];
            uint n = Engine.Api->physics_terrain_materials(world.Checked, x, z, m);
            var result = new PhysicsMaterialInfo[n];
            for (int i = 0; i < n; ++i) result[i] = Info(m[i]);
            return result;
        }

        /// <summary>One record of the contact log: a contact event of a step with both sides' materials, block and terrain contacts included (StableB and ChunkB name the block's side, B is then null).</summary>
        public readonly record struct ContactRecord(ulong Step, EventKind Kind, Entity A, Entity B, ulong StableA, ulong StableB, uint ChunkA, uint ChunkB, Vec3 Point, Vec3 Normal, float Speed, AssetRef MaterialA, AssetRef MaterialB);

        /// <summary>A pair in contact now and how fast it slides at its kept point, with both sides' materials there.</summary>
        public readonly record struct ActiveContact(Entity A, Entity B, ulong StableA, ulong StableB, uint ChunkA, uint ChunkB, Vec3 Point, Vec3 Normal, float NormalSpeed, float TangentialSpeed, AssetRef MaterialA, AssetRef MaterialB);

        /// <summary>Turns the world's contact log on with a ring of `capacity` records, or off with 0. The log sits beside TakeEvents and never drains it.</summary>
        public static void SetContactLog(World world, uint capacity) { if (Engine.Attached) Engine.Api->physics_set_contact_log(world.Checked, capacity); }

        /// <summary>The records after the reader's cursor, advancing it; `missed` counts what the ring dropped before the reader came. Each reader keeps its own cursor.</summary>
        public static List<ContactRecord> ReadContacts(World world, ref ulong cursor) => ReadContacts(world, ref cursor, out _);

        public static List<ContactRecord> ReadContacts(World world, ref ulong cursor, out uint missed)
        {
            missed = 0;
            var list = new List<ContactRecord>();
            if (!Engine.Attached) return list;
            JagePhysicsContact* c = stackalloc JagePhysicsContact[64];
            ulong at = cursor;
            for (;;)
            {
                uint lost = 0;
                uint n = Engine.Api->physics_read_contacts(world.Checked, &at, c, 64, &lost);
                missed += lost;
                for (int i = 0; i < n; ++i)
                {
                    ref readonly var r = ref c[i];
                    list.Add(new ContactRecord(r.step, (EventKind)r.kind, new Entity(r.a), new Entity(r.b), r.stable_a, r.stable_b, r.chunk_a, r.chunk_b,
                        new Vec3(r.point_x, r.point_y, r.point_z), new Vec3(r.normal_x, r.normal_y, r.normal_z), r.speed, new AssetRef { id = r.material_a }, new AssetRef { id = r.material_b }));
                }
                if (n < 64) break;
            }
            cursor = at;
            return list;
        }

        /// <summary>The pairs in contact sliding at least `minTangentialSpeed`, fastest first (needs the contact log on).</summary>
        public static List<ActiveContact> ActiveContacts(World world, float minTangentialSpeed = 0)
        {
            var list = new List<ActiveContact>();
            if (!Engine.Attached) return list;
            uint total = Engine.Api->physics_active_contacts(world.Checked, minTangentialSpeed, null, 0);
            if (total == 0) return list;
            var buffer = new JagePhysicsContact[total];
            fixed (JagePhysicsContact* c = buffer) total = Math.Min(total, Engine.Api->physics_active_contacts(world.Checked, minTangentialSpeed, c, (uint)buffer.Length));
            for (int i = 0; i < total && i < buffer.Length; ++i)
            {
                ref readonly var r = ref buffer[i];
                list.Add(new ActiveContact(new Entity(r.a), new Entity(r.b), r.stable_a, r.stable_b, r.chunk_a, r.chunk_b, new Vec3(r.point_x, r.point_y, r.point_z),
                    new Vec3(r.normal_x, r.normal_y, r.normal_z), r.speed, r.tangential_speed, new AssetRef { id = r.material_a }, new AssetRef { id = r.material_b }));
            }
            return list;
        }

        /// <summary>Brings the bodies up to the components now; a simulation does it every step by itself.</summary>
        public static void Sync(World world) { if (Engine.Attached) Engine.Api->physics_sync(world.Checked); }

        /// <summary>One physics step now, outside a simulation (tests, tools, a baked drop).</summary>
        public static void Step(World world, float dt) { if (Engine.Attached) Engine.Api->physics_step(world.Checked, dt); }

        /// <summary>Drops the world's physics: bodies, events and history. A simulation does it with its world and so does the world's destruction; call it when a world that lives on is done with physics.</summary>
        public static void Release(World world)
        {
            if (!Engine.Attached) return;
            ForgetWorld(world);
            Engine.Api->physics_release(world.Checked);
        }

        // a world's kept list by its handle: worlds on different threads take their own events side by side
        private static readonly System.Collections.Concurrent.ConcurrentDictionary<ulong, List<ContactEvent>> TakenEvents = new();

        // the world's destruction drops its kept list
        internal static void ForgetWorld(World world) => TakenEvents.TryRemove((ulong)world.Checked, out _);

        /// <summary>A Convex or Mesh collider's points (and triangles for a mesh) from code.</summary>
        public static bool SetShapeData(World world, Entity collider, ReadOnlySpan<Vec3> points, ReadOnlySpan<uint> indices = default)
        {
            if (!Engine.Attached) return false;
            fixed (Vec3* p = points)
            fixed (uint* i = indices)
                return Engine.Api->physics_set_shape_data(world.Checked, collider.Id, (float*)p, (uint)points.Length, i, (uint)indices.Length, null, 0, 0) != 0;
        }

        /// <summary>A Heightfield collider's samples x samples heights, row by row along +z, spacing metres apart.</summary>
        public static bool SetHeightfield(World world, Entity collider, ReadOnlySpan<float> heights, uint samples, float spacing)
        {
            if (!Engine.Attached || (ulong)heights.Length < (ulong)samples * samples) return false;
            fixed (float* h = heights) return Engine.Api->physics_set_shape_data(world.Checked, collider.Id, null, 0, null, 0, h, samples, spacing) != 0;
        }

        private static Entity Id(JsonElement e, string name) => new(ulong.Parse(e.GetProperty(name).GetString()!, NumberStyles.HexNumber, CultureInfo.InvariantCulture));

        private static Vec3 Vec(JsonElement e, string name)
        {
            var a = e.GetProperty(name);
            return new Vec3(a[0].GetSingle(), a[1].GetSingle(), a[2].GetSingle());
        }

        private static string Text(Func<IntPtr, uint> fill)
        {
            byte* data = null;
            uint n = fill((IntPtr)(&data));
            return NativeText.Take(data, n);
        }
    }
}
