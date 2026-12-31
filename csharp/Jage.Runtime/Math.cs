// source: shoemake1985, eisele2021, own, manual 22 "Math"
using System;
using System.Runtime.InteropServices;

namespace Jage
{
    public partial struct Vec2 : IEquatable<Vec2>
    {
        public Vec2(float x, float y) { this.x = x; this.y = y; }
        public static Vec2 Zero => default;
        public static Vec2 One => new(1, 1);
        public static Vec2 operator +(Vec2 a, Vec2 b) => new(a.x + b.x, a.y + b.y);
        public static Vec2 operator -(Vec2 a, Vec2 b) => new(a.x - b.x, a.y - b.y);
        public static Vec2 operator -(Vec2 a) => new(-a.x, -a.y);
        public static Vec2 operator *(Vec2 a, float s) => new(a.x * s, a.y * s);
        public static Vec2 operator *(float s, Vec2 a) => new(a.x * s, a.y * s);
        public static Vec2 operator /(Vec2 a, float s) => new(a.x / s, a.y / s);
        public static bool operator ==(Vec2 a, Vec2 b) => a.x == b.x && a.y == b.y;
        public static bool operator !=(Vec2 a, Vec2 b) => !(a == b);
        public static float Dot(Vec2 a, Vec2 b) => a.x * b.x + a.y * b.y;
        public readonly float Length => MathF.Sqrt(x * x + y * y);
        public readonly Vec2 Normalized { get { float l = Length; return l > 0 ? this / l : default; } }
        public static Vec2 Lerp(Vec2 a, Vec2 b, float t) => a + (b - a) * t;
        public readonly bool Equals(Vec2 o) => this == o;
        public override readonly bool Equals(object? o) => o is Vec2 v && this == v;
        public override readonly int GetHashCode() => HashCode.Combine(x, y);
        public override readonly string ToString() => $"({x}, {y})";
    }

    public partial struct Vec3 : IEquatable<Vec3>
    {
        public Vec3(float x, float y, float z) { this.x = x; this.y = y; this.z = z; }
        public static Vec3 Zero => default;
        public static Vec3 One => new(1, 1, 1);
        /// <summary>World up (+Y) in JAGE's right-handed, Y-up coordinate system.</summary>
        public static Vec3 Up => new(0, 1, 0);
        /// <summary>Unit +Z axis (the default front of glTF and voxel models; an identity Camera looks along -Z).</summary>
        public static Vec3 Forward => new(0, 0, 1);
        /// <summary>World right (+X) in JAGE's right-handed, Y-up coordinate system.</summary>
        public static Vec3 Right => new(1, 0, 0);
        public static Vec3 operator +(Vec3 a, Vec3 b) => new(a.x + b.x, a.y + b.y, a.z + b.z);
        public static Vec3 operator -(Vec3 a, Vec3 b) => new(a.x - b.x, a.y - b.y, a.z - b.z);
        public static Vec3 operator -(Vec3 a) => new(-a.x, -a.y, -a.z);
        public static Vec3 operator *(Vec3 a, float s) => new(a.x * s, a.y * s, a.z * s);
        public static Vec3 operator *(float s, Vec3 a) => new(a.x * s, a.y * s, a.z * s);
        public static Vec3 operator *(Vec3 a, Vec3 b) => new(a.x * b.x, a.y * b.y, a.z * b.z);
        public static Vec3 operator /(Vec3 a, float s) => new(a.x / s, a.y / s, a.z / s);
        public static bool operator ==(Vec3 a, Vec3 b) => a.x == b.x && a.y == b.y && a.z == b.z;
        public static bool operator !=(Vec3 a, Vec3 b) => !(a == b);
        public static float Dot(Vec3 a, Vec3 b) => a.x * b.x + a.y * b.y + a.z * b.z;
        public static Vec3 Cross(Vec3 a, Vec3 b) => new(a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x);
        public static Vec3 Min(Vec3 a, Vec3 b) => new(MathF.Min(a.x, b.x), MathF.Min(a.y, b.y), MathF.Min(a.z, b.z));
        public static Vec3 Max(Vec3 a, Vec3 b) => new(MathF.Max(a.x, b.x), MathF.Max(a.y, b.y), MathF.Max(a.z, b.z));
        public static Vec3 Lerp(Vec3 a, Vec3 b, float t) => a + (b - a) * t;
        public static float Distance(Vec3 a, Vec3 b) => (a - b).Length;
        public readonly float LengthSquared => x * x + y * y + z * z;
        public readonly float Length => MathF.Sqrt(LengthSquared);
        public readonly Vec3 Normalized { get { float l = Length; return l > 0 ? this / l : default; } }
        public readonly bool Equals(Vec3 o) => this == o;
        public override readonly bool Equals(object? o) => o is Vec3 v && this == v;
        public override readonly int GetHashCode() => HashCode.Combine(x, y, z);
        public override readonly string ToString() => $"({x}, {y}, {z})";
    }

    public partial struct Vec4
    {
        public Vec4(float x, float y, float z, float w) { this.x = x; this.y = y; this.z = z; this.w = w; }
        public static Vec4 Zero => default;
        public static Vec4 One => new(1, 1, 1, 1);
        public static Vec4 operator +(Vec4 a, Vec4 b) => new(a.x + b.x, a.y + b.y, a.z + b.z, a.w + b.w);
        public static Vec4 operator -(Vec4 a, Vec4 b) => new(a.x - b.x, a.y - b.y, a.z - b.z, a.w - b.w);
        public static Vec4 operator *(Vec4 a, float s) => new(a.x * s, a.y * s, a.z * s, a.w * s);
        public static float Dot(Vec4 a, Vec4 b) => a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w;
    }

    public partial struct Quat
    {
        public Quat(float x, float y, float z, float w) { this.x = x; this.y = y; this.z = z; this.w = w; }
        public static Quat Identity => new(0, 0, 0, 1);
        public static Quat AxisAngle(Vec3 axis, float radians)
        {
            Vec3 a = axis.Normalized;
            float s = RoundedMath.Sin(radians * 0.5f);
            return new(a.x * s, a.y * s, a.z * s, RoundedMath.Cos(radians * 0.5f));
        }
        /// <summary>radians, applied Z then X then Y like the editor's euler display</summary>
        public static Quat Euler(float x, float y, float z) => AxisAngle(Vec3.Up, y) * AxisAngle(Vec3.Right, x) * AxisAngle(Vec3.Forward, z);
        public static Quat operator *(Quat a, Quat b) => new(
            a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
            a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
            a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
            a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z);
        public static Vec3 operator *(Quat q, Vec3 v)
        {
            var u = new Vec3(q.x, q.y, q.z);
            Vec3 t = 2f * Vec3.Cross(u, v);
            return v + q.w * t + Vec3.Cross(u, t);
        }
        public readonly Quat Conjugate => new(-x, -y, -z, w);
        public readonly Quat Normalized { get { float l = MathF.Sqrt(x * x + y * y + z * z + w * w); return l > 0 ? new(x / l, y / l, z / l, w / l) : Identity; } }
        public static Quat Slerp(Quat a, Quat b, float t)
        {
            float d = a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w;
            if (d < 0) { b = new(-b.x, -b.y, -b.z, -b.w); d = -d; }
            if (d > 0.9995f) return new Quat(a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t, a.w + (b.w - a.w) * t).Normalized;
            float th = RoundedMath.Acos(d), s = RoundedMath.Sin(th), wa = RoundedMath.Sin((1 - t) * th) / s, wb = RoundedMath.Sin(t * th) / s;
            return new(a.x * wa + b.x * wb, a.y * wa + b.y * wb, a.z * wa + b.z * wb, a.w * wa + b.w * wb);
        }
    }

    public partial struct Color
    {
        public Color(float r, float g, float b, float a = 1) { this.r = r; this.g = g; this.b = b; this.a = a; }
        public static Color White => new(1, 1, 1);
        public static Color Black => new(0, 0, 0);
        public static Color Clear => new(0, 0, 0, 0);
        public static Color operator +(Color a, Color b) => new(a.r + b.r, a.g + b.g, a.b + b.b, a.a + b.a);
        public static Color operator -(Color a, Color b) => new(a.r - b.r, a.g - b.g, a.b - b.b, a.a - b.a);
        public static Color operator *(Color c, float s) => new(c.r * s, c.g * s, c.b * s, c.a * s);
        public static Color operator *(Color a, Color b) => new(a.r * b.r, a.g * b.g, a.b * b.b, a.a * b.a);
        public static Color Lerp(Color a, Color b, float t) => new(a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t, a.a + (b.a - a.a) * t);
        public static implicit operator Color(Color32 c) => new(c.r / 255f, c.g / 255f, c.b / 255f, c.a / 255f);
    }

    public partial struct Vec3d
    {
        public Vec3d(double x, double y, double z) { this.x = x; this.y = y; this.z = z; }
        public static Vec3d operator +(Vec3d a, Vec3d b) => new(a.x + b.x, a.y + b.y, a.z + b.z);
        public static Vec3d operator -(Vec3d a, Vec3d b) => new(a.x - b.x, a.y - b.y, a.z - b.z);
        public static Vec3d operator *(Vec3d a, double s) => new(a.x * s, a.y * s, a.z * s);
        public static Vec3d operator /(Vec3d a, double s) => new(a.x / s, a.y / s, a.z / s);
        public static Vec3d operator -(Vec3d a) => new(-a.x, -a.y, -a.z);
        public readonly double Length => Math.Sqrt(x * x + y * y + z * z);
        public static implicit operator Vec3d(Vec3 v) => new(v.x, v.y, v.z);
        public static explicit operator Vec3(Vec3d v) => new((float)v.x, (float)v.y, (float)v.z);
    }

    public partial struct EntityRef : IEquatable<EntityRef>
    {
        public readonly bool Equals(EntityRef o) => id == o.id;
        public override readonly bool Equals(object? o) => o is EntityRef r && r.id == id;
        public override readonly int GetHashCode() => id.GetHashCode();
        public static bool operator ==(EntityRef a, EntityRef b) => a.id == b.id;
        public static bool operator !=(EntityRef a, EntityRef b) => a.id != b.id;
        public readonly uint Index => (uint)id;
        public readonly uint Generation => ((Entity)this).Generation;
    }

    [StructLayout(LayoutKind.Sequential)]
    public struct Color32
    {
        public byte r, g, b, a;
        public Color32(byte r, byte g, byte b, byte a) { this.r = r; this.g = g; this.b = b; this.a = a; }
        public static implicit operator Color32(Color c) => new(Byte(c.r), Byte(c.g), Byte(c.b), Byte(c.a));
        public static Color32 Lerp(Color32 a, Color32 b, float t) => new((byte)(a.r + (b.r - a.r) * t), (byte)(a.g + (b.g - a.g) * t), (byte)(a.b + (b.b - a.b) * t), (byte)(a.a + (b.a - a.a) * t));
        private static byte Byte(float v) => (byte)Math.Clamp(MathF.Round(v * 255f), 0f, 255f);
    }

    [StructLayout(LayoutKind.Sequential)]
    public struct Bounds
    {
        public Vec3 center, extents;
        public Bounds(Vec3 center, Vec3 size) { this.center = center; extents = size * 0.5f; }
        public readonly Vec3 Size => extents * 2f;
        public readonly Vec3 Min => center - extents;
        public readonly Vec3 Max => center + extents;
        public readonly bool Contains(Vec3 p) => p.x >= Min.x && p.x <= Max.x && p.y >= Min.y && p.y <= Max.y && p.z >= Min.z && p.z <= Max.z;
        public readonly bool Intersects(Bounds o) => Min.x <= o.Max.x && Max.x >= o.Min.x && Min.y <= o.Max.y && Max.y >= o.Min.y && Min.z <= o.Max.z && Max.z >= o.Min.z;
        /// <summary>the size grows by `amount` on every axis (the extents by half of it)</summary>
        public void Expand(float amount) => extents += new Vec3(amount * 0.5f, amount * 0.5f, amount * 0.5f);
        public void Expand(Vec3 amount) => extents += amount * 0.5f;
        public void Encapsulate(Vec3 p)
        {
            Vec3 lo = Vec3.Min(Min, p), hi = Vec3.Max(Max, p);
            center = (lo + hi) * 0.5f;
            extents = (hi - lo) * 0.5f;
        }
        public void Encapsulate(Bounds b)
        {
            Encapsulate(b.Min);
            Encapsulate(b.Max);
        }
        public readonly bool IntersectRay(Ray r, out float distance)
        {
            float tmin = 0, tmax = float.PositiveInfinity;
            Span<float> o = stackalloc float[] { r.origin.x, r.origin.y, r.origin.z };
            Span<float> d = stackalloc float[] { r.direction.x, r.direction.y, r.direction.z };
            Span<float> lo = stackalloc float[] { Min.x, Min.y, Min.z };
            Span<float> hi = stackalloc float[] { Max.x, Max.y, Max.z };
            for (int i = 0; i < 3; ++i)
            {
                if (MathF.Abs(d[i]) < 1e-12f) { if (o[i] < lo[i] || o[i] > hi[i]) { distance = 0; return false; } continue; }
                float t1 = (lo[i] - o[i]) / d[i], t2 = (hi[i] - o[i]) / d[i];
                tmin = MathF.Max(tmin, MathF.Min(t1, t2));
                tmax = MathF.Min(tmax, MathF.Max(t1, t2));
            }
            distance = tmin;
            return tmin <= tmax;
        }
    }

    [StructLayout(LayoutKind.Sequential)]
    public struct Rect
    {
        public float x, y, width, height;
        public Rect(float x, float y, float width, float height) { this.x = x; this.y = y; this.width = width; this.height = height; }
        public Vec2 Position { readonly get => new(x, y); set { x = value.x; y = value.y; } }
        public Vec2 Size { readonly get => new(width, height); set { width = value.x; height = value.y; } }
        public readonly Vec2 Min => new(x, y);
        public readonly Vec2 Max => new(x + width, y + height);
        public readonly Vec2 Center => new(x + width * 0.5f, y + height * 0.5f);
        public readonly bool Contains(Vec2 p) => p.x >= x && p.x < x + width && p.y >= y && p.y < y + height;
        public readonly bool Overlaps(Rect o) => x < o.x + o.width && o.x < x + width && y < o.y + o.height && o.y < y + height;
    }

    /// <summary>A rectangle in whole pixels: x, y, width and height</summary>
    [StructLayout(LayoutKind.Sequential)]
    public struct RectInt
    {
        public int x, y, width, height;
        public RectInt(int x, int y, int width, int height) { this.x = x; this.y = y; this.width = width; this.height = height; }
        public readonly Int2 Min => new(x, y);
        public readonly Int2 Max => new(x + width, y + height);
        public readonly bool Contains(Int2 p) => p.x >= x && p.x < x + width && p.y >= y && p.y < y + height;
    }

    [StructLayout(LayoutKind.Sequential)]
    public struct Ray
    {
        public Vec3 origin, direction;
        public Ray(Vec3 origin, Vec3 direction) { this.origin = origin; this.direction = direction.Normalized; }
        public readonly Vec3 GetPoint(float distance) => origin + direction * distance;
    }

    [StructLayout(LayoutKind.Sequential)]
    public struct Plane
    {
        public Vec3 normal;
        public float distance;
        public Plane(Vec3 normal, Vec3 point) { this.normal = normal.Normalized; distance = -Vec3.Dot(this.normal, point); }
        public readonly float GetDistanceToPoint(Vec3 p) => Vec3.Dot(normal, p) + distance;
        public readonly bool GetSide(Vec3 p) => GetDistanceToPoint(p) > 0;
        public readonly bool Raycast(Ray r, out float enter)
        {
            float d = Vec3.Dot(r.direction, normal);
            if (MathF.Abs(d) < 1e-12f) { enter = 0; return false; }
            enter = -(Vec3.Dot(r.origin, normal) + distance) / d;
            return enter > 0;
        }
    }
}
