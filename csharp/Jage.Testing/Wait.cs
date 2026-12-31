using System;
using System.Runtime.CompilerServices;

namespace Jage.Testing
{
    internal enum WaitKind { Frames, RealTime, Until, While }

    // What a frame test yields: the runner steps the world while it waits.
    internal sealed class WaitInstruction
    {
        internal WaitInstruction(WaitKind kind, int frames = 0, float seconds = 0, Func<bool>? condition = null, string? text = null)
        {
            Kind = kind;
            Frames = frames;
            Seconds = seconds;
            Condition = condition;
            Text = text;
        }

        internal WaitKind Kind { get; }
        internal int Frames { get; }
        internal float Seconds { get; }
        internal Func<bool>? Condition { get; }
        internal string? Text { get; }
    }

    /// <summary>`yield return null` is one frame, one base step; these wait for more.</summary>
    public static class Wait
    {
        /// <summary>simulated time: ceil(seconds * hz) steps, with the float noise of 0.1f * 60 not counted as a step</summary>
        public static object Seconds(float seconds) => new WaitInstruction(WaitKind.Frames, frames: Math.Max(0, (int)Math.Ceiling((double)seconds * Session.Hz - 1e-4)));

        /// <summary>wall clock, the world stepping meanwhile</summary>
        public static object RealSeconds(float seconds) => new WaitInstruction(WaitKind.RealTime, seconds: seconds);

        public static object Until(Func<bool> condition, [CallerArgumentExpression("condition")] string? expression = null) => new WaitInstruction(WaitKind.Until, condition: condition, text: expression);

        public static object While(Func<bool> condition, [CallerArgumentExpression("condition")] string? expression = null) => new WaitInstruction(WaitKind.While, condition: condition, text: expression);

        public static object Frames(int count) => new WaitInstruction(WaitKind.Frames, frames: Math.Max(0, count));
    }
}
