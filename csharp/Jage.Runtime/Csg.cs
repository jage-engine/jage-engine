// source: own, manual 34 "C#"
using System;
using System.Collections.Generic;
using System.Globalization;
using System.Text.Json;
using Jage.Components;
using Jage.Native;

namespace Jage
{
    /// <summary>CsgBody operations from C# (chapter 34): carve with a shape posed in world space, reset, the system step, events and state.</summary>
    public static unsafe class Csg
    {
        public static uint Union(World world, Entity body, CsgShape shape, Mat4 pose) => Carve(world, body, CsgOp.Union, shape, pose);
        public static uint Subtract(World world, Entity body, CsgShape shape, Mat4 pose) => Carve(world, body, CsgOp.Subtract, shape, pose);
        public static uint Intersect(World world, Entity body, CsgShape shape, Mat4 pose) => Carve(world, body, CsgOp.Intersect, shape, pose);

        /// <summary>The operation's sequence number, 0 when the entity is no CsgBody.</summary>
        public static uint Carve(World world, Entity body, CsgOp op, CsgShape shape, Mat4 pose)
        {
            if (!Engine.Attached) return 0;
            float* p = stackalloc float[12] { pose.m0, pose.m1, pose.m2, pose.m4, pose.m5, pose.m6, pose.m8, pose.m9, pose.m10, pose.m12, pose.m13, pose.m14 };
            return Engine.Api->csg_carve(world.Checked, body.Id, (uint)op, (uint)shape.kind, shape.size.x, shape.size.y, shape.size.z, shape.segments, shape.mesh.id, p);
        }

        public static bool Reset(World world, Entity body) => Engine.Attached && Engine.Api->csg_reset(world.Checked, body.Id) != 0;

        /// <summary>Runs the CsgBody system now; wait finishes the running operations first (a simulation runs it every step by itself).</summary>
        public static void Update(World world, bool wait = false) { if (Engine.Attached) Engine.Api->csg_update(world.Checked, wait ? 1 : 0); }

        public static CsgShape Sphere(float diameter, uint segments = 24) => new() { kind = CsgShapeKind.Sphere, size = new Vec3 { x = diameter, y = diameter, z = diameter }, segments = segments };
        public static CsgShape Box(Vec3 size) => new() { kind = CsgShapeKind.Box, size = size, segments = 24 };
        public static CsgShape Cylinder(float diameter, float height, uint segments = 24) => new() { kind = CsgShapeKind.Cylinder, size = new Vec3 { x = diameter, y = height, z = diameter }, segments = segments };
        public static CsgShape Cone(float diameter, float height, uint segments = 24) => new() { kind = CsgShapeKind.Cone, size = new Vec3 { x = diameter, y = height, z = diameter }, segments = segments };

        /// <summary>An entity as the tool where it stands (its mesh asset or the source of its CsgBody): whether the entity is a body and the operation was queued.</summary>
        public static bool Applied(World world, Entity body, CsgOp op, Entity tool)
            => ToolShape(world, tool, out var shape) && Carve(world, body, op, shape, Transforms.LocalToWorld(world, tool)) != 0;

#if JAGE_ENGINE_SERVICES
        public static CsgShape MeshShape(Jage.Rendering.Mesh? mesh) => new() { kind = CsgShapeKind.Mesh, size = new Vec3 { x = 1, y = 1, z = 1 }, segments = 24, mesh = mesh?.AssetId ?? default };
#endif

        /// <summary>Nothing is left of the body: it carved at least once and its volume fell below min_volume.</summary>
        public static bool IsEmpty(World world, Entity body) => world.Has<CsgBody>(body) && world.Read<CsgBody>(body).sequence > 0 && world.Read<CsgBody>(body).volume < world.Read<CsgBody>(body).min_volume;

        public static int Triangles(World world, Entity body)
        {
            using var doc = JsonDocument.Parse(State(world, body));
            return doc.RootElement.TryGetProperty("triangles", out var t) ? t.GetInt32() : 0;
        }

        private static CsgUvLayout _newShapes;

        /// <summary>How pictures lie on the bodies Brush and Combine make: Upright, or Legacy to keep the look from before Upright. Set it in the game's Setup; it goes with the game, so the next load starts with Upright.</summary>
        public static CsgUvLayout DefaultUvLayout
        {
            get => Unit.Creating is { } unit ? unit.NewShapes : _newShapes;
            set
            {
                if (Unit.Creating is { } unit) unit.NewShapes = value;
                else _newShapes = value;
            }
        }

        /// <summary>A new body drawn as the shape, the form of ProBuilder's ShapeGenerator primitives, with the pictures of DefaultUvLayout.</summary>
        public static Entity Brush(World world, CsgShape shape)
        {
            var body = world.Create<Transform, CsgBody>();
            ref var b = ref world.Get<CsgBody>(body);
            b.source = shape;
            b.uv_layout = DefaultUvLayout;
            return body;
        }

        /// <summary>pb_CSG's one-shot boolean as a body placed like lhs and carved by rhs where it stands; Entity.Null when an operand has no mesh or shape.</summary>
        public static Entity Combine(World world, CsgOp op, Entity lhs, Entity rhs)
        {
            if (!ToolShape(world, lhs, out var source) || !ToolShape(world, rhs, out var tool)) return Entity.Null;
            var body = world.Create<Transform, CsgBody>();
            if (world.Has<Transform>(lhs)) world.Get<Transform>(body) = world.Read<Transform>(lhs);
            var parent = world.GetParent(lhs);
            if (!parent.IsNull) world.SetParent(body, parent);
            ref var b = ref world.Get<CsgBody>(body);
            b.source = source;
            b.uv_layout = world.Has<CsgBody>(lhs) ? world.Read<CsgBody>(lhs).uv_layout : DefaultUvLayout;
            b.material = RendererOf(world, lhs, out _, out var lm) ? lm : world.Read<CsgBody>(lhs).material;
            b.interior_material = RendererOf(world, rhs, out _, out var rm) ? rm : world.Read<CsgBody>(rhs).material;
            Carve(world, body, op, tool, Transforms.LocalToWorld(world, rhs));
            return body;
        }

        // an entity's MeshRenderer mesh and material; a server build has no renderer components
        private static bool RendererOf(World world, Entity e, out AssetRef mesh, out AssetRef material)
        {
#if JAGE_ENGINE_SERVICES
            if (world.Has<MeshRenderer>(e))
            {
                mesh = world.Read<MeshRenderer>(e).mesh;
                material = world.Read<MeshRenderer>(e).material;
                return true;
            }
#endif
            mesh = default;
            material = default;
            return false;
        }

        private static bool ToolShape(World world, Entity e, out CsgShape shape)
        {
            shape = default;
            if (RendererOf(world, e, out var mesh, out _) && mesh.id != 0)
            {
                shape = new CsgShape { kind = CsgShapeKind.Mesh, size = new Vec3 { x = 1, y = 1, z = 1 }, segments = 24, mesh = mesh };
                return true;
            }
            if (!world.Has<CsgBody>(e)) return false;
            shape = world.Read<CsgBody>(e).source;
            return true;
        }

        public enum EventKind { Carved, Emptied, Split }
        public readonly record struct Event(EventKind Kind, Entity Body, uint Sequence, CsgOp Op, float Volume, float Removed, uint Parts);

        /// <summary>The events since the last call: carved, emptied (the when-empty policy applied) and split into more parts. The world's list, filled anew by each take (copy what you keep past the next one): a step without events allocates nothing.</summary>
        public static List<Event> TakeEvents(World world)
        {
            if (!Engine.Attached) return new List<Event>();
            ulong id = (ulong)world.Checked;
            var list = TakenEvents.GetOrAdd(id, static _ => new List<Event>());
            list.Clear();
            byte* data = null;
            uint n = Engine.Api->csg_events_snapshot(world.Checked, &data);
            if (NativeText.IsEmptyArray(data, n))
            {
                using var empty = new NativeSnapshot(data);
                return list;
            }
            using var doc = JsonDocument.Parse(NativeText.Take(data, n));
            foreach (var e in doc.RootElement.EnumerateArray())
            {
                var kind = e.GetProperty("kind").GetString() switch { "emptied" => EventKind.Emptied, "split" => EventKind.Split, _ => EventKind.Carved };
                var body = new Entity(ulong.Parse(e.GetProperty("body").GetString()!, NumberStyles.HexNumber, CultureInfo.InvariantCulture));
                list.Add(new Event(kind, body, e.GetProperty("sequence").GetUInt32(), (CsgOp)e.GetProperty("op").GetInt32(), e.GetProperty("volume").GetSingle(), e.GetProperty("removed").GetSingle(), e.GetProperty("parts").GetUInt32()));
            }
            return list;
        }

        // a world's kept list by its handle: worlds on different threads take their own events side by side
        private static readonly System.Collections.Concurrent.ConcurrentDictionary<ulong, List<Event>> TakenEvents = new();

        // the world's destruction drops its kept list
        internal static void ForgetWorld(World world) => TakenEvents.TryRemove((ulong)world.Checked, out _);

        /// <summary>sequence, volume, mass, parts, triangles, hash and the collider as JSON text</summary>
        public static string State(World world, Entity body) => Engine.Attached ? Text(o => Engine.Api->csg_state_snapshot(world.Checked, body.Id, (byte**)o)) : "{}";

        private static string Text(Func<IntPtr, uint> fill)
        {
            byte* data = null;
            uint n = fill((IntPtr)(&data));
            return NativeText.Take(data, n);
        }
    }
}
