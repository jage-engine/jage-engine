using System;
using System.Globalization;
using System.Runtime.InteropServices;
using Jage;
using Jage.Components;
using Ph = Jage.Physics;

namespace ServicesFixture
{
    public static unsafe partial class Calls
    {
        private static string BodyQueryBits(Ph.Hit hit)
        {
            static string B(float value) => BitConverter.SingleToInt32Bits(value).ToString("x8", CultureInfo.InvariantCulture);
            return string.Join(" ", B(hit.Distance), B(hit.Point.x), B(hit.Point.y), B(hit.Point.z), B(hit.Normal.x), B(hit.Normal.y), B(hit.Normal.z));
        }

        private static bool BodyQuerySpans(World w, Entity back, Entity ball, Span<Ph.Hit> hits, Span<Vec3> vertices)
        {
            var ray = new Ph.RayQuery(default, new Vec3(1, 0, 0), 20);
            var sphere = new Ph.ShapeQuery(Ph.QueryShape.Sphere, new Vec3(1, 1, 1), Quat.Identity, default, default, 3);
            bool ok = Ph.RaycastBody(w, back, ray, out _);
            ok &= Ph.ClosestPoints(w, sphere, hits) == 2;
            ok &= Ph.ClosestPoints(w, ball, 2, hits) == 1;
            ok &= Ph.ShapeTriangles(w, back, vertices) == 36;
            return ok;
        }

        // A ray against one body, closest points of a shape and of a body, a collider's triangles, through the C# span forms.
        [UnmanagedCallersOnly]
        public static int PhysicsBodyQueries(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var w = r.World;
            var front = QueryBox(w, 2);
            var back = QueryBox(w, 5);
            var deep = QueryBox(w, -1);
            var far = w.Create<Transform, Collider>();
            w.Get<Transform>(far).position = new Vec3(0, 0, 6);
            var ball = w.Create<Transform, RigidBody, Collider>();
            w.Get<Transform>(ball).position = new Vec3(0, 0, 4.5f);
            w.Get<Collider>(ball).shape = ShapeKind.Sphere;
            w.Get<RigidBody>(ball).gravity_scale = 0;
            Ph.Sync(w);
            var ray = new Ph.RayQuery(default, new Vec3(1, 0, 0), 20);
            r.Put("body_ray", Ph.RaycastBody(w, back, ray, out var hit) && hit.Collider == back ? BodyQueryBits(hit) : "miss");
            r.Put("body_ray_front", Ph.RaycastBody(w, front, ray, out hit) && hit.Collider == front ? BodyQueryBits(hit) : "miss");
            Span<Ph.Hit> hits = stackalloc Ph.Hit[4];
            var sphere = new Ph.ShapeQuery(Ph.QueryShape.Sphere, new Vec3(1, 1, 1), Quat.Identity, default, default, 3);
            uint n = Ph.ClosestPoints(w, sphere, hits);
            r.Put("closest", n == 2 && hits[0].Collider == deep && hits[1].Collider == front ? BodyQueryBits(hits[0]) + " | " + BodyQueryBits(hits[1]) : "wrong " + n);
            n = Ph.ClosestPoints(w, ball, 2, hits);
            r.Put("closest_body", n == 1 && hits[0].Collider == far ? BodyQueryBits(hits[0]) : "wrong " + n);
            Span<Vec3> vertices = stackalloc Vec3[36];
            uint count = Ph.ShapeTriangles(w, back, vertices);
            float minX = float.MaxValue, maxX = float.MinValue;
            for (int i = 0; i < (int)Math.Min(count, 36u); ++i) { minX = MathF.Min(minX, vertices[i].x); maxX = MathF.Max(maxX, vertices[i].x); }
            r.Put("triangles", count + " " + minX.ToString(CultureInfo.InvariantCulture) + " " + maxX.ToString(CultureInfo.InvariantCulture));
            bool spans = BodyQuerySpans(w, back, ball, hits, vertices);
            var before = ThreadAllocations.StartEmpty();
            for (int i = 0; i < 32; ++i) spans &= BodyQuerySpans(w, back, ball, hits, vertices);
            long allocated = before.Bytes;
            r.Put("spans", spans);
            r.Put("allocated", allocated);
        });
    }
}
