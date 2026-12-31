// Component arithmetic and reductions. source: own, manual 22 "Math"
using System;

namespace Jage
{
    /// <summary>The componentwise helpers over every vector width and the double vectors: fmod, the component sums and extremes, and the all/any comparisons.</summary>
    public static partial class Maths
    {
        public static Vec2 Mod(Vec2 x, Vec2 y) => new(x.x % y.x, x.y % y.y);
        public static Vec3 Mod(Vec3 x, Vec3 y) => new(x.x % y.x, x.y % y.y, x.z % y.z);
        public static Vec4 Mod(Vec4 x, Vec4 y) => new(x.x % y.x, x.y % y.y, x.z % y.z, x.w % y.w);
        public static Vec2 Mod(Vec2 x, float y) => new(x.x % y, x.y % y);
        public static Vec3 Mod(Vec3 x, float y) => new(x.x % y, x.y % y, x.z % y);
        public static Vec4 Mod(Vec4 x, float y) => new(x.x % y, x.y % y, x.z % y, x.w % y);
        public static Vec2d Mod(Vec2d x, Vec2d y) => new(x.x % y.x, x.y % y.y);
        public static Vec2d Mod(Vec2d x, double y) => new(x.x % y, x.y % y);

        public static float CSum(Vec4 v) => v.x + v.y + v.z + v.w;
        public static float CMax(Vec4 v) => MathF.Max(MathF.Max(v.x, v.y), MathF.Max(v.z, v.w));
        public static float CMin(Vec4 v) => MathF.Min(MathF.Min(v.x, v.y), MathF.Min(v.z, v.w));
        public static double CSum(Vec2d v) => v.x + v.y;
        public static double CMax(Vec2d v) => Math.Max(v.x, v.y);
        public static double CMin(Vec2d v) => Math.Min(v.x, v.y);
        public static int CSum(Int3 v) => v.x + v.y + v.z;
        public static int CMax(Int3 v) => Math.Max(v.x, Math.Max(v.y, v.z));
        public static int CMin(Int3 v) => Math.Min(v.x, Math.Min(v.y, v.z));

        public static bool AnyLess(Vec4 a, Vec4 b) => a.x < b.x || a.y < b.y || a.z < b.z || a.w < b.w;
        public static bool AllLess(Vec4 a, Vec4 b) => a.x < b.x && a.y < b.y && a.z < b.z && a.w < b.w;
        public static bool AnyLessOrEqual(Vec4 a, Vec4 b) => a.x <= b.x || a.y <= b.y || a.z <= b.z || a.w <= b.w;
        public static bool AllLessOrEqual(Vec4 a, Vec4 b) => a.x <= b.x && a.y <= b.y && a.z <= b.z && a.w <= b.w;
        public static bool AnyEqual(Vec4 a, Vec4 b) => a.x == b.x || a.y == b.y || a.z == b.z || a.w == b.w;
        public static bool AllNotEqual(Vec4 a, Vec4 b) => a.x != b.x && a.y != b.y && a.z != b.z && a.w != b.w;
        public static bool AnyNonZero(Vec4 v) => v.x != 0 || v.y != 0 || v.z != 0 || v.w != 0;
        public static bool AllNonZero(Vec4 v) => v.x != 0 && v.y != 0 && v.z != 0 && v.w != 0;
        public static bool AnyLess(Vec2d a, Vec2d b) => a.x < b.x || a.y < b.y;
        public static bool AllLess(Vec2d a, Vec2d b) => a.x < b.x && a.y < b.y;
        public static bool AnyLessOrEqual(Vec2d a, Vec2d b) => a.x <= b.x || a.y <= b.y;
        public static bool AllLessOrEqual(Vec2d a, Vec2d b) => a.x <= b.x && a.y <= b.y;
        public static bool AnyEqual(Vec2d a, Vec2d b) => a.x == b.x || a.y == b.y;
        public static bool AllNotEqual(Vec2d a, Vec2d b) => a.x != b.x && a.y != b.y;
        public static bool AnyNonZero(Vec2d v) => v.x != 0 || v.y != 0;
        public static bool AllNonZero(Vec2d v) => v.x != 0 && v.y != 0;
        public static bool AnyLess(Int3 a, Int3 b) => a.x < b.x || a.y < b.y || a.z < b.z;
        public static bool AllLess(Int3 a, Int3 b) => a.x < b.x && a.y < b.y && a.z < b.z;
        public static bool AnyLessOrEqual(Int3 a, Int3 b) => a.x <= b.x || a.y <= b.y || a.z <= b.z;
        public static bool AllLessOrEqual(Int3 a, Int3 b) => a.x <= b.x && a.y <= b.y && a.z <= b.z;
        public static bool AnyEqual(Int3 a, Int3 b) => a.x == b.x || a.y == b.y || a.z == b.z;
        public static bool AllNotEqual(Int3 a, Int3 b) => a.x != b.x && a.y != b.y && a.z != b.z;
    }
}
