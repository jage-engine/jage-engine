// source: own, manual 36 "C#"
using System;
using Jage.Native;

namespace Jage
{
    /// <summary>Splines from C# (chapter 36): the length of an entity's Spline, its frame at an arc length and the frames every few metres. The curve and the rotation-minimising frames are the C++ derivations, so a script and the engine read the same bits. The class is Splines because the Spline component already holds the name in Jage.Components.</summary>
    public static unsafe class Splines
    {
        /// <summary>A frame of the curve: the position, the tangent (direction of travel), the normal (up) and the binormal (right) in the entity's space.</summary>
        public readonly record struct Frame(float Distance, Vec3 Position, Vec3 Tangent, Vec3 Normal, Vec3 Binormal);

        /// <summary>The length in metres of the entity's Spline; 0 when it has none or fewer than two distinct points.</summary>
        public static double Length(World world, Entity spline) => Engine.Attached ? Engine.Api->spline_length(world.Checked, spline.Id) : 0;

        /// <summary>The frame at an arc length, clamped to the curve (its Distance is the clamped one); false when the entity has no Spline.</summary>
        public static bool TryEvaluate(World world, Entity spline, double distance, out Frame frame)
        {
            frame = default;
            if (!Engine.Attached) return false;
            float* o = stackalloc float[12];
            if (Engine.Api->spline_evaluate(world.Checked, spline.Id, distance, o) == 0) return false;
            frame = Read((float)Math.Clamp(distance, 0.0, Engine.Api->spline_length(world.Checked, spline.Id)), o);
            return true;
        }

        /// <summary>The frames every step metres from the start, the end included.</summary>
        public static Frame[] Frames(World world, Entity spline, float step)
        {
            if (!Engine.Attached) return Array.Empty<Frame>();
            uint count = Engine.Api->spline_frames(world.Checked, spline.Id, step, null, 0);
            if (count == 0) return Array.Empty<Frame>();
            var raw = new float[checked((int)count * 13)];
            fixed (float* p = raw) Engine.Api->spline_frames(world.Checked, spline.Id, step, p, count);
            var frames = new Frame[count];
            fixed (float* p = raw)
                for (int i = 0; i < frames.Length; i++) frames[i] = Read(p[i * 13], p + i * 13 + 1);
            return frames;
        }

        private static Frame Read(float distance, float* f) =>
            new(distance, new Vec3(f[0], f[1], f[2]), new Vec3(f[3], f[4], f[5]), new Vec3(f[6], f[7], f[8]), new Vec3(f[9], f[10], f[11]));
    }
}
