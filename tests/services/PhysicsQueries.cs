using System;
using System.Diagnostics;
using System.Globalization;
using System.Runtime.InteropServices;
using Jage;
using Jage.Components;
using Jage.Native;
using Ph = Jage.Physics;

namespace ServicesFixture
{
    public static unsafe partial class Calls
    {
        private static string HitBits(Ph.Hit hit)
        {
            static string Bits(float value) => BitConverter.SingleToInt32Bits(value).ToString("x8", CultureInfo.InvariantCulture);
            return string.Join(" ", Bits(hit.Distance), Bits(hit.Point.x), Bits(hit.Point.y), Bits(hit.Point.z), Bits(hit.Normal.x), Bits(hit.Normal.y), Bits(hit.Normal.z));
        }

        private static Entity QueryBox(World world, float x, byte layer = 0, bool trigger = false)
        {
            var entity = world.Create<Transform, Collider>();
            world.Get<Transform>(entity).position = new Vec3(x, 0, 0);
            world.Get<Collider>(entity).layer = layer;
            world.Get<Collider>(entity).trigger = trigger;
            return entity;
        }

        private struct QueryJob : IJobParallelFor
        {
            public World World;
            public Entity Expected;
            public uint* Results;
            public void Execute(int index)
            {
                var ray = new Ph.RayQuery(default, new Vec3(1, 0, 0), 8);
                Results[index] = Ph.Raycast(World, ray, out var hit) && hit.Collider == Expected && hit.Distance == 1.5f ? 1u : 0u;
            }
        }

        private struct FanJob : IJobParallelFor
        {
            public World World;
            public Ph.RayQuery* Rays;
            public Ph.QueryResult* Results;
            public void Execute(int index) => Ph.RaycastBatch(World, new ReadOnlySpan<Ph.RayQuery>(Rays + index, 1), new Span<Ph.QueryResult>(Results + index, 1));
        }

        // 64 rays as one batch on this thread and one job each over the workers: the same bytes
        private static bool FanEqualsOverWorkers(World world)
        {
            const int n = 64;
            var rays = stackalloc Ph.RayQuery[n];
            var serial = stackalloc Ph.QueryResult[n];
            var parallel = stackalloc Ph.QueryResult[n];
            for (int i = 0; i < n; ++i) rays[i] = new Ph.RayQuery(new Vec3(0, 0.05f * (i % 8) - 0.2f, 0.05f * (i / 8) - 0.2f), new Vec3(1, 0.01f * (i - 32), 0.02f * (i % 5 - 2)), 8);
            bool ok = Ph.RaycastBatch(world, new ReadOnlySpan<Ph.RayQuery>(rays, n), new Span<Ph.QueryResult>(serial, n)) == n;
            var job = new FanJob { World = world, Rays = rays, Results = parallel };
            Jobs.ParallelFor(ref job, n, 1);
            int hits = 0;
            for (int i = 0; i < n; ++i) hits += serial[i].HasHit ? 1 : 0;
            return ok && hits > n / 2 && new ReadOnlySpan<byte>(serial, n * sizeof(Ph.QueryResult)).SequenceEqual(new ReadOnlySpan<byte>(parallel, n * sizeof(Ph.QueryResult)));
        }

        private const int CostRays = 1024, CostRounds = 50;

        // the rays of the cost run over a 16 x 16 grid of 1 m boxes 2 m apart; test_services.cpp casts the same from C++
        private static Ph.RayQuery CostRay(int k) => new(new Vec3(0.37f * (k % 32) + 0.1f, 10, 0.53f * (k / 32) + 0.1f), new Vec3(0, -1, 0), 20);

        [UnmanagedCallersOnly]
        public static int PhysicsQueryCost(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var w = r.World;
            for (int i = 0; i < 16; ++i)
                for (int j = 0; j < 16; ++j)
                {
                    var e = w.Create<Transform, Collider>();
                    w.Get<Transform>(e).position = new Vec3(2 * i, 0, 2 * j);
                }
            Ph.Sync(w);
            var rays = new Ph.RayQuery[CostRays];
            var results = new Ph.QueryResult[CostRays];
            for (int k = 0; k < CostRays; ++k) rays[k] = CostRay(k);
            int single = 0, batch = 0;
            for (int k = 0; k < CostRays; ++k) single += Ph.Raycast(w, rays[k], out _) ? 1 : 0;
            long t0 = Stopwatch.GetTimestamp();
            for (int round = 0; round < CostRounds; ++round)
                for (int k = 0; k < CostRays; ++k) Ph.Raycast(w, rays[k], out _);
            long t1 = Stopwatch.GetTimestamp();
            for (int round = 0; round < CostRounds; ++round) Ph.RaycastBatch(w, rays, results);
            long t2 = Stopwatch.GetTimestamp();
            for (int k = 0; k < CostRays; ++k) batch += results[k].HasHit ? 1 : 0;
            double perQuery = 1e9 / Stopwatch.Frequency / (CostRounds * CostRays);
            r.Put("hits_single", single);
            r.Put("hits_batch", batch);
            r.Put("single_ns", ((t1 - t0) * perQuery).ToString("F1", CultureInfo.InvariantCulture));
            r.Put("batch_ns", ((t2 - t1) * perQuery).ToString("F1", CultureInfo.InvariantCulture));
        });

        private static bool QuerySpans(World world)
        {
            Span<Ph.RayQuery> rays = stackalloc Ph.RayQuery[2];
            rays[0] = new Ph.RayQuery(default, new Vec3(1, 0, 0), 8);
            rays[1] = new Ph.RayQuery(new Vec3(0, 10, 0), new Vec3(1, 0, 0), 8);
            Span<Ph.ShapeQuery> shapes = stackalloc Ph.ShapeQuery[3];
            for (int i = 0; i < 3; ++i) shapes[i] = new Ph.ShapeQuery((Ph.QueryShape)i, new Vec3(1, 2, 1), Quat.Identity, new Vec3(2, 0, 0), new Vec3(1, 0, 0), 8);
            Span<Ph.QueryResult> closest = stackalloc Ph.QueryResult[3];
            Span<byte> any = stackalloc byte[2];
            Span<Ph.Hit> hits = stackalloc Ph.Hit[12];
            Span<uint> totals = stackalloc uint[3];
            bool ok = Ph.RaycastBatch(world, rays, closest) == 2 && closest[0].HasHit && !closest[1].HasHit;
            ok &= Ph.RaycastAnyBatch(world, rays, any) == 2 && any[0] == 1 && any[1] == 0;
            ok &= Ph.RaycastAllBatch(world, rays, hits, 4, totals) == 2 && totals[0] == 3 && totals[1] == 0;
            ok &= Ph.SweepBatch(world, shapes, closest) == 3;
            ok &= Ph.OverlapBatch(world, shapes, hits, 4, totals) == 3 && totals[0] == 1 && totals[1] == 1 && totals[2] == 1;
            ok &= Ph.RaycastAll(world, rays[0], hits) == 3;
            ok &= Ph.RaycastAll(world, default, new Vec3(1, 0, 0), 8, hits) == 3;
            ok &= Ph.Overlap(world, shapes[0], hits) == 1;
            ok &= Ph.Overlap(world, Ph.QueryShape.Sphere, new Vec3(1, 1, 1), Quat.Identity, new Vec3(2, 0, 0), hits) == 1;
            ok &= Ph.OverlapSphere(world, new Vec3(2, 0, 0), 0.5f, hits) == 1;
            ok &= Ph.OverlapCapsule(world, new Vec3(2, 0, 0), 0.5f, 2, Quat.Identity, hits) == 1;
            ok &= Ph.OverlapBox(world, new Vec3(2, 0, 0), new Vec3(1, 2, 1), Quat.Identity, hits) == 1;
            ok &= Ph.RaycastAll(world, rays[0], Span<Ph.Hit>.Empty) == 3;
            ok &= Ph.Overlap(world, shapes[0], Span<Ph.Hit>.Empty) == 1;
            ok &= Ph.RaycastAllBatch(world, rays, Span<Ph.Hit>.Empty, 0, totals) == 2 && totals[0] == 3;
            ok &= Ph.OverlapBatch(world, shapes, Span<Ph.Hit>.Empty, 0, totals) == 3 && totals[2] == 1;
            ok &= Ph.RaycastBatch(world, rays, closest[..1]) == 1;
            ok &= Ph.RaycastAnyBatch(world, rays, any[..1]) == 1;
            ok &= Ph.SweepBatch(world, shapes, closest[..1]) == 1;
            ok &= Ph.RaycastAllBatch(world, rays, hits[..1], 1, totals) == 1 && totals[0] == 3;
            ok &= Ph.OverlapBatch(world, shapes, hits[..1], 1, totals) == 1;
            ok &= Ph.RaycastBatch(world, ReadOnlySpan<Ph.RayQuery>.Empty, closest) == 0;
            ok &= Ph.RaycastAnyBatch(world, rays, Span<byte>.Empty) == 0;
            ok &= Ph.SweepBatch(world, shapes, Span<Ph.QueryResult>.Empty) == 0;
            ok &= Ph.RaycastAllBatch(world, rays, hits, -1, totals) == 0;
            ok &= Ph.OverlapBatch(world, shapes, hits, -1, totals) == 0;
            return ok;
        }

        [UnmanagedCallersOnly]
        public static int PhysicsQueries(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var w = r.World;
            var a = QueryBox(w, 2);
            var b = QueryBox(w, 4, 3);
            var c = QueryBox(w, 6);
            var trigger = QueryBox(w, 1, 0, true);
            Ph.Sync(w);
            var ray = new Ph.RayQuery(default, new Vec3(1, 0, 0), 8);
            bool found = Ph.Raycast(w, ray, out var hit);
            r.Put("ray", found && hit.Collider == a && hit.Body == a && hit.Distance == 1.5f && hit.Point == new Vec3(1.5f, 0, 0) &&
                hit.Normal == new Vec3(-1, 0, 0) && hit.StableId == 0 && hit.Chunk == uint.MaxValue);
            r.Put("any", Ph.RaycastAny(w, ray) && Ph.RaycastAny(w, default, new Vec3(1, 0, 0), 8) &&
                !Ph.RaycastAny(w, new Ph.RayQuery(new Vec3(0, 10, 0), new Vec3(1, 0, 0), 8)));
            Span<Ph.Hit> hits = stackalloc Ph.Hit[4];
            r.Put("all", Ph.RaycastAll(w, ray, hits) == 3 && hits[0].Collider == a && hits[1].Collider == b && hits[2].Collider == c &&
                hits[0].Distance == 1.5f && hits[1].Distance == 3.5f && hits[2].Distance == 5.5f);
            ray.Filter = new Ph.QueryFilter(0xFFFF, Ph.QueryFlags.All);
            bool filters = Ph.Raycast(w, ray, out hit) && hit.Collider == trigger;
            ray.Filter = new Ph.QueryFilter(1u << 3);
            filters &= Ph.Raycast(w, ray, out hit) && hit.Collider == b;
            ray.Filter = new Ph.QueryFilter(0xFFFF, Ph.QueryFlags.Default, a, b);
            filters &= Ph.Raycast(w, ray, out hit) && hit.Collider == c;
            ray.Filter = new Ph.QueryFilter(0xFFFF, Ph.QueryFlags.Kinematics);
            filters &= !Ph.Raycast(w, ray, out hit) && hit.Collider.IsNull && hit.Chunk == uint.MaxValue;
            ray.Filter = new Ph.QueryFilter(1u << 5);
            filters &= !Ph.Raycast(w, ray, out hit);
            ray.Filter = default;
            filters &= Ph.Raycast(w, ray, out hit) && hit.Collider == a;
            ray.Filter = new Ph.QueryFilter(0, 0);
            filters &= Ph.Raycast(w, ray, out hit) && hit.Collider == a;
            r.Put("filters", filters);
            bool shapes = true;
            var steps = new System.Text.StringBuilder();
            for (int i = 0; i < 3; ++i)
            {
                var q = new Ph.ShapeQuery((Ph.QueryShape)i, new Vec3(1, 2, 1), new Quat(0, 0, 0.6f, 0.8f), default, new Vec3(1, 0, 0), 8);
                bool cast = Ph.Sweep(w, q, out hit) && hit.Collider == a && hit.Body == a;
                r.Put("sweep" + i, HitBits(hit));
                q.Origin = new Vec3(2, 0, 0);
                var small = q;
                small.Size = new Vec3(0.5f, 0.8f, 0.5f);
                bool inside = Ph.Sweep(w, small, out hit) && hit.Collider == a && hit.Distance == 0;
                uint n = Ph.Overlap(w, q, hits);
                bool over = n == 1 && hits[0].Collider == a && hits[0].Body == a && hits[0].Distance == 0;
                r.Put("overlap" + i, HitBits(hits[0]));
                steps.Append(cast ? 'c' : '-').Append(inside ? 'i' : '-').Append(over ? 'o' : '-').Append(n).Append(' ');
                shapes &= cast && inside && over;
            }
            r.Put("shape_steps", steps.ToString().Trim());
            r.Put("shapes", shapes);
            r.Put("helpers", Ph.SphereCast(w, default, 0.5f, new Vec3(1, 0, 0), 8, out hit) && hit.Collider == a &&
                Ph.CapsuleCast(w, default, 0.5f, 2, Quat.Identity, new Vec3(1, 0, 0), 8, out hit) && hit.Collider == a &&
                Ph.BoxCast(w, default, new Vec3(1, 2, 1), Quat.Identity, new Vec3(1, 0, 0), 8, out hit) && hit.Collider == a);
            r.Put("layout", sizeof(Ph.QueryFilter) == sizeof(JagePhysicsQueryFilter) && sizeof(Ph.RayQuery) == sizeof(JagePhysicsRayQuery) &&
                sizeof(Ph.ShapeQuery) == sizeof(JagePhysicsShapeQuery) && sizeof(Ph.Hit) == sizeof(JagePhysicsHit) && sizeof(Ph.QueryResult) == sizeof(JagePhysicsQueryResult));
            bool spans = QuerySpans(w);
            var before = ThreadAllocations.StartEmpty();
            for (int i = 0; i < 32; ++i) spans &= QuerySpans(w);
            long allocated = before.Bytes;
            r.Put("spans", spans);
            r.Put("allocated", allocated);
            uint* jobResults = stackalloc uint[4];
            var job = new QueryJob { World = w, Expected = a, Results = jobResults };
            Jobs.ParallelFor(ref job, 4, 1);
            r.Put("jobs", jobResults[0] == 1 && jobResults[1] == 1 && jobResults[2] == 1 && jobResults[3] == 1);
            r.Put("parallel", FanEqualsOverWorkers(w));
            r.Put("workers", Jobs.WorkerCount);
            r.Put("block", Ph.Raycast(w, new Vec3(100, 0, 0), new Vec3(1, 0, 0), 8, out hit) && hit.Collider.IsNull && hit.Body.IsNull &&
                hit.Distance == 1.5f && hit.StableId == 0x1234567812345678UL && hit.Chunk == 3);
            w.Get<Transform>(a).position.x = 20;
            bool timing = Ph.Raycast(w, default, new Vec3(1, 0, 0), 8, out hit) && hit.Collider == a;
            Ph.Sync(w);
            timing &= Ph.Raycast(w, default, new Vec3(1, 0, 0), 8, out hit) && hit.Collider == b && hit.Distance == 3.5f;
            r.Put("timing", timing);
        });
    }
}
