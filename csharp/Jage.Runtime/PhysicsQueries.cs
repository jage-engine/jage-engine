// source: own, manual 35 "C#"
using System;
using System.Runtime.InteropServices;
using Jage.Native;

namespace Jage
{
    public static unsafe partial class Physics
    {
        /// <summary>The C++ QueryFilter; zero Layers or zero Flags mean its default (every layer; statics, kinematics and dynamics), so default works.</summary>
        [StructLayout(LayoutKind.Explicit, Size = 24)]
        public struct QueryFilter
        {
            [FieldOffset(0)] public Entity Ignore;
            [FieldOffset(8)] public Entity IgnoreAlso;
            [FieldOffset(16)] public uint Layers;
            [FieldOffset(20)] public QueryFlags Flags;

            public QueryFilter(uint layers, QueryFlags flags = QueryFlags.Default, Entity ignore = default, Entity ignoreAlso = default)
            { Layers = layers; Flags = flags; Ignore = ignore; IgnoreAlso = ignoreAlso; }
        }

        [StructLayout(LayoutKind.Explicit, Size = 56)]
        public struct RayQuery
        {
            [FieldOffset(0)] public QueryFilter Filter;
            [FieldOffset(24)] public Vec3 Origin;
            [FieldOffset(36)] public Vec3 Direction;
            [FieldOffset(48)] public float MaxDistance;

            public RayQuery(Vec3 origin, Vec3 direction, float maxDistance, QueryFilter filter = default)
            { Origin = origin; Direction = direction; MaxDistance = maxDistance; Filter = filter; }
        }

        [StructLayout(LayoutKind.Explicit, Size = 88)]
        public struct ShapeQuery
        {
            [FieldOffset(0)] public QueryFilter Filter;
            [FieldOffset(24)] public QueryShape Shape;
            [FieldOffset(28)] public Vec3 Size;
            [FieldOffset(40)] public Quat Rotation;
            [FieldOffset(56)] public Vec3 Origin;
            [FieldOffset(68)] public Vec3 Direction;
            [FieldOffset(80)] public float MaxDistance;

            public ShapeQuery(QueryShape shape, Vec3 size, Quat rotation, Vec3 origin, Vec3 direction = default, float maxDistance = 0, QueryFilter filter = default)
            { Shape = shape; Size = size; Rotation = rotation; Origin = origin; Direction = direction; MaxDistance = maxDistance; Filter = filter; }
        }

        [StructLayout(LayoutKind.Explicit, Size = 72)]
        public readonly struct QueryResult
        {
            [FieldOffset(0)] public readonly Hit Hit;
            [FieldOffset(64)] public readonly uint Found;
            public bool HasHit => Found != 0;
            private QueryResult(Hit hit) { Hit = hit; Found = 0; }
            // what a query that did not run leaves: a refused one writes no result
            internal static QueryResult Miss => new(new Hit(default, default, 0, default, default));
        }

        /// <summary>Queries run on the calling thread between physics steps; during a sync or step they answer nothing and log an error (chapter 35).</summary>
        public static bool Raycast(World world, RayQuery query, out Hit hit)
        {
            QueryResult result = QueryResult.Miss;
            if (Engine.Attached) Engine.Api->physics_raycast_batch(world.Checked, (JagePhysicsRayQuery*)&query, 1, (JagePhysicsQueryResult*)&result, 1);
            hit = result.Hit;
            return result.HasHit;
        }

        /// <summary>as costly as Raycast: the C++ API has no early-out any-hit ray</summary>
        public static bool RaycastAny(World world, RayQuery query)
        {
            byte found = 0;
            if (Engine.Attached) Engine.Api->physics_raycast_any_batch(world.Checked, (JagePhysicsRayQuery*)&query, 1, &found, 1);
            return found != 0;
        }

        public static bool RaycastAny(World world, Vec3 origin, Vec3 direction, float maxDistance, uint layers = 0xFFFF, QueryFlags flags = QueryFlags.Default, Entity ignore = default)
            => RaycastAny(world, new RayQuery(origin, direction, maxDistance, LegacyFilter(layers, flags, ignore)));

        /// <summary>Returns the full count; only the ordered prefix that fits is written.</summary>
        public static uint RaycastAll(World world, RayQuery query, Span<Hit> hits)
        {
            uint total = 0;
            if (!Engine.Attached) return 0;
            fixed (Hit* h = hits)
                Engine.Api->physics_raycast_all_batch(world.Checked, (JagePhysicsRayQuery*)&query, 1, (JagePhysicsHit*)h, (uint)hits.Length, (uint)hits.Length, &total, 1);
            return total;
        }

        public static uint RaycastAll(World world, Vec3 origin, Vec3 direction, float maxDistance, Span<Hit> hits, uint layers = 0xFFFF, QueryFlags flags = QueryFlags.Default, Entity ignore = default)
            => RaycastAll(world, new RayQuery(origin, direction, maxDistance, LegacyFilter(layers, flags, ignore)), hits);

        public static bool Sweep(World world, ShapeQuery query, out Hit hit)
        {
            QueryResult result = QueryResult.Miss;
            if (Engine.Attached) Engine.Api->physics_sweep_batch(world.Checked, (JagePhysicsShapeQuery*)&query, 1, (JagePhysicsQueryResult*)&result, 1);
            hit = result.Hit;
            return result.HasHit;
        }

        public static bool CapsuleCast(World world, Vec3 origin, float radius, float height, Quat rotation, Vec3 direction, float maxDistance, out Hit hit, uint layers = 0xFFFF, QueryFlags flags = QueryFlags.Default, Entity ignore = default)
            => Sweep(world, QueryShape.Capsule, new Vec3(2 * radius, height, 2 * radius), rotation, origin, direction, maxDistance, out hit, layers, flags, ignore);

        public static bool BoxCast(World world, Vec3 origin, Vec3 size, Quat rotation, Vec3 direction, float maxDistance, out Hit hit, uint layers = 0xFFFF, QueryFlags flags = QueryFlags.Default, Entity ignore = default)
            => Sweep(world, QueryShape.Box, size, rotation, origin, direction, maxDistance, out hit, layers, flags, ignore);

        public static uint Overlap(World world, ShapeQuery query, Span<Hit> hits)
        {
            uint total = 0;
            if (!Engine.Attached) return 0;
            fixed (Hit* h = hits)
                Engine.Api->physics_overlap_batch(world.Checked, (JagePhysicsShapeQuery*)&query, 1, (JagePhysicsHit*)h, (uint)hits.Length, (uint)hits.Length, &total, 1);
            return total;
        }

        public static uint Overlap(World world, QueryShape shape, Vec3 size, Quat rotation, Vec3 center, Span<Hit> hits, uint layers = 0xFFFF, QueryFlags flags = QueryFlags.Default, Entity ignore = default)
            => Overlap(world, new ShapeQuery(shape, size, rotation, center, default, 0, LegacyFilter(layers, flags, ignore)), hits);

        public static uint OverlapSphere(World world, Vec3 center, float radius, Span<Hit> hits, uint layers = 0xFFFF, QueryFlags flags = QueryFlags.Default, Entity ignore = default)
            => Overlap(world, QueryShape.Sphere, new Vec3(2 * radius, 2 * radius, 2 * radius), Quat.Identity, center, hits, layers, flags, ignore);

        public static uint OverlapCapsule(World world, Vec3 center, float radius, float height, Quat rotation, Span<Hit> hits, uint layers = 0xFFFF, QueryFlags flags = QueryFlags.Default, Entity ignore = default)
            => Overlap(world, QueryShape.Capsule, new Vec3(2 * radius, height, 2 * radius), rotation, center, hits, layers, flags, ignore);

        public static uint OverlapBox(World world, Vec3 center, Vec3 size, Quat rotation, Span<Hit> hits, uint layers = 0xFFFF, QueryFlags flags = QueryFlags.Default, Entity ignore = default)
            => Overlap(world, QueryShape.Box, size, rotation, center, hits, layers, flags, ignore);

        /// <summary>The first hit of a ray on one body alone (a body an overlap named); the filter's layers, motions and triggers apply to it.</summary>
        public static bool RaycastBody(World world, Entity body, RayQuery query, out Hit hit)
        {
            QueryResult result = QueryResult.Miss;
            ulong id = body.Id;
            if (Engine.Attached) Engine.Api->physics_raycast_body_batch(world.Checked, &id, (JagePhysicsRayQuery*)&query, 1, (JagePhysicsQueryResult*)&result, 1);
            hit = result.Hit;
            return result.HasHit;
        }

        public static int RaycastBodyBatch(World world, ReadOnlySpan<Entity> bodies, ReadOnlySpan<RayQuery> queries, Span<QueryResult> results)
        {
            if (!Engine.Attached) return 0;
            int count = Math.Min(bodies.Length, queries.Length);
            fixed (Entity* b = bodies)
            fixed (RayQuery* q = queries)
            fixed (QueryResult* r = results)
                return (int)Engine.Api->physics_raycast_body_batch(world.Checked, (ulong*)b, (JagePhysicsRayQuery*)q, (uint)count, (JagePhysicsQueryResult*)r, (uint)results.Length);
        }

        /// <summary>Each collider's closest point within query.MaxDistance (Distance negative: overlap), nearest first; returns the full count.</summary>
        public static uint ClosestPoints(World world, ShapeQuery query, Span<Hit> hits)
        {
            uint total = 0;
            if (!Engine.Attached) return 0;
            fixed (Hit* h = hits)
                Engine.Api->physics_closest_points_batch(world.Checked, (JagePhysicsShapeQuery*)&query, 1, (JagePhysicsHit*)h, (uint)hits.Length, (uint)hits.Length, &total, 1);
            return total;
        }

        /// <summary>The same for a body's own shape at its pose, the body never a hit; a mesh or height-field body finds nothing.</summary>
        public static uint ClosestPoints(World world, Entity body, float maxDistance, Span<Hit> hits, QueryFilter filter = default)
        {
            if (!Engine.Attached) return 0;
            fixed (Hit* h = hits)
                return Engine.Api->physics_closest_points_body(world.Checked, body.Id, maxDistance, (JagePhysicsQueryFilter*)&filter, (JagePhysicsHit*)h, (uint)hits.Length);
        }

        public static int ClosestPointsBatch(World world, ReadOnlySpan<ShapeQuery> queries, Span<Hit> hits, int hitsPerQuery, Span<uint> totals)
        {
            if (!Engine.Attached || hitsPerQuery < 0) return 0;
            fixed (ShapeQuery* q = queries)
            fixed (Hit* h = hits)
            fixed (uint* t = totals)
                return (int)Engine.Api->physics_closest_points_batch(world.Checked, (JagePhysicsShapeQuery*)q, (uint)queries.Length, (JagePhysicsHit*)h, (uint)hits.Length, (uint)hitsPerQuery, t, (uint)totals.Length);
        }

        /// <summary>The whole shape of the body holding the entity's collider as world-space triangles; returns the full vertex count.</summary>
        public static uint ShapeTriangles(World world, Entity entity, Span<Vec3> vertices)
        {
            if (!Engine.Attached) return 0;
            fixed (Vec3* v = vertices)
                return Engine.Api->physics_shape_triangles(world.Checked, entity.Id, (float*)v, (uint)vertices.Length);
        }

        public static int RaycastBatch(World world, ReadOnlySpan<RayQuery> queries, Span<QueryResult> results)
        {
            if (!Engine.Attached) return 0;
            fixed (RayQuery* q = queries)
            fixed (QueryResult* r = results)
                return (int)Engine.Api->physics_raycast_batch(world.Checked, (JagePhysicsRayQuery*)q, (uint)queries.Length, (JagePhysicsQueryResult*)r, (uint)results.Length);
        }

        public static int RaycastAnyBatch(World world, ReadOnlySpan<RayQuery> queries, Span<byte> results)
        {
            if (!Engine.Attached) return 0;
            fixed (RayQuery* q = queries)
            fixed (byte* r = results)
                return (int)Engine.Api->physics_raycast_any_batch(world.Checked, (JagePhysicsRayQuery*)q, (uint)queries.Length, r, (uint)results.Length);
        }

        public static int SweepBatch(World world, ReadOnlySpan<ShapeQuery> queries, Span<QueryResult> results)
        {
            if (!Engine.Attached) return 0;
            fixed (ShapeQuery* q = queries)
            fixed (QueryResult* r = results)
                return (int)Engine.Api->physics_sweep_batch(world.Checked, (JagePhysicsShapeQuery*)q, (uint)queries.Length, (JagePhysicsQueryResult*)r, (uint)results.Length);
        }

        /// <summary>Each query owns hitsPerQuery slots; totals reports full counts, including hits beyond those slots.</summary>
        public static int RaycastAllBatch(World world, ReadOnlySpan<RayQuery> queries, Span<Hit> hits, int hitsPerQuery, Span<uint> totals)
        {
            if (!Engine.Attached || hitsPerQuery < 0) return 0;
            fixed (RayQuery* q = queries)
            fixed (Hit* h = hits)
            fixed (uint* t = totals)
                return (int)Engine.Api->physics_raycast_all_batch(world.Checked, (JagePhysicsRayQuery*)q, (uint)queries.Length, (JagePhysicsHit*)h, (uint)hits.Length, (uint)hitsPerQuery, t, (uint)totals.Length);
        }

        public static int OverlapBatch(World world, ReadOnlySpan<ShapeQuery> queries, Span<Hit> hits, int hitsPerQuery, Span<uint> totals)
        {
            if (!Engine.Attached || hitsPerQuery < 0) return 0;
            fixed (ShapeQuery* q = queries)
            fixed (Hit* h = hits)
            fixed (uint* t = totals)
                return (int)Engine.Api->physics_overlap_batch(world.Checked, (JagePhysicsShapeQuery*)q, (uint)queries.Length, (JagePhysicsHit*)h, (uint)hits.Length, (uint)hitsPerQuery, t, (uint)totals.Length);
        }
    }
}
