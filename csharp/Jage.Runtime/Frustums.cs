// source: gribb2001, own, manual 22 "Matrices, quaternions, bounds and zones"
using System;
using Jage.Components;

namespace Jage.Rendering
{
    /// <summary>A camera's view volume as six planes, and the box test that culls with them.</summary>
    public static class Frustums
    {
        /// <summary>left, right, bottom, top, near, far; every normal points into the volume</summary>
        public const int PlaneCount = 6;

        public static void Planes(World world, Entity camera, Plane[] planes) => Fill(world, camera, planes);
        public static Plane[] Planes(World world, Entity camera) { var planes = new Plane[PlaneCount]; Fill(world, camera, planes); return planes; }

        /// <summary>the planes of a world-to-clip matrix whose clip volume runs from -w to w on every axis, in the frame the matrix is in</summary>
        public static void FromMatrix(Mat4 worldToClip, Plane[] planes)
        {
            if (planes.Length < PlaneCount) throw new ArgumentException("a frustum needs " + PlaneCount + " planes", nameof(planes));
            for (int axis = 0; axis < 3; ++axis)
            {
                planes[axis * 2] = Bound(worldToClip, axis, 1f);
                planes[axis * 2 + 1] = Bound(worldToClip, axis, -1f);
            }
        }

        public static Plane[] FromMatrix(Mat4 worldToClip) { var planes = new Plane[PlaneCount]; FromMatrix(worldToClip, planes); return planes; }

        // w + sign * (x, y or z) >= 0 as a plane with a unit normal
        private static Plane Bound(Mat4 m, int axis, float sign)
        {
            var n = new Vec3(m[3, 0] + sign * m[axis, 0], m[3, 1] + sign * m[axis, 1], m[3, 2] + sign * m[axis, 2]);
            float d = m[3, 3] + sign * m[axis, 3], length = n.Length;
            return length > 0f ? new Plane { normal = n * (1f / length), distance = d / length } : default;
        }

        private static void Fill(World world, Entity camera, Plane[] planes)
        {
            if (planes.Length < PlaneCount) throw new ArgumentException("a frustum needs " + PlaneCount + " planes", nameof(planes));
            var cam = world.Read<Camera>(camera);
            Span<Vec3> corners = stackalloc Vec3[8];
            for (int i = 0; i < 8; ++i)
                corners[i] = Cameras.ViewportToWorldPointFromBottom(world, camera, new Vec3((i & 1) != 0 ? 1f : 0f, (i & 2) != 0 ? 1f : 0f, (i & 4) != 0 ? cam.far_plane : cam.near_plane));
            FromCorners(corners, planes);
        }

        /// <summary>corners: bit 0 right, bit 1 top, bit 2 far (index = right + 2 * top + 4 * far); the planes face the centre of the eight points</summary>
        public static void FromCorners(ReadOnlySpan<Vec3> c, Plane[] planes)
        {
            if (c.Length < 8 || planes.Length < PlaneCount) throw new ArgumentException("eight corners and six planes");
            Vec3 centre = default;
            for (int i = 0; i < 8; ++i) centre += c[i];
            centre = centre * 0.125f;
            planes[0] = Face(c[0], c[2], c[6], c[4], centre);
            planes[1] = Face(c[1], c[3], c[7], c[5], centre);
            planes[2] = Face(c[0], c[1], c[5], c[4], centre);
            planes[3] = Face(c[2], c[3], c[7], c[6], centre);
            planes[4] = Face(c[0], c[1], c[3], c[2], centre);
            planes[5] = Face(c[4], c[5], c[7], c[6], centre);
        }

        // a face's plane: the normal from its diagonals, which reach the far plane, never from a near edge a corner's rounding turns
        private static Plane Face(Vec3 a, Vec3 b, Vec3 c, Vec3 d, Vec3 inside)
        {
            var n = Vec3.Cross(c - a, d - b).Normalized;
            var mid = a + ((b - a) + (c - a) + (d - a)) * 0.25f;
            var plane = new Plane { normal = n, distance = -Vec3.Dot(n, mid) };
            if (plane.GetDistanceToPoint(inside) < 0f) plane = new Plane { normal = n * -1f, distance = -plane.distance };
            return plane;
        }

        /// <summary>false when the box lies wholly outside one plane</summary>
        public static bool Intersects(Plane[] planes, Bounds bounds)
        {
            foreach (var p in planes)
            {
                float reach = MathF.Abs(p.normal.x) * bounds.extents.x + MathF.Abs(p.normal.y) * bounds.extents.y + MathF.Abs(p.normal.z) * bounds.extents.z;
                if (p.GetDistanceToPoint(bounds.center) + reach < 0f) return false;
            }
            return true;
        }
    }
}
