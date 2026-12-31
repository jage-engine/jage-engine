using System;
using System.Numerics;
using System.Runtime.CompilerServices;

namespace Jage
{
    // Scalar and componentwise math over the Jage value types (HLSL names in .NET casing): what gameplay code needs beyond System.MathF.
    internal static unsafe class DeterministicMath
    {
        private static Native.JageApi* Api => Engine.Attached ? Engine.Api : throw new InvalidOperationException("Simulation math requires the engine.");
        // source: own, manual 22 "Math"
        public static double Sin(double x) => Api->jage_math_sin(x);
        // source: own, manual 22 "Math"
        public static double Cos(double x) => Api->jage_math_cos(x);
        // source: own, manual 22 "Math"
        public static double Tan(double x) => Api->jage_math_tan(x);
        // source: own, manual 22 "Math"
        public static double Asin(double x) => Api->jage_math_asin(x);
        // source: own, manual 22 "Math"
        public static double Acos(double x) => Api->jage_math_acos(x);
        // source: own, manual 22 "Math"
        public static double Atan(double x) => Api->jage_math_atan(x);
        // source: own, manual 22 "Math"
        public static double Atan2(double y, double x) => Api->jage_math_atan2(y, x);
        // source: own, manual 22 "Math"
        public static double Pow(double x, double y) => Api->jage_math_pow(x, y);
        // source: own, manual 22 "Math"
        public static double Exp(double x) => Api->jage_math_exp(x);
        // source: own, manual 22 "Math"
        public static double Log(double x) => Api->jage_math_log(x);
        // source: own, manual 22 "Math"
        public static double Log2(double x) => Api->jage_math_log2(x);
    }

    internal static class RoundedMath
    {
        // source: own, manual 22 "Math"
        public static float Sin(float x) => (float)DeterministicMath.Sin(x);
        // source: own, manual 22 "Math"
        public static float Cos(float x) => (float)DeterministicMath.Cos(x);
        // source: own, manual 22 "Math"
        public static float Tan(float x) => (float)DeterministicMath.Tan(x);
        // source: own, manual 22 "Math"
        public static float Asin(float x) => (float)DeterministicMath.Asin(x);
        // source: own, manual 22 "Math"
        public static float Acos(float x) => (float)DeterministicMath.Acos(x);
        // source: own, manual 22 "Math"
        public static float Atan(float x) => (float)DeterministicMath.Atan(x);
        // source: own, manual 22 "Math"
        public static float Atan2(float y, float x) => (float)DeterministicMath.Atan2(y, x);
        // source: own, manual 22 "Math"
        public static float Pow(float x, float y) => (float)DeterministicMath.Pow(x, y);
        // source: own, manual 22 "Math"
        public static float Exp(float x) => (float)DeterministicMath.Exp(x);
        // source: own, manual 22 "Math"
        public static float Log(float x) => (float)DeterministicMath.Log(x);
        // source: own, manual 22 "Math"
        public static float Log2(float x) => (float)DeterministicMath.Log2(x);
    }

    public static partial class Maths
    {
        public const float Epsilon = 1.1920929e-7f;
        public const float FloatMinNormal = 1.17549435e-38f;

        // Scalar and component operations. source: own, manual 22 "Math"
        public static float Min(float a, float b) => MathF.Min(a, b);
        // Scalar and component operations. source: own, manual 22 "Math"
        public static double Min(double a, double b) => Math.Min(a, b);
        // Scalar and component operations. source: own, manual 22 "Math"
        public static int Min(int a, int b) => Math.Min(a, b);
        // Scalar and component operations. source: own, manual 22 "Math"
        public static uint Min(uint a, uint b) => Math.Min(a, b);
        // Scalar and component operations. source: own, manual 22 "Math"
        public static long Min(long a, long b) => Math.Min(a, b);
        // Scalar and component operations. source: own, manual 22 "Math"
        public static Vec2 Min(Vec2 a, Vec2 b) => new(MathF.Min(a.x, b.x), MathF.Min(a.y, b.y));
        // Scalar and component operations. source: own, manual 22 "Math"
        public static Vec3 Min(Vec3 a, Vec3 b) => Vec3.Min(a, b);
        // Scalar and component operations. source: own, manual 22 "Math"
        public static Vec4 Min(Vec4 a, Vec4 b) => new(MathF.Min(a.x, b.x), MathF.Min(a.y, b.y), MathF.Min(a.z, b.z), MathF.Min(a.w, b.w));
        // Scalar and component operations. source: own, manual 22 "Math"
        public static Int2 Min(Int2 a, Int2 b) => new(Math.Min(a.x, b.x), Math.Min(a.y, b.y));
        // Scalar and component operations. source: own, manual 22 "Math"
        public static float Min(float a, float b, float c, params float[] more) { float m = MathF.Min(a, MathF.Min(b, c)); foreach (var x in more) m = MathF.Min(m, x); return m; }
        // Scalar and component operations. source: own, manual 22 "Math"
        public static int Min(int a, int b, int c, params int[] more) { int m = Math.Min(a, Math.Min(b, c)); foreach (var x in more) m = Math.Min(m, x); return m; }
        // Scalar and component operations. source: own, manual 22 "Math"
        public static Vec2d Min(Vec2d a, Vec2d b) => new(Math.Min(a.x, b.x), Math.Min(a.y, b.y));
        // Scalar and component operations. source: own, manual 22 "Math"
        public static Int3 Min(Int3 a, Int3 b) => new(Math.Min(a.x, b.x), Math.Min(a.y, b.y), Math.Min(a.z, b.z));

        // Scalar and component operations. source: own, manual 22 "Math"
        public static float Max(float a, float b) => MathF.Max(a, b);
        // Scalar and component operations. source: own, manual 22 "Math"
        public static double Max(double a, double b) => Math.Max(a, b);
        // Scalar and component operations. source: own, manual 22 "Math"
        public static int Max(int a, int b) => Math.Max(a, b);
        // Scalar and component operations. source: own, manual 22 "Math"
        public static uint Max(uint a, uint b) => Math.Max(a, b);
        // Scalar and component operations. source: own, manual 22 "Math"
        public static long Max(long a, long b) => Math.Max(a, b);
        // Scalar and component operations. source: own, manual 22 "Math"
        public static Vec2 Max(Vec2 a, Vec2 b) => new(MathF.Max(a.x, b.x), MathF.Max(a.y, b.y));
        // Scalar and component operations. source: own, manual 22 "Math"
        public static Vec3 Max(Vec3 a, Vec3 b) => Vec3.Max(a, b);
        // Scalar and component operations. source: own, manual 22 "Math"
        public static Vec4 Max(Vec4 a, Vec4 b) => new(MathF.Max(a.x, b.x), MathF.Max(a.y, b.y), MathF.Max(a.z, b.z), MathF.Max(a.w, b.w));
        // Scalar and component operations. source: own, manual 22 "Math"
        public static Int2 Max(Int2 a, Int2 b) => new(Math.Max(a.x, b.x), Math.Max(a.y, b.y));
        // Scalar and component operations. source: own, manual 22 "Math"
        public static float Max(float a, float b, float c, params float[] more) { float m = MathF.Max(a, MathF.Max(b, c)); foreach (var x in more) m = MathF.Max(m, x); return m; }
        // Scalar and component operations. source: own, manual 22 "Math"
        public static int Max(int a, int b, int c, params int[] more) { int m = Math.Max(a, Math.Max(b, c)); foreach (var x in more) m = Math.Max(m, x); return m; }
        // Scalar and component operations. source: own, manual 22 "Math"
        public static Vec2d Max(Vec2d a, Vec2d b) => new(Math.Max(a.x, b.x), Math.Max(a.y, b.y));
        // Scalar and component operations. source: own, manual 22 "Math"
        public static Int3 Max(Int3 a, Int3 b) => new(Math.Max(a.x, b.x), Math.Max(a.y, b.y), Math.Max(a.z, b.z));

        // Scalar and component operations. source: own, manual 22 "Math"
        /// <summary>the bounds' order is not checked: min(max(x, lo), hi), as in HLSL</summary>
        public static float Clamp(float x, float lo, float hi) => MathF.Min(MathF.Max(x, lo), hi);
        // Scalar and component operations. source: own, manual 22 "Math"
        public static double Clamp(double x, double lo, double hi) => Math.Min(Math.Max(x, lo), hi);
        // Scalar and component operations. source: own, manual 22 "Math"
        public static int Clamp(int x, int lo, int hi) => Math.Min(Math.Max(x, lo), hi);
        // Scalar and component operations. source: own, manual 22 "Math"
        public static uint Clamp(uint x, uint lo, uint hi) => Math.Min(Math.Max(x, lo), hi);
        // Scalar and component operations. source: own, manual 22 "Math"
        public static long Clamp(long x, long lo, long hi) => Math.Min(Math.Max(x, lo), hi);
        // Scalar and component operations. source: own, manual 22 "Math"
        public static Vec2 Clamp(Vec2 x, Vec2 lo, Vec2 hi) => Min(Max(x, lo), hi);
        // Scalar and component operations. source: own, manual 22 "Math"
        public static Vec3 Clamp(Vec3 x, Vec3 lo, Vec3 hi) => Min(Max(x, lo), hi);
        // Scalar and component operations. source: own, manual 22 "Math"
        public static Int2 Clamp(Int2 x, Int2 lo, Int2 hi) => Min(Max(x, lo), hi);
        // Scalar and component operations. source: own, manual 22 "Math"
        public static Int3 Clamp(Int3 x, Int3 lo, Int3 hi) => Min(Max(x, lo), hi);

        // Scalar and component operations. source: own, manual 22 "Math"
        public static float Saturate(float x) => Clamp(x, 0f, 1f);
        // Scalar and component operations. source: own, manual 22 "Math"
        public static double Saturate(double x) => Clamp(x, 0.0, 1.0);
        // Scalar and component operations. source: own, manual 22 "Math"
        public static Vec2 Saturate(Vec2 x) => new(Saturate(x.x), Saturate(x.y));
        // Scalar and component operations. source: own, manual 22 "Math"
        public static Vec3 Saturate(Vec3 x) => new(Saturate(x.x), Saturate(x.y), Saturate(x.z));
        // Scalar and component operations. source: own, manual 22 "Math"
        public static Vec4 Saturate(Vec4 x) => new(Saturate(x.x), Saturate(x.y), Saturate(x.z), Saturate(x.w));

        // Linear interpolation. source: own, manual 22 "Math"
        public static float Lerp(float a, float b, float t) => a + (b - a) * t;
        // Linear interpolation. source: own, manual 22 "Math"
        public static double Lerp(double a, double b, double t) => a + (b - a) * t;
        // Linear interpolation. source: own, manual 22 "Math"
        public static Vec2 Lerp(Vec2 a, Vec2 b, float t) => a + (b - a) * t;
        // Linear interpolation. source: own, manual 22 "Math"
        public static Vec3 Lerp(Vec3 a, Vec3 b, float t) => a + (b - a) * t;
        // Linear interpolation. source: own, manual 22 "Math"
        public static Vec4 Lerp(Vec4 a, Vec4 b, float t) => a + (b - a) * t;
        // Linear interpolation. source: own, manual 22 "Math"
        public static Vec3 Lerp(Vec3 a, Vec3 b, Vec3 t) => a + (b - a) * t;
        // Linear interpolation. source: own, manual 22 "Math"
        public static Vec2 Lerp(Vec2 a, Vec2 b, Vec2 t) => a + (b - a) * t;
        // Linear interpolation. source: own, manual 22 "Math"
        public static Vec4 Lerp(Vec4 a, Vec4 b, Vec4 t) => a + (b - a) * t;
        // Vector algebra. source: own, manual 22 "Math"
        public static float Dot(Quat a, Quat b) => a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w;
        // Linear interpolation. source: own, manual 22 "Math"
        public static Vec2d Lerp(Vec2d a, Vec2d b, double t) => a + (b - a) * t;
        // Linear interpolation. source: own, manual 22 "Math"
        public static Color Lerp(Color a, Color b, float t) => Color.Lerp(a, b, t);
        // Linear interpolation. source: own, manual 22 "Math"
        public static float Unlerp(float a, float b, float x) => (x - a) / (b - a);
        // Linear interpolation. source: own, manual 22 "Math"
        public static double Unlerp(double a, double b, double x) => (x - a) / (b - a);
        // Linear interpolation. source: own, manual 22 "Math"
        public static float Remap(float a, float b, float c, float d, float x) => Lerp(c, d, Unlerp(a, b, x));
        // Cubic interpolation. source: own, manual 22 "Math"
        public static float Smoothstep(float a, float b, float x)
        {
            float t = Saturate((x - a) / (b - a));
            return t * t * (3f - 2f * t);
        }
        // Cubic interpolation. source: own, manual 22 "Math"
        public static double Smoothstep(double a, double b, double x)
        {
            double t = Saturate((x - a) / (b - a));
            return t * t * (3.0 - 2.0 * t);
        }
        // Scalar and component operations. source: own, manual 22 "Math"
        public static float Step(float edge, float x) => x >= edge ? 1f : 0f;
        // Component tests. source: own, manual 22 "Math"
        public static float Select(float a, float b, bool c) => c ? b : a;
        // Component tests. source: own, manual 22 "Math"
        public static int Select(int a, int b, bool c) => c ? b : a;
        // Component tests. source: own, manual 22 "Math"
        public static Vec3 Select(Vec3 a, Vec3 b, bool c) => c ? b : a;
        // Component tests. source: own, manual 22 "Math"
        /// <summary>per component: b where c holds, else a</summary>
        public static Vec2 Select(Vec2 a, Vec2 b, Bool2 c) => new(c.x ? b.x : a.x, c.y ? b.y : a.y);
        // Component tests. source: own, manual 22 "Math"
        public static Vec3 Select(Vec3 a, Vec3 b, Bool3 c) => new(c.x ? b.x : a.x, c.y ? b.y : a.y, c.z ? b.z : a.z);
        // Component tests. source: own, manual 22 "Math"
        public static Vec4 Select(Vec4 a, Vec4 b, Bool4 c) => new(c.x ? b.x : a.x, c.y ? b.y : a.y, c.z ? b.z : a.z, c.w ? b.w : a.w);
        // Component tests. source: own, manual 22 "Math"
        public static bool Any(Bool2 c) => c.x || c.y;
        // Component tests. source: own, manual 22 "Math"
        public static bool Any(Bool3 c) => c.x || c.y || c.z;
        // Component tests. source: own, manual 22 "Math"
        public static bool Any(Bool4 c) => c.x || c.y || c.z || c.w;
        // Component tests. source: own, manual 22 "Math"
        public static bool All(Bool2 c) => c.x && c.y;
        // Component tests. source: own, manual 22 "Math"
        public static bool All(Bool3 c) => c.x && c.y && c.z;
        // Component tests. source: own, manual 22 "Math"
        public static bool All(Bool4 c) => c.x && c.y && c.z && c.w;
        // source: own, manual 22 "Math"
        public static float Exp2(float x) => RoundedMath.Pow(2f, x);
        // Scalar and component operations. source: own, manual 22 "Math"
        public static Vec2 Exp2(Vec2 v) => new(Exp2(v.x), Exp2(v.y));
        // Scalar and component operations. source: own, manual 22 "Math"
        public static Vec3 Exp2(Vec3 v) => new(Exp2(v.x), Exp2(v.y), Exp2(v.z));

        // Scalar and component operations. source: own, manual 22 "Math"
        public static float Abs(float x) => MathF.Abs(x);
        // Scalar and component operations. source: own, manual 22 "Math"
        public static double Abs(double x) => Math.Abs(x);
        // Scalar and component operations. source: own, manual 22 "Math"
        public static int Abs(int x) => Math.Abs(x);
        // Scalar and component operations. source: own, manual 22 "Math"
        public static long Abs(long x) => Math.Abs(x);
        // Scalar and component operations. source: own, manual 22 "Math"
        public static Vec2 Abs(Vec2 v) => new(MathF.Abs(v.x), MathF.Abs(v.y));
        // Scalar and component operations. source: own, manual 22 "Math"
        public static Vec3 Abs(Vec3 v) => new(MathF.Abs(v.x), MathF.Abs(v.y), MathF.Abs(v.z));
        // Scalar and component operations. source: own, manual 22 "Math"
        public static Vec4 Abs(Vec4 v) => new(MathF.Abs(v.x), MathF.Abs(v.y), MathF.Abs(v.z), MathF.Abs(v.w));
        // Scalar and component operations. source: own, manual 22 "Math"
        public static bool IsFinite(float v) => float.IsFinite(v);
        // Scalar and component operations. source: own, manual 22 "Math"
        public static bool IsFinite(double v) => double.IsFinite(v);
        // Scalar and component operations. source: own, manual 22 "Math"
        public static Bool2 IsFinite(Vec2 v) => new(IsFinite(v.x), IsFinite(v.y));
        // Scalar and component operations. source: own, manual 22 "Math"
        public static Bool3 IsFinite(Vec3 v) => new(IsFinite(v.x), IsFinite(v.y), IsFinite(v.z));
        // Scalar and component operations. source: own, manual 22 "Math"
        public static Bool4 IsFinite(Vec4 v) => new(IsFinite(v.x), IsFinite(v.y), IsFinite(v.z), IsFinite(v.w));
        // Scalar and component operations. source: own, manual 22 "Math"
        public static Bool2 IsFinite(Vec2d v) => new(IsFinite(v.x), IsFinite(v.y));
        // Scalar and component operations. source: own, manual 22 "Math"
        public static Bool3 IsFinite(Vec3d v) => new(IsFinite(v.x), IsFinite(v.y), IsFinite(v.z));
        // Scalar and component operations. source: own, manual 22 "Math"
        public static Int2 Abs(Int2 v) => new(Math.Abs(v.x), Math.Abs(v.y));
        // Scalar and component operations. source: own, manual 22 "Math"
        public static float Sign(float x) => x > 0f ? 1f : x < 0f ? -1f : 0f;
        // Scalar and component operations. source: own, manual 22 "Math"
        public static double Sign(double x) => x > 0.0 ? 1.0 : x < 0.0 ? -1.0 : 0.0;
        // Scalar and component operations. source: own, manual 22 "Math"
        public static int Sign(int x) => Math.Sign(x);
        // Scalar and component operations. source: own, manual 22 "Math"
        public static Vec2 Sign(Vec2 v) => new(Sign(v.x), Sign(v.y));
        // Scalar and component operations. source: own, manual 22 "Math"
        public static Vec3 Sign(Vec3 v) => new(Sign(v.x), Sign(v.y), Sign(v.z));
        // source: own, manual 22 "Math"
        /// <summary>1 for zero, the convention of game math libraries that never return 0 here</summary>
        public static float SignOrOne(float x) => x >= 0f ? 1f : -1f;

        // Scalar and component operations. source: own, manual 22 "Math"
        public static float Floor(float x) => MathF.Floor(x);
        // Scalar and component operations. source: own, manual 22 "Math"
        public static float Square(float x) => x * x;
        // Scalar and component operations. source: own, manual 22 "Math"
        public static double Square(double x) => x * x;
        // Scalar and component operations. source: own, manual 22 "Math"
        public static int Square(int x) => x * x;
        // Scalar and component operations. source: own, manual 22 "Math"
        public static Vec2 Square(Vec2 v) => new(v.x * v.x, v.y * v.y);
        // Scalar and component operations. source: own, manual 22 "Math"
        public static Vec3 Square(Vec3 v) => new(v.x * v.x, v.y * v.y, v.z * v.z);
        // Scalar and component operations. source: own, manual 22 "Math"
        public static double Floor(double x) => Math.Floor(x);
        // Scalar and component operations. source: own, manual 22 "Math"
        public static Vec2 Floor(Vec2 v) => new(MathF.Floor(v.x), MathF.Floor(v.y));
        // Scalar and component operations. source: own, manual 22 "Math"
        public static Vec3 Floor(Vec3 v) => new(MathF.Floor(v.x), MathF.Floor(v.y), MathF.Floor(v.z));
        // Scalar and component operations. source: own, manual 22 "Math"
        public static float Ceil(float x) => MathF.Ceiling(x);
        // Scalar and component operations. source: own, manual 22 "Math"
        public static double Ceil(double x) => Math.Ceiling(x);
        // Scalar and component operations. source: own, manual 22 "Math"
        public static Vec2 Ceil(Vec2 v) => new(MathF.Ceiling(v.x), MathF.Ceiling(v.y));
        // Scalar and component operations. source: own, manual 22 "Math"
        public static Vec3 Ceil(Vec3 v) => new(MathF.Ceiling(v.x), MathF.Ceiling(v.y), MathF.Ceiling(v.z));
        // Scalar and component operations. source: own, manual 22 "Math"
        public static float Round(float x) => MathF.Round(x);
        // Scalar and component operations. source: own, manual 22 "Math"
        public static double Round(double x) => Math.Round(x);
        // Scalar and component operations. source: own, manual 22 "Math"
        public static Vec2 Round(Vec2 v) => new(MathF.Round(v.x), MathF.Round(v.y));
        // Scalar and component operations. source: own, manual 22 "Math"
        public static Vec3 Round(Vec3 v) => new(MathF.Round(v.x), MathF.Round(v.y), MathF.Round(v.z));
        // Scalar and component operations. source: own, manual 22 "Math"
        public static Vec2d Round(Vec2d v) => new(Math.Round(v.x), Math.Round(v.y));
        // Scalar and component operations. source: own, manual 22 "Math"
        public static Vec2d Floor(Vec2d v) => new(Math.Floor(v.x), Math.Floor(v.y));
        // Scalar and component operations. source: own, manual 22 "Math"
        public static Vec2d Ceil(Vec2d v) => new(Math.Ceiling(v.x), Math.Ceiling(v.y));
        // Scalar and component operations. source: own, manual 22 "Math"
        public static Vec2d Abs(Vec2d v) => new(Math.Abs(v.x), Math.Abs(v.y));
        // Scalar and component operations. source: own, manual 22 "Math"
        public static float Trunc(float x) => MathF.Truncate(x);
        // Scalar and component operations. source: own, manual 22 "Math"
        public static double Trunc(double x) => Math.Truncate(x);
        // Scalar and component operations. source: own, manual 22 "Math"
        public static float Frac(float x) => x - MathF.Floor(x);
        // Scalar and component operations. source: own, manual 22 "Math"
        public static double Frac(double x) => x - Math.Floor(x);
        // Scalar and component operations. source: own, manual 22 "Math"
        public static Vec2 Frac(Vec2 v) => new(Frac(v.x), Frac(v.y));
        // Scalar and component operations. source: own, manual 22 "Math"
        public static Vec3 Frac(Vec3 v) => new(Frac(v.x), Frac(v.y), Frac(v.z));
        // Scalar and component operations. source: own, manual 22 "Math"
        public static float Mod(float x, float y) => x % y;
        // Scalar and component operations. source: own, manual 22 "Math"
        public static double Mod(double x, double y) => x % y;
        // Scalar and component operations. source: own, manual 22 "Math"
        public static float Modf(float x, out float integral) { integral = MathF.Truncate(x); return x - integral; }
        // source: own, manual 22 "Math"
        /// <summary>the floored remainder of t by length, in [0, length] closed at both ends; 0 for an empty, negative or NaN length (manual 22, "Math")</summary>
        public static float Repeat(float t, float length)
        {
            if (!(length > 0f)) return 0f;
            float rest = t - length * MathF.Floor(t / length);
            return rest < 0f ? 0f : rest > length ? length : rest;
        }
        // source: own, manual 22 "Math"
        /// <summary>a triangle wave of period 2 length, up from 0 to length and back down; 0 for an empty, negative or NaN length</summary>
        public static float PingPong(float t, float length)
        {
            if (!(length > 0f)) return 0f;
            float phase = Repeat(t, 2f * length);
            return phase <= length ? phase : 2f * length - phase;
        }
        // source: own, manual 22 "Math"
        /// <summary>an empty, reversed or NaN range gives min</summary>
        public static int Wrap(int x, int min, int max) { if (max <= min) return min; long range = (long)max - min; long r = ((long)x - min) % range; return (int)((r < 0 ? r + range : r) + min); }
        // source: own, manual 22 "Math"
        public static float Wrap(float x, float min, float max) { float range = max - min; if (!(range > 0f)) return min; float r = (x - min) % range; return (r < 0 ? r + range : r) + min; }
        // Step limited by distance. source: own, manual 22 "Math"
        public static float MoveTowards(float current, float target, float maxDelta) => MathF.Abs(target - current) <= maxDelta ? target : current + Sign(target - current) * maxDelta;
        // Step limited by distance. source: own, manual 22 "Math"
        public static Vec3 MoveTowards(Vec3 current, Vec3 target, float maxDelta)
        {
            Vec3 d = target - current;
            float l = d.Length;
            return l <= maxDelta || l == 0f ? target : current + d / l * maxDelta;
        }
        // source: own, manual 22 "Math"
        public static float DeltaAngleDegrees(float current, float target)
        {
            float d = Repeat(target - current, 360f);
            return d > 180f ? d - 360f : d;
        }
        // source: potts2016, own, manual 22 "Math"
        /// <summary>a critically damped spring of frequency 2 / smoothTime (Lowe, Game Programming Gems 4, 2004, 1.10, equations 4 and 5)</summary>
        public static float SmoothDamp(float current, float target, ref float velocity, float smoothTime, float maxSpeed, float deltaTime)
        {
            if (deltaTime == 0f) return current;
            float omega = 2f / MathF.Max(smoothTime, 1e-4f);
            float y = omega * deltaTime;
            float decay = 1f / (1f + y + 0.48f * y * y + 0.235f * y * y * y);
            float reach = maxSpeed * MathF.Max(smoothTime, 1e-4f);
            float offset = Clamp(current - target, -reach, reach);
            float aim = current - offset;
            float kick = (velocity + omega * offset) * deltaTime;
            float next = aim + (offset + kick) * decay;
            velocity = (velocity - omega * kick) * decay;
            if ((target > current && next > target) || (target < current && next < target))
            {
                velocity = 0f;
                return target;
            }
            return next;
        }
        // source: potts2016, own, manual 22 "Math"
        /// <summary>the target taken the shorter way round, in degrees (Scripting API, Mathf.SmoothDampAngle)</summary>
        public static float SmoothDampAngle(float current, float target, ref float velocity, float smoothTime, float maxSpeed, float deltaTime) =>
            SmoothDamp(current, current + DeltaAngleDegrees(current, target), ref velocity, smoothTime, maxSpeed, deltaTime);
        // source: own, manual 22 "Math"
        /// <summary>equal within four float epsilons of the larger magnitude, and never stricter than 1e-6 (manual 22, "Math")</summary>
        public static bool Approximately(float a, float b) => MathF.Abs(a - b) <= MathF.Max(1e-6f, 4f * Epsilon * MathF.Max(MathF.Abs(a), MathF.Abs(b)));

        // Scalar and component operations. source: own, manual 22 "Math"
        public static float Sqrt(float x) => MathF.Sqrt(x);
        // Scalar and component operations. source: own, manual 22 "Math"
        public static double Sqrt(double x) => Math.Sqrt(x);
        // Scalar and component operations. source: own, manual 22 "Math"
        public static float Rsqrt(float x) => 1f / MathF.Sqrt(x);
        // source: own, manual 22 "Math"
        public static float Pow(float x, float y) => RoundedMath.Pow(x, y);
        // source: own, manual 22 "Math"
        public static double Pow(double x, double y) => DeterministicMath.Pow(x, y);
        // source: own, manual 22 "Math"
        public static Vec2 Pow(Vec2 x, Vec2 y) => new(RoundedMath.Pow(x.x, y.x), RoundedMath.Pow(x.y, y.y));
        // source: own, manual 22 "Math"
        public static Vec3 Pow(Vec3 x, Vec3 y) => new(RoundedMath.Pow(x.x, y.x), RoundedMath.Pow(x.y, y.y), RoundedMath.Pow(x.z, y.z));
        // source: own, manual 22 "Math"
        public static float Exp(float x) => RoundedMath.Exp(x);
        // source: own, manual 22 "Math"
        public static double Exp(double x) => DeterministicMath.Exp(x);
        // source: own, manual 22 "Math"
        public static float Log(float x) => RoundedMath.Log(x);
        // source: own, manual 22 "Math"
        public static float Log2(float x) => RoundedMath.Log2(x);
        // source: own, manual 22 "Math"
        public static double Log2(double x) => DeterministicMath.Log2(x);
        // Scalar and component operations. source: own, manual 22 "Math"
        public static int Log2(int x) => BitOperations.Log2((uint)x);
        // source: own, manual 22 "Math"
        public static double Log(double x) => DeterministicMath.Log(x);
        // source: own, manual 22 "Math"
        public static float Sin(float x) => RoundedMath.Sin(x);
        // source: own, manual 22 "Math"
        public static double Sin(double x) => DeterministicMath.Sin(x);
        // source: own, manual 22 "Math"
        public static float Cos(float x) => RoundedMath.Cos(x);
        // source: own, manual 22 "Math"
        public static double Cos(double x) => DeterministicMath.Cos(x);
        // source: own, manual 22 "Math"
        public static float Tan(float x) => RoundedMath.Tan(x);
        // source: own, manual 22 "Math"
        public static float Asin(float x) => RoundedMath.Asin(x);
        // source: own, manual 22 "Math"
        public static float Acos(float x) => RoundedMath.Acos(x);
        // source: own, manual 22 "Math"
        public static double Acos(double x) => DeterministicMath.Acos(x);
        // source: own, manual 22 "Math"
        public static float Atan(float x) => RoundedMath.Atan(x);
        // source: own, manual 22 "Math"
        public static float Atan2(float y, float x) => RoundedMath.Atan2(y, x);
        // source: own, manual 22 "Math"
        public static double Atan2(double y, double x) => DeterministicMath.Atan2(y, x);
        // source: own, manual 22 "Math"
        public static void SinCos(float x, out float s, out float c) { s = RoundedMath.Sin(x); c = RoundedMath.Cos(x); }
        // Scalar and component operations. source: own, manual 22 "Math"
        public static float Radians(float degrees) => degrees * (MathF.PI / 180f);
        // Scalar and component operations. source: own, manual 22 "Math"
        public static double Radians(double degrees) => degrees * (Math.PI / 180.0);
        // Scalar and component operations. source: own, manual 22 "Math"
        public static Vec3 Radians(Vec3 degrees) => degrees * (MathF.PI / 180f);
        // Scalar and component operations. source: own, manual 22 "Math"
        public static float Degrees(float radians) => radians * (180f / MathF.PI);
        // Scalar and component operations. source: own, manual 22 "Math"
        public static double Degrees(double radians) => radians * (180.0 / Math.PI);
        // Scalar and component operations. source: own, manual 22 "Math"
        public static Vec3 Degrees(Vec3 radians) => radians * (180f / MathF.PI);

        // Vector algebra. source: own, manual 22 "Math"
        public static float Dot(Vec2 a, Vec2 b) => Vec2.Dot(a, b);
        // Vector algebra. source: own, manual 22 "Math"
        public static float Dot(Vec3 a, Vec3 b) => Vec3.Dot(a, b);
        // Vector algebra. source: own, manual 22 "Math"
        public static float Dot(Vec4 a, Vec4 b) => Vec4.Dot(a, b);
        // Vector algebra. source: own, manual 22 "Math"
        public static int Dot(Int2 a, Int2 b) => a.x * b.x + a.y * b.y;
        // Vector algebra. source: own, manual 22 "Math"
        public static float Length(Vec2 v) => v.Length;
        // Vector algebra. source: own, manual 22 "Math"
        public static float Length(Vec3 v) => v.Length;
        // Vector algebra. source: own, manual 22 "Math"
        public static float Length(float x) => MathF.Abs(x);
        // Vector algebra. source: own, manual 22 "Math"
        public static double Length(Vec2d v) => Math.Sqrt(v.x * v.x + v.y * v.y);
        // Vector algebra. source: own, manual 22 "Math"
        public static double Length(Vec3d v) => v.Length;
        // Vector algebra. source: own, manual 22 "Math"
        public static double Distance(Vec3d a, Vec3d b) => (a - b).Length;
        // Vector algebra. source: own, manual 22 "Math"
        public static double Dot(Vec3d a, Vec3d b) => a.x * b.x + a.y * b.y + a.z * b.z;
        // Vector algebra. source: own, manual 22 "Math"
        public static double Dot(Vec2d a, Vec2d b) => a.x * b.x + a.y * b.y;
        // Vector algebra. source: own, manual 22 "Math"
        public static float LengthSq(Vec2 v) => Vec2.Dot(v, v);
        // Vector algebra. source: own, manual 22 "Math"
        public static float LengthSq(Vec3 v) => v.LengthSquared;
        // Vector algebra. source: own, manual 22 "Math"
        public static float Distance(Vec2 a, Vec2 b) => (a - b).Length;
        // Vector algebra. source: own, manual 22 "Math"
        public static float Distance(Vec3 a, Vec3 b) => (a - b).Length;
        // Vector algebra. source: own, manual 22 "Math"
        public static float Distance(float a, float b) => MathF.Abs(a - b);
        // Vector algebra. source: own, manual 22 "Math"
        public static double Distance(Vec2d a, Vec2d b) => Length(a - b);
        // Vector algebra. source: own, manual 22 "Math"
        public static float DistanceSq(Vec2 a, Vec2 b) => LengthSq(a - b);
        // Vector algebra. source: own, manual 22 "Math"
        public static float DistanceSq(Vec3 a, Vec3 b) => (a - b).LengthSquared;
        // Vector algebra. source: own, manual 22 "Math"
        public static Vec2 Normalize(Vec2 v) => v / v.Length;
        // Vector algebra. source: own, manual 22 "Math"
        public static Vec3 Normalize(Vec3 v) => v / v.Length;
        // Vector algebra. source: own, manual 22 "Math"
        public static Quat Normalize(Quat q) => q.Normalized;
        // source: own, manual 22 "Math"
        public static Vec2 NormalizeSafe(Vec2 v, Vec2 fallback = default) { float l = v.Length; return l > FloatMinNormal ? v / l : fallback; }
        // source: own, manual 22 "Math"
        public static Vec3 NormalizeSafe(Vec3 v, Vec3 fallback = default) { float l = v.Length; return l > FloatMinNormal ? v / l : fallback; }
        // Vector algebra. source: own, manual 22 "Math"
        public static Vec3 Reflect(Vec3 v, Vec3 n) => v - n * (2f * Vec3.Dot(v, n));
        // Vector algebra. source: own, manual 22 "Math"
        public static Vec3 Project(Vec3 v, Vec3 onto) => onto * (Vec3.Dot(v, onto) / Vec3.Dot(onto, onto));
        // Vector algebra. source: own, manual 22 "Math"
        public static Vec3 ProjectOnPlane(Vec3 v, Vec3 normal) => v - Project(v, normal);
        // source: own, manual 22 "Math"
        /// <summary>the angle between two vectors in radians</summary>
        public static float Angle(Vec3 a, Vec3 b) => RoundedMath.Acos(Clamp(Vec3.Dot(a.Normalized, b.Normalized), -1f, 1f));
        // Component reduction. source: own, manual 22 "Math"
        public static float CMax(Vec2 v) => MathF.Max(v.x, v.y);
        // Component reduction. source: own, manual 22 "Math"
        public static float CMax(Vec3 v) => MathF.Max(v.x, MathF.Max(v.y, v.z));
        // Component reduction. source: own, manual 22 "Math"
        public static int CMax(Int2 v) => Math.Max(v.x, v.y);
        // Component reduction. source: own, manual 22 "Math"
        public static float CMin(Vec2 v) => MathF.Min(v.x, v.y);
        // Component reduction. source: own, manual 22 "Math"
        public static float CMin(Vec3 v) => MathF.Min(v.x, MathF.Min(v.y, v.z));
        // Component reduction. source: own, manual 22 "Math"
        public static int CMin(Int2 v) => Math.Min(v.x, v.y);
        // Component reduction. source: own, manual 22 "Math"
        public static float CSum(Vec2 v) => v.x + v.y;
        // Component reduction. source: own, manual 22 "Math"
        public static float CSum(Vec3 v) => v.x + v.y + v.z;
        // Component reduction. source: own, manual 22 "Math"
        public static int CSum(Int2 v) => v.x + v.y;
        // Integer bit operations. source: own, manual 22 "Math"
        public static int CountBits(uint x) => BitOperations.PopCount(x);
        // Integer bit operations. source: own, manual 22 "Math"
        public static int CountBits(int x) => BitOperations.PopCount((uint)x);
        // Integer bit operations. source: own, manual 22 "Math"
        public static int CountBits(ulong x) => BitOperations.PopCount(x);
        // Integer bit operations. source: own, manual 22 "Math"
        public static uint CeilPow2(uint x) => BitOperations.RoundUpToPowerOf2(x);
        // Integer bit operations. source: own, manual 22 "Math"
        public static int CeilPow2(int x) => (int)BitOperations.RoundUpToPowerOf2((uint)x);

        // Component tests. source: own, manual 22 "Math"
        /// <summary>componentwise comparisons that a bool vector would carry</summary>
        public static bool AnyLess(Vec2 a, Vec2 b) => a.x < b.x || a.y < b.y;
        // Component tests. source: own, manual 22 "Math"
        public static bool AnyLess(Vec3 a, Vec3 b) => a.x < b.x || a.y < b.y || a.z < b.z;
        // Component tests. source: own, manual 22 "Math"
        public static bool AllLess(Vec2 a, Vec2 b) => a.x < b.x && a.y < b.y;
        // Component tests. source: own, manual 22 "Math"
        public static bool AllLess(Vec3 a, Vec3 b) => a.x < b.x && a.y < b.y && a.z < b.z;
        // Component tests. source: own, manual 22 "Math"
        public static bool AnyLessOrEqual(Vec2 a, Vec2 b) => a.x <= b.x || a.y <= b.y;
        // Component tests. source: own, manual 22 "Math"
        public static bool AnyLessOrEqual(Vec3 a, Vec3 b) => a.x <= b.x || a.y <= b.y || a.z <= b.z;
        // Component tests. source: own, manual 22 "Math"
        public static bool AllLessOrEqual(Vec2 a, Vec2 b) => a.x <= b.x && a.y <= b.y;
        // Component tests. source: own, manual 22 "Math"
        public static bool AllLessOrEqual(Vec3 a, Vec3 b) => a.x <= b.x && a.y <= b.y && a.z <= b.z;
        // Component tests. source: own, manual 22 "Math"
        public static bool AnyLess(Int2 a, Int2 b) => a.x < b.x || a.y < b.y;
        // Component tests. source: own, manual 22 "Math"
        public static bool AllLess(Int2 a, Int2 b) => a.x < b.x && a.y < b.y;
        // Component tests. source: own, manual 22 "Math"
        public static bool AnyLessOrEqual(Int2 a, Int2 b) => a.x <= b.x || a.y <= b.y;
        // Component tests. source: own, manual 22 "Math"
        public static bool AllLessOrEqual(Int2 a, Int2 b) => a.x <= b.x && a.y <= b.y;
        // Component tests. source: own, manual 22 "Math"
        public static bool AnyEqual(Vec2 a, Vec2 b) => a.x == b.x || a.y == b.y;
        // Component tests. source: own, manual 22 "Math"
        public static bool AnyEqual(Vec3 a, Vec3 b) => a.x == b.x || a.y == b.y || a.z == b.z;
        // Component tests. source: own, manual 22 "Math"
        public static bool AnyEqual(Int2 a, Int2 b) => a.x == b.x || a.y == b.y;
        // Component tests. source: own, manual 22 "Math"
        public static bool AllNotEqual(Vec2 a, Vec2 b) => a.x != b.x && a.y != b.y;
        // Component tests. source: own, manual 22 "Math"
        public static bool AllNotEqual(Vec3 a, Vec3 b) => a.x != b.x && a.y != b.y && a.z != b.z;
        // Component tests. source: own, manual 22 "Math"
        public static bool AllNotEqual(Int2 a, Int2 b) => a.x != b.x && a.y != b.y;
        // Component tests. source: own, manual 22 "Math"
        public static bool AnyNonZero(Vec2 v) => v.x != 0 || v.y != 0;
        // Component tests. source: own, manual 22 "Math"
        public static bool AnyNonZero(Vec3 v) => v.x != 0 || v.y != 0 || v.z != 0;
        // Component tests. source: own, manual 22 "Math"
        public static bool AnyNonZero(Int2 v) => v.x != 0 || v.y != 0;
        // Component tests. source: own, manual 22 "Math"
        public static bool AnyNonZero(Int3 v) => v.x != 0 || v.y != 0 || v.z != 0;
        // Component tests. source: own, manual 22 "Math"
        public static bool AllNonZero(Vec2 v) => v.x != 0 && v.y != 0;
        // Component tests. source: own, manual 22 "Math"
        public static bool AllNonZero(Vec3 v) => v.x != 0 && v.y != 0 && v.z != 0;
        // Component tests. source: own, manual 22 "Math"
        public static bool AllNonZero(Int2 v) => v.x != 0 && v.y != 0;
        // Component tests. source: own, manual 22 "Math"
        public static bool AllNonZero(Int3 v) => v.x != 0 && v.y != 0 && v.z != 0;

        // source: kiriansky2018
        /// <summary>a deterministic 32-bit hash (murmur3 finaliser over the bits): JAGE's own values, stable across runs and platforms</summary>
        public static uint Hash(uint x) { x ^= x >> 16; x *= 0x85ebca6bu; x ^= x >> 13; x *= 0xc2b2ae35u; x ^= x >> 16; return x; }
        // source: own, manual 22 "Math"
        public static uint Hash(int x) => Hash((uint)x);
        // source: own, manual 22 "Math"
        public static uint Hash(float x) => Hash(BitConverter.SingleToUInt32Bits(x));
        // source: own, manual 22 "Math"
        /// <summary>a vector: from its component count, each component's bits in x, y, z, w order mixed in as h = Hash(h ^ bits) (manual 22, "Math")</summary>
        public static uint Hash(Int2 v) => Fold(Fold(2u, (uint)v.x), (uint)v.y);
        // source: own, manual 22 "Math"
        public static uint Hash(Int3 v) => Fold(Fold(Fold(3u, (uint)v.x), (uint)v.y), (uint)v.z);
        // source: own, manual 22 "Math"
        public static uint Hash(UInt2 v) => Fold(Fold(2u, v.x), v.y);
        // source: own, manual 22 "Math"
        public static uint Hash(UInt3 v) => Fold(Fold(Fold(3u, v.x), v.y), v.z);
        // source: own, manual 22 "Math"
        public static uint Hash(UInt4 v) => Fold(Fold(Fold(Fold(4u, v.x), v.y), v.z), v.w);
        // source: own, manual 22 "Math"
        public static uint Hash(Vec2 v) => Fold(Fold(2u, Bits(v.x)), Bits(v.y));
        // source: own, manual 22 "Math"
        public static uint Hash(Vec3 v) => Fold(Fold(Fold(3u, Bits(v.x)), Bits(v.y)), Bits(v.z));
        // source: own, manual 22 "Math"
        static uint Fold(uint h, uint bits) => Hash(h ^ bits);
        // source: own, manual 22 "Math"
        static uint Bits(float f) => BitConverter.SingleToUInt32Bits(f);
    }

    [SchemaStruct("Int2")]
    public partial struct Int2 : IEquatable<Int2>
    {
        public int x, y;
        // Component order. source: own, manual 22 "Math"
        public Int2(int x, int y) { this.x = x; this.y = y; }
        // Component order. source: own, manual 22 "Math"
        public Int2(int s) { x = s; y = s; }
        // Component order. source: own, manual 22 "Math"
        /// <summary>truncation toward zero per component</summary>
        public Int2(Vec2 v) { x = (int)v.x; y = (int)v.y; }
        // Component order. source: own, manual 22 "Math"
        public Int2(Vec2d v) { x = (int)v.x; y = (int)v.y; }
        // Identity or zero value. source: own, manual 22 "Math"
        public static Int2 Zero => default;
        // Component order. source: own, manual 22 "Math"
        public readonly Int2 yx => new(y, x);
        // Component arithmetic. source: own, manual 22 "Math"
        public static Int2 operator +(Int2 a, Int2 b) => new(a.x + b.x, a.y + b.y);
        // Component arithmetic. source: own, manual 22 "Math"
        public static Int2 operator -(Int2 a, Int2 b) => new(a.x - b.x, a.y - b.y);
        // Component arithmetic. source: own, manual 22 "Math"
        public static Int2 operator -(Int2 a) => new(-a.x, -a.y);
        // Component arithmetic. source: own, manual 22 "Math"
        public static Int2 operator *(Int2 a, Int2 b) => new(a.x * b.x, a.y * b.y);
        // Component arithmetic. source: own, manual 22 "Math"
        public static Int2 operator *(Int2 a, int s) => new(a.x * s, a.y * s);
        // Component arithmetic. source: own, manual 22 "Math"
        public static Int2 operator *(int s, Int2 a) => new(a.x * s, a.y * s);
        // Component arithmetic. source: own, manual 22 "Math"
        public static Int2 operator /(Int2 a, int s) => new(a.x / s, a.y / s);
        // Component arithmetic. source: own, manual 22 "Math"
        public static Int2 operator /(Int2 a, Int2 b) => new(a.x / b.x, a.y / b.y);
        // Component arithmetic. source: own, manual 22 "Math"
        public static Int2 operator %(Int2 a, int s) => new(a.x % s, a.y % s);
        // Component arithmetic. source: own, manual 22 "Math"
        public static Int2 operator +(Int2 a, int s) => new(a.x + s, a.y + s);
        // Component arithmetic. source: own, manual 22 "Math"
        public static Int2 operator -(Int2 a, int s) => new(a.x - s, a.y - s);
        // Component arithmetic. source: own, manual 22 "Math"
        public static Vec2 operator *(Int2 a, float s) => new(a.x * s, a.y * s);
        public static bool operator ==(Int2 a, Int2 b) => a.x == b.x && a.y == b.y;
        public static bool operator !=(Int2 a, Int2 b) => !(a == b);
        // Component order. source: own, manual 22 "Math"
        public static implicit operator Vec2(Int2 v) => new(v.x, v.y);
        // Scalar and component operations. source: own, manual 22 "Math"
        public static Int2 Round(Vec2 v) => new((int)MathF.Round(v.x), (int)MathF.Round(v.y));
        // Scalar and component operations. source: own, manual 22 "Math"
        public static Int2 Floor(Vec2 v) => new((int)MathF.Floor(v.x), (int)MathF.Floor(v.y));
        // Component order. source: own, manual 22 "Math"
        /// <summary>truncation toward zero per component, as a cast</summary>
        public static explicit operator Int2(Vec2 v) => new((int)v.x, (int)v.y);
        // Component order. source: own, manual 22 "Math"
        public static explicit operator Int2(Vec2d v) => new((int)v.x, (int)v.y);
        public readonly bool Equals(Int2 o) => this == o;
        public override readonly bool Equals(object? o) => o is Int2 v && this == v;
        public override readonly int GetHashCode() => HashCode.Combine(x, y);
        public override readonly string ToString() => $"({x}, {y})";
    }

    [SchemaStruct("Int3")]
    public partial struct Int3 : IEquatable<Int3>
    {
        public int x, y, z;
        // Component order. source: own, manual 22 "Math"
        public Int3(int x, int y, int z) { this.x = x; this.y = y; this.z = z; }
        // Component order. source: own, manual 22 "Math"
        public Int3(int s) { x = s; y = s; z = s; }
        // Component order. source: own, manual 22 "Math"
        public Int3(Vec3 v) { x = (int)v.x; y = (int)v.y; z = (int)v.z; }
        // Component order. source: own, manual 22 "Math"
        public Int3(Int2 xy, int z) { x = xy.x; y = xy.y; this.z = z; }
        // Component order. source: own, manual 22 "Math"
        public Int3(int x, Int2 yz) { this.x = x; y = yz.x; z = yz.y; }
        // Identity or zero value. source: own, manual 22 "Math"
        public static Int3 Zero => default;
        // Component order. source: own, manual 22 "Math"
        public readonly Int2 xy => new(x, y);
        // Component order. source: own, manual 22 "Math"
        public readonly Int2 xz => new(x, z);
        // Component order. source: own, manual 22 "Math"
        public readonly Int2 yz => new(y, z);
        // Component arithmetic. source: own, manual 22 "Math"
        public static Int3 operator +(Int3 a, Int3 b) => new(a.x + b.x, a.y + b.y, a.z + b.z);
        // Component arithmetic. source: own, manual 22 "Math"
        public static Int3 operator -(Int3 a, Int3 b) => new(a.x - b.x, a.y - b.y, a.z - b.z);
        // Component arithmetic. source: own, manual 22 "Math"
        public static Int3 operator -(Int3 a) => new(-a.x, -a.y, -a.z);
        // Component arithmetic. source: own, manual 22 "Math"
        public static Int3 operator *(Int3 a, int s) => new(a.x * s, a.y * s, a.z * s);
        // Component arithmetic. source: own, manual 22 "Math"
        public static Int3 operator /(Int3 a, int s) => new(a.x / s, a.y / s, a.z / s);
        public static bool operator ==(Int3 a, Int3 b) => a.x == b.x && a.y == b.y && a.z == b.z;
        public static bool operator !=(Int3 a, Int3 b) => !(a == b);
        // Component order. source: own, manual 22 "Math"
        public static implicit operator Vec3(Int3 v) => new(v.x, v.y, v.z);
        // Scalar and component operations. source: own, manual 22 "Math"
        public static Int3 Round(Vec3 v) => new((int)MathF.Round(v.x), (int)MathF.Round(v.y), (int)MathF.Round(v.z));
        // Component order. source: own, manual 22 "Math"
        public static explicit operator Int3(Vec3 v) => new((int)v.x, (int)v.y, (int)v.z);
        // Scalar and component operations. source: own, manual 22 "Math"
        public static Int3 Floor(Vec3 v) => new((int)MathF.Floor(v.x), (int)MathF.Floor(v.y), (int)MathF.Floor(v.z));
        public readonly bool Equals(Int3 o) => this == o;
        public override readonly bool Equals(object? o) => o is Int3 v && this == v;
        public override readonly int GetHashCode() => HashCode.Combine(x, y, z);
        public override readonly string ToString() => $"({x}, {y}, {z})";
    }

    [SchemaStruct("Int4")]
    public partial struct Int4 : IEquatable<Int4>
    {
        public int x, y, z, w;
        // Component order. source: own, manual 22 "Math"
        public Int4(int x, int y, int z, int w) { this.x = x; this.y = y; this.z = z; this.w = w; }
        public static bool operator ==(Int4 a, Int4 b) => a.x == b.x && a.y == b.y && a.z == b.z && a.w == b.w;
        public static bool operator !=(Int4 a, Int4 b) => !(a == b);
        public readonly bool Equals(Int4 o) => this == o;
        public override readonly bool Equals(object? o) => o is Int4 v && this == v;
        public override readonly int GetHashCode() => HashCode.Combine(x, y, z, w);
    }

    [SchemaStruct("UInt2")]
    public partial struct UInt2 : IEquatable<UInt2>
    {
        public uint x, y;
        // Component order. source: own, manual 22 "Math"
        public UInt2(uint x, uint y) { this.x = x; this.y = y; }
        // Identity or zero value. source: own, manual 22 "Math"
        public static UInt2 Zero => default;
        public static bool operator ==(UInt2 a, UInt2 b) => a.x == b.x && a.y == b.y;
        public static bool operator !=(UInt2 a, UInt2 b) => !(a == b);
        public readonly bool Equals(UInt2 o) => this == o;
        public override readonly bool Equals(object? o) => o is UInt2 v && this == v;
        public override readonly int GetHashCode() => HashCode.Combine(x, y);
    }

    /// <summary>double-precision 2D (map and chart coordinates)</summary>
    [SchemaStruct("Vec2d")]
    public partial struct Vec2d : IEquatable<Vec2d>
    {
        // Component order. source: own, manual 22 "Math"
        public static implicit operator Vec2d(double s) => new(s);
        public double x, y;
        // Component order. source: own, manual 22 "Math"
        public Vec2d(double x, double y) { this.x = x; this.y = y; }
        // Component order. source: own, manual 22 "Math"
        public Vec2d(double s) { x = s; y = s; }
        // Component arithmetic. source: own, manual 22 "Math"
        public static Vec2d operator +(Vec2d a, Vec2d b) => new(a.x + b.x, a.y + b.y);
        // Component arithmetic. source: own, manual 22 "Math"
        public static Vec2d operator -(Vec2d a, Vec2d b) => new(a.x - b.x, a.y - b.y);
        // Component arithmetic. source: own, manual 22 "Math"
        public static Vec2d operator -(Vec2d a) => new(-a.x, -a.y);
        // Component arithmetic. source: own, manual 22 "Math"
        public static Vec2d operator *(Vec2d a, double s) => new(a.x * s, a.y * s);
        // Component arithmetic. source: own, manual 22 "Math"
        public static Vec2d operator *(double s, Vec2d a) => new(a.x * s, a.y * s);
        // Component arithmetic. source: own, manual 22 "Math"
        public static Vec2d operator *(Vec2d a, Vec2d b) => new(a.x * b.x, a.y * b.y);
        // Component arithmetic. source: own, manual 22 "Math"
        public static Vec2d operator /(Vec2d a, double s) => new(a.x / s, a.y / s);
        public static bool operator ==(Vec2d a, Vec2d b) => a.x == b.x && a.y == b.y;
        public static bool operator !=(Vec2d a, Vec2d b) => !(a == b);
        // Component comparison. source: own, manual 22 "Math"
        public static Bool2 operator <(Vec2d a, Vec2d b) => new(a.x < b.x, a.y < b.y);
        // Component comparison. source: own, manual 22 "Math"
        public static Bool2 operator >(Vec2d a, Vec2d b) => new(a.x > b.x, a.y > b.y);
        // Component comparison. source: own, manual 22 "Math"
        public static Bool2 operator <=(Vec2d a, Vec2d b) => new(a.x <= b.x, a.y <= b.y);
        // Component comparison. source: own, manual 22 "Math"
        public static Bool2 operator >=(Vec2d a, Vec2d b) => new(a.x >= b.x, a.y >= b.y);
        // Component order. source: own, manual 22 "Math"
        public static implicit operator Vec2d(Vec2 v) => new(v.x, v.y);
        // Component order. source: own, manual 22 "Math"
        public static implicit operator Vec2d(Int2 v) => new(v.x, v.y);
        // Component arithmetic. source: own, manual 22 "Math"
        public static Vec2d operator /(Vec2d a, Vec2d b) => new(a.x / b.x, a.y / b.y);
        // Component arithmetic. source: own, manual 22 "Math"
        public static Vec2d operator +(Vec2d a, double s) => new(a.x + s, a.y + s);
        // Component arithmetic. source: own, manual 22 "Math"
        public static Vec2d operator -(Vec2d a, double s) => new(a.x - s, a.y - s);
        // Component order. source: own, manual 22 "Math"
        public readonly Vec2d yx => new(y, x);
        // Component order. source: own, manual 22 "Math"
        public static explicit operator Vec2(Vec2d v) => new((float)v.x, (float)v.y);
        public readonly bool Equals(Vec2d o) => this == o;
        public override readonly bool Equals(object? o) => o is Vec2d v && this == v;
        public override readonly int GetHashCode() => HashCode.Combine(x, y);
        public override readonly string ToString() => $"({x}, {y})";
    }

    /// <summary>a 2x2 matrix by columns</summary>
    public struct Mat2
    {
        public Vec2 c0, c1;
        // Component order. source: own, manual 22 "Math"
        public Mat2(Vec2 c0, Vec2 c1) { this.c0 = c0; this.c1 = c1; }
        // source: own, manual 22 "Math"
        public static Mat2 Rotate(float radians) { float s = RoundedMath.Sin(radians), c = RoundedMath.Cos(radians); return new(new Vec2(c, s), new Vec2(-s, c)); }
        // Matrix product by columns. source: own, manual 22 "Math"
        public static Vec2 operator *(Mat2 m, Vec2 v) => m.c0 * v.x + m.c1 * v.y;
        // Matrix product by columns. source: own, manual 22 "Math"
        public static Mat2 operator *(Mat2 a, Mat2 b) => new(a * b.c0, a * b.c1);
    }

    [SchemaStruct("Rng")]
    public partial struct Rng
    {
        public uint state;
        // source: kiriansky2018, own, manual 22 "Random numbers"
        /// <summary>the seed through the MurmurHash3 finaliser, so near seeds start far apart; zero, which xorshift never leaves, takes 2^32 / phi (Knuth)</summary>
        public Rng(uint seed)
        {
            uint mixed = Maths.Hash(seed);
            state = mixed != 0u ? mixed : 0x9E3779B9u;
        }
        // source: reed2013, own, manual 22 "Random numbers"
        /// <summary>Wang's hash of the index before the constructor's finaliser: two unrelated mixers between neighbouring indices</summary>
        public static Rng FromIndex(uint index) => new(WangHash(index));
        // Wang, "Integer Hash Function" (1997, revised 2007), the 32-bit form with the multiplier 0x27d4eb2d
        // source: reed2013, own, manual 22 "Random numbers"
        static uint WangHash(uint n)
        {
            n = (n ^ 61u) ^ (n >> 16);
            n *= 9u;
            n ^= n >> 4;
            n *= 0x27d4eb2du;
            return n ^ (n >> 15);
        }
        /// <summary>the process-wide stream: a fixed seed (the upper word of Vigna's xorshift64* multiplier), so a run replays; Reset reseeds it</summary>
        public static Rng Shared = new(0x2545F491u);
        // source: own, manual 22 "Random numbers"
        /// <summary>[min, max] for floats, [min, max) for ints</summary>
        public float Next(float min, float max) => NextFloat(min, max);
        // source: own, manual 22 "Random numbers"
        public int Next(int min, int max) => NextInt(min, max);
        // source: own, manual 22 "Random numbers"
        public void Reset(uint seed) => this = new Rng(seed);
        // source: own, manual 22 "Random numbers"
        public uint State => state;

        // source: marsaglia2003, own, manual 22 "Random numbers"
        /// <summary>Marsaglia, "Xorshift RNGs" (2003), the 32-bit triple 13, 17, 5; the draw is the new state, never 0</summary>
        public uint NextState()
        {
            uint s = state != 0u ? state : 0x9E3779B9u;
            s ^= s << 13;
            s ^= s >> 17;
            s ^= s << 5;
            state = s;
            return s;
        }

        // [0, n) by the 64-bit product, a rare redraw removing the bias (Lemire, ACM TOMACS 29(1), 2019), at most 32 redraws; 0 for n = 0
        // source: lemire2019, own, manual 22 "Random numbers"
        uint Below(uint n)
        {
            ulong m = (ulong)NextState() * n;
            if ((uint)m < n)
            {
                uint floor = (0u - n) % n;
                for (int redraw = 0; redraw < MaxRedraws && (uint)m < floor; ++redraw) m = (ulong)NextState() * n;
            }
            return (uint)(m >> 32);
        }
        const int MaxRedraws = 32;
        // source: own, manual 22 "Random numbers"
        /// <summary>the top bit: the low bits of a xorshift generator are its weakest</summary>
        public bool NextBool() => (NextState() >> 31) != 0u;
        // source: own, manual 22 "Random numbers"
        public int NextInt() => unchecked((int)NextState());
        // source: own, manual 22 "Random numbers"
        public int NextInt(int max) => (int)Below(max > 0 ? (uint)max : 0u);
        // source: own, manual 22 "Random numbers"
        public int NextInt(int min, int max) => unchecked((int)((uint)min + Below(max > min ? (uint)max - (uint)min : 0u)));
        // source: own, manual 22 "Random numbers"
        public uint NextUInt() => NextState();
        // source: own, manual 22 "Random numbers"
        public uint NextUInt(uint max) => Below(max);
        // source: own, manual 22 "Random numbers"
        public uint NextUInt(uint min, uint max) => min + Below(max > min ? max - min : 0u);
        // source: own, manual 22 "Random numbers"
        /// <summary>the upper 24 bits over 2^24: every value exact in a float, [0, 1)</summary>
        public float NextFloat() => (NextState() >> 8) * (1f / 16777216f);
        // source: own, manual 22 "Random numbers"
        public float NextFloat(float max) => NextFloat() * max;
        // source: own, manual 22 "Random numbers"
        public float NextFloat(float min, float max) => min + (max - min) * NextFloat();
        // source: walker2022, own, manual 22 "Random numbers"
        /// <summary>53 bits, 27 of one draw and 26 of the next, over 2^53 (Isaku Wada's genrand_res53, 2002, in Matsumoto and Nishimura's mt19937ar.c)</summary>
        public double NextDouble()
        {
            uint high = NextState() >> 5;
            uint low = NextState() >> 6;
            return (high * 67108864.0 + low) * (1.0 / 9007199254740992.0);
        }
        // source: own, manual 22 "Random numbers"
        public double NextDouble(double min, double max) => min + (max - min) * NextDouble();
        // source: own, manual 22 "Random numbers"
        public Vec2 NextVec2() => new(NextFloat(), NextFloat());
        // source: own, manual 22 "Random numbers"
        public Int2 NextInt2(Int2 max) => new(NextInt(max.x), NextInt(max.y));
        // source: own, manual 22 "Random numbers"
        public Int2 NextInt2(Int2 min, Int2 max) => new(NextInt(min.x, max.x), NextInt(min.y, max.y));
        // source: own, manual 22 "Random numbers"
        public Vec2 NextVec2(Vec2 max) => new(NextFloat(max.x), NextFloat(max.y));
        // source: own, manual 22 "Random numbers"
        public Vec2 NextVec2(Vec2 min, Vec2 max) => new(NextFloat(min.x, max.x), NextFloat(min.y, max.y));
        // source: own, manual 22 "Random numbers"
        public Vec3 NextVec3() => new(NextFloat(), NextFloat(), NextFloat());
        // source: own, manual 22 "Random numbers"
        public Vec3 NextVec3(Vec3 max) => new(NextFloat(max.x), NextFloat(max.y), NextFloat(max.z));
        // source: own, manual 22 "Random numbers"
        public Vec3 NextVec3(Vec3 min, Vec3 max) => new(NextFloat(min.x, max.x), NextFloat(min.y, max.y), NextFloat(min.z, max.z));
        // source: own, manual 22 "Random numbers"
        /// <summary>one draw as the angle, in double precision, its cosine and sine rounded to float</summary>
        public Vec2 NextDirection2()
        {
            double angle = Math.Tau * NextFloat();
            return new((float)DeterministicMath.Cos(angle), (float)DeterministicMath.Sin(angle));
        }
        // source: weisstein-sphere, own, manual 22 "Random numbers"
        /// <summary>uniform on the sphere by Archimedes' hat-box theorem: the angle about z, then z uniform in (-1, 1]</summary>
        public Vec3 NextDirection3()
        {
            double angle = Math.Tau * NextFloat();
            float z = 1f - 2f * NextFloat();
            float r = MathF.Sqrt(MathF.Max(1f - z * z, 0f));
            return new(r * (float)DeterministicMath.Cos(angle), r * (float)DeterministicMath.Sin(angle), z);
        }
    }

    [SchemaStruct("UInt3")]
    public partial struct UInt3 : IEquatable<UInt3>
    {
        public uint x, y, z;
        // Component order. source: own, manual 22 "Math"
        public UInt3(uint x, uint y, uint z) { this.x = x; this.y = y; this.z = z; }
        // Component order. source: own, manual 22 "Math"
        public UInt3(uint s) { x = s; y = s; z = s; }
        // Identity or zero value. source: own, manual 22 "Math"
        public static UInt3 Zero => default;
        // Component arithmetic. source: own, manual 22 "Math"
        public static UInt3 operator +(UInt3 a, UInt3 b) => new(a.x + b.x, a.y + b.y, a.z + b.z);
        // Component arithmetic. source: own, manual 22 "Math"
        public static UInt3 operator *(UInt3 a, UInt3 b) => new(a.x * b.x, a.y * b.y, a.z * b.z);
        public static bool operator ==(UInt3 a, UInt3 b) => a.x == b.x && a.y == b.y && a.z == b.z;
        public static bool operator !=(UInt3 a, UInt3 b) => !(a == b);
        public readonly bool Equals(UInt3 o) => this == o;
        public override readonly bool Equals(object? o) => o is UInt3 v && this == v;
        public override readonly int GetHashCode() => HashCode.Combine(x, y, z);
        public override readonly string ToString() => $"({x}, {y}, {z})";
    }

    [SchemaStruct("UInt4")]
    public partial struct UInt4 : IEquatable<UInt4>
    {
        public uint x, y, z, w;
        // Component order. source: own, manual 22 "Math"
        public UInt4(uint x, uint y, uint z, uint w) { this.x = x; this.y = y; this.z = z; this.w = w; }
        // Component order. source: own, manual 22 "Math"
        public UInt4(uint s) { x = s; y = s; z = s; w = s; }
        // Identity or zero value. source: own, manual 22 "Math"
        public static UInt4 Zero => default;
        // Component arithmetic. source: own, manual 22 "Math"
        public static UInt4 operator +(UInt4 a, UInt4 b) => new(a.x + b.x, a.y + b.y, a.z + b.z, a.w + b.w);
        // Component arithmetic. source: own, manual 22 "Math"
        public static UInt4 operator *(UInt4 a, UInt4 b) => new(a.x * b.x, a.y * b.y, a.z * b.z, a.w * b.w);
        public static bool operator ==(UInt4 a, UInt4 b) => a.x == b.x && a.y == b.y && a.z == b.z && a.w == b.w;
        public static bool operator !=(UInt4 a, UInt4 b) => !(a == b);
        public readonly bool Equals(UInt4 o) => this == o;
        public override readonly bool Equals(object? o) => o is UInt4 v && this == v;
        public override readonly int GetHashCode() => HashCode.Combine(x, y, z, w);
        public override readonly string ToString() => $"({x}, {y}, {z}, {w})";
    }

    // Component order. source: own, manual 22 "Math"
    /// <summary>Per-component comparison results</summary>
    public struct Bool2 { public bool x, y; public Bool2(bool x, bool y) { this.x = x; this.y = y; } }
    // Component order. source: own, manual 22 "Math"
    public struct Bool3 { public bool x, y, z; public Bool3(bool x, bool y, bool z) { this.x = x; this.y = y; this.z = z; } }
    // Component order. source: own, manual 22 "Math"
    public struct Bool4 { public bool x, y, z, w; public Bool4(bool x, bool y, bool z, bool w) { this.x = x; this.y = y; this.z = z; this.w = w; } }

    /// <summary>A 3x3 matrix by columns</summary>
    public struct Mat3 : IEquatable<Mat3>
    {
        public Vec3 c0, c1, c2;
        // Component order. source: own, manual 22 "Math"
        public Mat3(Vec3 c0, Vec3 c1, Vec3 c2) { this.c0 = c0; this.c1 = c1; this.c2 = c2; }
        // source: shoemake1985
        public Mat3(Quat q)
        {
            float x = q.x, y = q.y, z = q.z, w = q.w;
            c0 = new(1 - 2 * (y * y + z * z), 2 * (x * y + z * w), 2 * (x * z - y * w));
            c1 = new(2 * (x * y - z * w), 1 - 2 * (x * x + z * z), 2 * (y * z + x * w));
            c2 = new(2 * (x * z + y * w), 2 * (y * z - x * w), 1 - 2 * (x * x + y * y));
        }
        // Identity or zero value. source: own, manual 22 "Math"
        public static Mat3 Identity => new(new Vec3(1, 0, 0), new Vec3(0, 1, 0), new Vec3(0, 0, 1));
        // Matrix product by columns. source: own, manual 22 "Math"
        public static Vec3 operator *(Mat3 m, Vec3 v) => m.c0 * v.x + m.c1 * v.y + m.c2 * v.z;
        // Matrix product by columns. source: own, manual 22 "Math"
        public static Mat3 operator *(Mat3 a, Mat3 b) => new(a * b.c0, a * b.c1, a * b.c2);
        // Component order. source: own, manual 22 "Math"
        public readonly Mat3 Transposed => new(new Vec3(c0.x, c1.x, c2.x), new Vec3(c0.y, c1.y, c2.y), new Vec3(c0.z, c1.z, c2.z));
        public static bool operator ==(Mat3 a, Mat3 b) => a.c0 == b.c0 && a.c1 == b.c1 && a.c2 == b.c2;
        public static bool operator !=(Mat3 a, Mat3 b) => !(a == b);
        public readonly bool Equals(Mat3 o) => this == o;
        public override readonly bool Equals(object? o) => o is Mat3 m && this == m;
        public override readonly int GetHashCode() => HashCode.Combine(c0, c1, c2);
    }

    /// <summary>Simplex noise (Ashima Arts, MIT licence).</summary>
    public static class Noise
    {
        // source: mcewan2012, webgl-noise
        public static float Simplex(Vec2 v)
        {
            const float Cx = 0.211324865405187f, Cy = 0.366025403784439f, Cz = -0.577350269189626f, Cw = 0.024390243902439f;
            float d = v.x * Cy + v.y * Cy;
            float ix = MathF.Floor(v.x + d), iy = MathF.Floor(v.y + d);
            float di = ix * Cx + iy * Cx;
            float x0x = v.x - ix + di, x0y = v.y - iy + di;
            float i1x = x0x > x0y ? 1f : 0f, i1y = x0x > x0y ? 0f : 1f;
            float x12x = x0x + Cx - i1x, x12y = x0y + Cx - i1y, x12z = x0x + Cz, x12w = x0y + Cz;
            ix = Mod289(ix);
            iy = Mod289(iy);
            float p0 = Permute(Permute(iy + 0f) + ix + 0f), p1 = Permute(Permute(iy + i1y) + ix + i1x), p2 = Permute(Permute(iy + 1f) + ix + 1f);
            float m0 = MathF.Max(0.5f - (x0x * x0x + x0y * x0y), 0f), m1 = MathF.Max(0.5f - (x12x * x12x + x12y * x12y), 0f), m2 = MathF.Max(0.5f - (x12z * x12z + x12w * x12w), 0f);
            m0 *= m0; m1 *= m1; m2 *= m2;
            m0 *= m0; m1 *= m1; m2 *= m2;
            float g0 = 2f * Frac(p0 * Cw) - 1f, g1 = 2f * Frac(p1 * Cw) - 1f, g2 = 2f * Frac(p2 * Cw) - 1f;
            float h0 = MathF.Abs(g0) - 0.5f, h1 = MathF.Abs(g1) - 0.5f, h2 = MathF.Abs(g2) - 0.5f;
            float a0 = g0 - MathF.Floor(g0 + 0.5f), a1 = g1 - MathF.Floor(g1 + 0.5f), a2 = g2 - MathF.Floor(g2 + 0.5f);
            m0 *= 1.79284291400159f - 0.85373472095314f * (a0 * a0 + h0 * h0);
            m1 *= 1.79284291400159f - 0.85373472095314f * (a1 * a1 + h1 * h1);
            m2 *= 1.79284291400159f - 0.85373472095314f * (a2 * a2 + h2 * h2);
            float gx = a0 * x0x + h0 * x0y, gy = a1 * x12x + h1 * x12y, gz = a2 * x12z + h2 * x12w;
            return 130f * (m0 * gx + m1 * gy + m2 * gz);
        }

        /// <summary>the float4 lanes one corner at a time, each operation in its order</summary>
        // source: mcewan2012, webgl-noise
        public static float Simplex(Vec3 v)
        {
            const float Cx = 1f / 6f, Cy = 1f / 3f, N = 0.142857142857f;
            float d = v.x * Cy + v.y * Cy + v.z * Cy;
            float ix = MathF.Floor(v.x + d), iy = MathF.Floor(v.y + d), iz = MathF.Floor(v.z + d);
            float di = ix * Cx + iy * Cx + iz * Cx;
            var x0 = new Vec3(v.x - ix + di, v.y - iy + di, v.z - iz + di);
            float gx = x0.x >= x0.y ? 1f : 0f, gy = x0.y >= x0.z ? 1f : 0f, gz = x0.z >= x0.x ? 1f : 0f;
            float lx = 1f - gx, ly = 1f - gy, lz = 1f - gz;
            var i1 = new Vec3(MathF.Min(gx, lz), MathF.Min(gy, lx), MathF.Min(gz, ly));
            var i2 = new Vec3(MathF.Max(gx, lz), MathF.Max(gy, lx), MathF.Max(gz, ly));
            var x1 = new Vec3(x0.x - i1.x + Cx, x0.y - i1.y + Cx, x0.z - i1.z + Cx);
            var x2 = new Vec3(x0.x - i2.x + Cy, x0.y - i2.y + Cy, x0.z - i2.z + Cy);
            var x3 = new Vec3(x0.x - 0.5f, x0.y - 0.5f, x0.z - 0.5f);
            ix = Mod289(ix); iy = Mod289(iy); iz = Mod289(iz);
            float nsx = N * 2f - 0f, nsy = N * 0.5f - 1f, nsz = N * 1f - 0f;
            float Corner(Vec3 o, Vec3 x)
            {
                float p = Permute(Permute(Permute(iz + o.z) + iy + o.y) + ix + o.x);
                float j = p - 49f * MathF.Floor(p * nsz * nsz);
                float xf = MathF.Floor(j * nsz), yf = MathF.Floor(j - 7f * xf);
                float gxk = xf * nsx + nsy, gyk = yf * nsx + nsy;
                float h = 1f - MathF.Abs(gxk) - MathF.Abs(gyk);
                float sh = -(0f >= h ? 1f : 0f);
                float px = gxk + (MathF.Floor(gxk) * 2f + 1f) * sh, py = gyk + (MathF.Floor(gyk) * 2f + 1f) * sh, pz = h;
                float norm = 1.79284291400159f - 0.85373472095314f * (px * px + py * py + pz * pz);
                px *= norm; py *= norm; pz *= norm;
                float m = MathF.Max(0.6f - (x.x * x.x + x.y * x.y + x.z * x.z), 0f);
                m *= m;
                return m * m * (px * x.x + py * x.y + pz * x.z);
            }
            float c0 = Corner(new Vec3(0, 0, 0), x0), c1 = Corner(i1, x1), c2 = Corner(i2, x2), c3 = Corner(new Vec3(1, 1, 1), x3);
            return 42f * (c0 + c1 + c2 + c3);
        }

        private static float Mod289(float x) => x - MathF.Floor(x * (1f / 289f)) * 289f;  // source: webgl-noise
        private static float Permute(float x) => Mod289((34f * x + 1f) * x);  // source: mcewan2012
        // Scalar and component operations. source: own, manual 22 "Math"
        private static float Frac(float x) => x - MathF.Floor(x);
    }

    public partial struct Vec2
    {
        // Component comparison. source: own, manual 22 "Math"
        public static Bool2 operator <(Vec2 a, Vec2 b) => new(a.x < b.x, a.y < b.y);
        // Component comparison. source: own, manual 22 "Math"
        public static Bool2 operator >(Vec2 a, Vec2 b) => new(a.x > b.x, a.y > b.y);
        // Component comparison. source: own, manual 22 "Math"
        public static Bool2 operator <=(Vec2 a, Vec2 b) => new(a.x <= b.x, a.y <= b.y);
        // Component comparison. source: own, manual 22 "Math"
        public static Bool2 operator >=(Vec2 a, Vec2 b) => new(a.x >= b.x, a.y >= b.y);
        // Component comparison. source: own, manual 22 "Math"
        public static Bool2 operator <(Vec2 a, float s) => new(a.x < s, a.y < s);
        // Component comparison. source: own, manual 22 "Math"
        public static Bool2 operator >(Vec2 a, float s) => new(a.x > s, a.y > s);
        // Component comparison. source: own, manual 22 "Math"
        public static Bool2 operator <=(Vec2 a, float s) => new(a.x <= s, a.y <= s);
        // Component comparison. source: own, manual 22 "Math"
        public static Bool2 operator >=(Vec2 a, float s) => new(a.x >= s, a.y >= s);
    }

    public partial struct Vec3
    {
        // Component comparison. source: own, manual 22 "Math"
        public static Bool3 operator <(Vec3 a, Vec3 b) => new(a.x < b.x, a.y < b.y, a.z < b.z);
        // Component comparison. source: own, manual 22 "Math"
        public static Bool3 operator >(Vec3 a, Vec3 b) => new(a.x > b.x, a.y > b.y, a.z > b.z);
        // Component comparison. source: own, manual 22 "Math"
        public static Bool3 operator <=(Vec3 a, Vec3 b) => new(a.x <= b.x, a.y <= b.y, a.z <= b.z);
        // Component comparison. source: own, manual 22 "Math"
        public static Bool3 operator >=(Vec3 a, Vec3 b) => new(a.x >= b.x, a.y >= b.y, a.z >= b.z);
        // Component comparison. source: own, manual 22 "Math"
        public static Bool3 operator <(Vec3 a, float s) => new(a.x < s, a.y < s, a.z < s);
        // Component comparison. source: own, manual 22 "Math"
        public static Bool3 operator >(Vec3 a, float s) => new(a.x > s, a.y > s, a.z > s);
        // Component comparison. source: own, manual 22 "Math"
        public static Bool3 operator <=(Vec3 a, float s) => new(a.x <= s, a.y <= s, a.z <= s);
        // Component comparison. source: own, manual 22 "Math"
        public static Bool3 operator >=(Vec3 a, float s) => new(a.x >= s, a.y >= s, a.z >= s);
    }

    public partial struct Vec2
    {
        // Component order. source: own, manual 22 "Math"
        public Vec2(float s) { x = s; y = s; }
        // Component order. source: own, manual 22 "Math"
        public float this[int i]
        {
            readonly get => i switch { 0 => x, 1 => y, _ => throw new IndexOutOfRangeException() };
            set { if (i == 0) x = value; else if (i == 1) y = value; else throw new IndexOutOfRangeException(); }
        }
        // Component arithmetic. source: own, manual 22 "Math"
        public static Vec2 operator *(Vec2 a, Vec2 b) => new(a.x * b.x, a.y * b.y);
        // Component arithmetic. source: own, manual 22 "Math"
        public static Vec2 operator /(Vec2 a, Vec2 b) => new(a.x / b.x, a.y / b.y);
        // Component arithmetic. source: own, manual 22 "Math"
        public static Vec2 operator /(float s, Vec2 a) => new(s / a.x, s / a.y);
        // Component arithmetic. source: own, manual 22 "Math"
        public static Vec2 operator +(Vec2 a, float s) => new(a.x + s, a.y + s);
        // Component arithmetic. source: own, manual 22 "Math"
        public static Vec2 operator -(Vec2 a, float s) => new(a.x - s, a.y - s);
        // Component arithmetic. source: own, manual 22 "Math"
        public static Vec2 operator -(float s, Vec2 a) => new(s - a.x, s - a.y);
    }

    public partial struct Vec3
    {
        // Component order. source: own, manual 22 "Math"
        public Vec3(float s) { x = s; y = s; z = s; }
        // Component order. source: own, manual 22 "Math"
        public float this[int i]
        {
            readonly get => i switch { 0 => x, 1 => y, 2 => z, _ => throw new IndexOutOfRangeException() };
            set { switch (i) { case 0: x = value; break; case 1: y = value; break; case 2: z = value; break; default: throw new IndexOutOfRangeException(); } }
        }
        // Component order. source: own, manual 22 "Math"
        public Vec3(Vec2 xy, float z) { x = xy.x; y = xy.y; this.z = z; }
        // Component order. source: own, manual 22 "Math"
        public Vec3(float x, Vec2 yz) { this.x = x; y = yz.x; z = yz.y; }
        // Component arithmetic. source: own, manual 22 "Math"
        public static Vec3 operator /(Vec3 a, Vec3 b) => new(a.x / b.x, a.y / b.y, a.z / b.z);
        // Component arithmetic. source: own, manual 22 "Math"
        public static Vec3 operator /(float s, Vec3 a) => new(s / a.x, s / a.y, s / a.z);
        // Component arithmetic. source: own, manual 22 "Math"
        public static Vec3 operator +(Vec3 a, float s) => new(a.x + s, a.y + s, a.z + s);
        // Component arithmetic. source: own, manual 22 "Math"
        public static Vec3 operator -(Vec3 a, float s) => new(a.x - s, a.y - s, a.z - s);
        // Component arithmetic. source: own, manual 22 "Math"
        public static Vec3 operator -(float s, Vec3 a) => new(s - a.x, s - a.y, s - a.z);
    }

    public partial struct Vec4
    {
        // Component order. source: own, manual 22 "Math"
        public Vec4(float s) { x = s; y = s; z = s; w = s; }
        // Component order. source: own, manual 22 "Math"
        public float this[int i]
        {
            readonly get => i switch { 0 => x, 1 => y, 2 => z, 3 => w, _ => throw new IndexOutOfRangeException() };
            set { switch (i) { case 0: x = value; break; case 1: y = value; break; case 2: z = value; break; case 3: w = value; break; default: throw new IndexOutOfRangeException(); } }
        }
        // Component order. source: own, manual 22 "Math"
        public Vec4(Vec3 xyz, float w) { x = xyz.x; y = xyz.y; z = xyz.z; this.w = w; }
        // Component order. source: own, manual 22 "Math"
        public Vec4(Vec2 xy, Vec2 zw) { x = xy.x; y = xy.y; z = zw.x; w = zw.y; }
        // Component arithmetic. source: own, manual 22 "Math"
        public static Vec4 operator -(Vec4 a) => new(-a.x, -a.y, -a.z, -a.w);
        // Component arithmetic. source: own, manual 22 "Math"
        public static Vec4 operator *(float s, Vec4 a) => a * s;
        // Component arithmetic. source: own, manual 22 "Math"
        public static Vec4 operator *(Vec4 a, Vec4 b) => new(a.x * b.x, a.y * b.y, a.z * b.z, a.w * b.w);
        // Component arithmetic. source: own, manual 22 "Math"
        public static Vec4 operator /(Vec4 a, float s) => new(a.x / s, a.y / s, a.z / s, a.w / s);
        public static bool operator ==(Vec4 a, Vec4 b) => a.x == b.x && a.y == b.y && a.z == b.z && a.w == b.w;
        public static bool operator !=(Vec4 a, Vec4 b) => !(a == b);
        public readonly bool Equals(Vec4 o) => this == o;
        public override readonly bool Equals(object? o) => o is Vec4 v && this == v;
        public override readonly int GetHashCode() => HashCode.Combine(x, y, z, w);
    }

    public partial struct Quat
    {
        // Component order. source: own, manual 22 "Math"
        public readonly Vec4 AsVec4 => new(x, y, z, w);
        public static bool operator ==(Quat a, Quat b) => a.x == b.x && a.y == b.y && a.z == b.z && a.w == b.w;
        public static bool operator !=(Quat a, Quat b) => !(a == b);
        public readonly bool Equals(Quat o) => this == o;
        public override readonly bool Equals(object? o) => o is Quat q && this == q;
        public override readonly int GetHashCode() => HashCode.Combine(x, y, z, w);

        // source: own, manual 22 "Math"
        /// <summary>rotation x first, then y, then z (radians)</summary>
        public static Quat EulerXyz(float x, float y, float z) => AxisAngle(new Vec3(0, 0, 1), z) * AxisAngle(Vec3.Up, y) * AxisAngle(Vec3.Right, x);
        // source: own, manual 22 "Math"
        public static Quat EulerXyz(Vec3 r) => EulerXyz(r.x, r.y, r.z);
        // source: own, manual 22 "Math"
        public static Quat Euler(Vec3 r) => Euler(r.x, r.y, r.z);
        // source: own, manual 22 "Math"
        public static Quat EulerDegrees(float x, float y, float z) => Euler(Maths.Radians(x), Maths.Radians(y), Maths.Radians(z));
        // source: own, manual 22 "Math"
        public static Quat EulerDegrees(Vec3 d) => EulerDegrees(d.x, d.y, d.z);

        // source: shoemake1985, own, manual 22 "Math"
        /// <summary>the angles Euler takes (z, then x, then y), in radians</summary>
        public readonly Vec3 EulerZxy
        {
            get
            {
                float m12 = 2f * (y * z - w * x), m02 = 2f * (x * z + w * y), m22 = 1f - 2f * (x * x + y * y);
                float m10 = 2f * (x * y + w * z), m11 = 1f - 2f * (x * x + z * z);
                return new(RoundedMath.Asin(Maths.Clamp(-m12, -1f, 1f)), RoundedMath.Atan2(m02, m22), RoundedMath.Atan2(m10, m11));
            }
        }

        // source: ahrs-shepperd, own, manual 22 "Math"
        /// <summary>a rotation whose +z looks along forward with +y towards up (for a model facing +z pass target - position; for a Camera looking along -z pass position - target); identity for a degenerate pair</summary>
        public static Quat LookRotation(Vec3 forward, Vec3 up)
        {
            Vec3 f = forward.Normalized;
            Vec3 r = Vec3.Cross(up, f);
            if (r.LengthSquared < 1e-12f || f.LengthSquared < 1e-12f) return Identity;
            r = r.Normalized;
            Vec3 u = Vec3.Cross(f, r);
            float m00 = r.x, m11 = u.y, m22 = f.z, tr = m00 + m11 + m22;
            if (tr > 0f)
            {
                float s = MathF.Sqrt(tr + 1f) * 2f;
                return new Quat((u.z - f.y) / s, (f.x - r.z) / s, (r.y - u.x) / s, 0.25f * s).Normalized;
            }
            if (m00 > m11 && m00 > m22)
            {
                float s = MathF.Sqrt(1f + m00 - m11 - m22) * 2f;
                return new Quat(0.25f * s, (u.x + r.y) / s, (f.x + r.z) / s, (u.z - f.y) / s).Normalized;
            }
            if (m11 > m22)
            {
                float s = MathF.Sqrt(1f + m11 - m00 - m22) * 2f;
                return new Quat((u.x + r.y) / s, 0.25f * s, (f.y + u.z) / s, (f.x - r.z) / s).Normalized;
            }
            float s2 = MathF.Sqrt(1f + m22 - m00 - m11) * 2f;
            return new Quat((f.x + r.z) / s2, (f.y + u.z) / s2, 0.25f * s2, (r.y - u.x) / s2).Normalized;
        }
        // source: ahrs-shepperd, own, manual 22 "Math"
        public static Quat LookRotation(Vec3 forward) => LookRotation(forward, Vec3.Up);

        // source: own, manual 22 "Math"
        /// <summary>the shortest rotation taking direction a onto direction b</summary>
        public static Quat FromTo(Vec3 a, Vec3 b)
        {
            a = a.Normalized;
            b = b.Normalized;
            float d = Vec3.Dot(a, b);
            if (d < -0.999999f)
            {
                Vec3 axis = Vec3.Cross(Vec3.Right, a);
                if (axis.LengthSquared < 1e-12f) axis = Vec3.Cross(Vec3.Up, a);
                return AxisAngle(axis.Normalized, MathF.PI);
            }
            Vec3 c = Vec3.Cross(a, b);
            return new Quat(c.x, c.y, c.z, 1f + d).Normalized;
        }

        // source: own, manual 22 "Math"
        /// <summary>the angle between two rotations in radians</summary>
        public static float Angle(Quat a, Quat b) => 2f * RoundedMath.Acos(MathF.Min(MathF.Abs(a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w), 1f));

        // source: own, manual 22 "Math"
        public static Quat Nlerp(Quat a, Quat b, float t)
        {
            float d = a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w;
            float s = d < 0 ? -1f : 1f;
            return new Quat(a.x + (b.x * s - a.x) * t, a.y + (b.y * s - a.y) * t, a.z + (b.z * s - a.z) * t, a.w + (b.w * s - a.w) * t).Normalized;
        }
    }

    public partial struct Color
    {
        // Component order. source: own, manual 22 "Math"
        public readonly Vec4 AsVec4 => new(r, g, b, a);
        // Component order. source: own, manual 22 "Math"
        public static Color FromVec4(Vec4 v) => new(v.x, v.y, v.z, v.w);
        public static bool operator ==(Color x, Color y) => x.r == y.r && x.g == y.g && x.b == y.b && x.a == y.a;
        public static bool operator !=(Color x, Color y) => !(x == y);
        public override readonly bool Equals(object? o) => o is Color c && this == c;
        public override readonly int GetHashCode() => HashCode.Combine(r, g, b, a);

        // source: w3c2026
        /// <summary>the sRGB transfer function per channel; alpha stays</summary>
        public readonly Color GammaToLinear() => new(ToLinear(r), ToLinear(g), ToLinear(b), a);
        // source: w3c2026
        public readonly Color LinearToGamma() => new(ToGamma(r), ToGamma(g), ToGamma(b), a);
        // source: w3c2026
        private static float ToLinear(float c) => c <= 0.04045f ? c / 12.92f : RoundedMath.Pow((c + 0.055f) / 1.055f, 2.4f);
        // source: w3c2026
        private static float ToGamma(float c) => c <= 0.0031308f ? c * 12.92f : 1.055f * RoundedMath.Pow(c, 1f / 2.4f) - 0.055f;

        // source: houston2023
        /// <summary>hue, saturation and value in [0, 1]</summary>
        public static Color FromHsv(float h, float s, float v)
        {
            float hh = Maths.Frac(h) * 6f;
            if (hh >= 6f) hh = 0f;  // the fraction of a hue just below a whole number rounds up to 1
            int i = (int)hh;
            float f = hh - i, p = v * (1f - s), q = v * (1f - s * f), t = v * (1f - s * (1f - f));
            return i switch { 0 => new(v, t, p), 1 => new(q, v, p), 2 => new(p, v, t), 3 => new(p, q, v), 4 => new(t, p, v), _ => new(v, p, q) };
        }
    }
}

namespace Jage.Components
{
    public partial struct Transform
    {
        // Identity or zero value. source: own, manual 22 "Math"
        public static Transform Identity => new() { rotation = Quat.Identity, scale = Vec3.One };
        // source: own, manual 22 "Math"
        public static Transform At(Vec3 position) => new() { position = position, rotation = Quat.Identity, scale = Vec3.One };
        // source: own, manual 22 "Math"
        public static Transform At(Vec3 position, Quat rotation) => new() { position = position, rotation = rotation, scale = Vec3.One };
        // source: own, manual 22 "Math"
        public static Transform At(Vec3 position, Quat rotation, float scale) => new() { position = position, rotation = rotation, scale = new Vec3(scale) };
        // source: own, manual 22 "Math"
        public static Transform At(Vec3 position, Quat rotation, Vec3 scale) => new() { position = position, rotation = rotation, scale = scale };
        // source: own, manual 22 "Math"
        public readonly Transform WithPosition(Vec3 p) => new() { position = p, rotation = rotation, scale = scale };
        // source: own, manual 22 "Math"
        public readonly Transform WithRotation(Quat q) => new() { position = position, rotation = q, scale = scale };
        // source: own, manual 22 "Math"
        public readonly Vec3 TransformPoint(Vec3 p) => position + rotation * (p * scale);
        // source: own, manual 22 "Math"
        public readonly Vec3 InverseTransformPoint(Vec3 p) => rotation.Conjugate * (p - position) / scale;
        // source: own, manual 22 "Math"
        public void SetPositionAndRotation(Vec3 p, Quat q) { position = p; rotation = q; }
    }
}

namespace Jage
{
    public partial struct Int2
    {
        // Component order. source: own, manual 22 "Math"
        public int this[int i]
        {
            readonly get => i switch { 0 => x, 1 => y, _ => throw new IndexOutOfRangeException() };
            set { if (i == 0) x = value; else if (i == 1) y = value; else throw new IndexOutOfRangeException(); }
        }
    }

    public partial struct Int3
    {
        // Component order. source: own, manual 22 "Math"
        public int this[int i]
        {
            readonly get => i switch { 0 => x, 1 => y, 2 => z, _ => throw new IndexOutOfRangeException() };
            set { if (i == 0) x = value; else if (i == 1) y = value; else if (i == 2) z = value; else throw new IndexOutOfRangeException(); }
        }
    }

    public partial struct Int4
    {
        // Component order. source: own, manual 22 "Math"
        public int this[int i]
        {
            readonly get => i switch { 0 => x, 1 => y, 2 => z, 3 => w, _ => throw new IndexOutOfRangeException() };
            set { if (i == 0) x = value; else if (i == 1) y = value; else if (i == 2) z = value; else if (i == 3) w = value; else throw new IndexOutOfRangeException(); }
        }
    }
}
