#if JAGE_ENGINE_SERVICES
// source: own, manual 60 "Wheel sound"
using System;
using System.Threading;
using Jage.Audio;

namespace Jage
{
    /// <summary>A mono wheel stream for one car. Give it consecutive samples of that car.</summary>
    public sealed class RailWheelSound : IDisposable
    {
        private AudioVoice? voice;
        private int pending;
        private double speed, phase, level, ring, low, band;
        private uint seed = 375643;

        public AudioVoice? Play(string bus = "") => voice ??= AudioEngine.PlayStream(Fill, 1, bus);

        public void Update(in RailCar car)
        {
            Volatile.Write(ref speed, System.Math.Clamp(car.Speed, 0, 100));
            ulong hits = System.Math.Min(car.First.Joints, 8UL) + System.Math.Min(car.Second.Joints, 8UL)
                + System.Math.Min(car.Third.Joints, 8UL) + System.Math.Min(car.Fourth.Joints, 8UL);
            if (hits != 0 && Volatile.Read(ref pending) < 32) Interlocked.Add(ref pending, (int)hits);
        }

        /// <summary>Fill the next mono block. Use a single generator thread.</summary>
        public void Fill(Span<float> samples, ulong firstFrame, int sampleRate)
        {
            if (sampleRate <= 0) { samples.Clear(); return; }
            double v = Volatile.Read(ref speed);
            double target = System.Math.Sqrt(v / 100);
            double step = (42 + 4.7 * v) / sampleRate;
            double decay = System.Math.Exp(-56.0 / sampleRate);
            double smoothing = System.Math.Min(1, 180.0 / sampleRate);
            int hits = Interlocked.Exchange(ref pending, 0);
            for (int i = 0; i < samples.Length; ++i)
            {
                if (hits > 0 && i % System.Math.Max(1, samples.Length / hits) == 0) ring = 1;
                seed = unchecked(seed * 1664525u + 1013904223u);
                double white = (seed >> 8) / 8388608.0 - 1;
                low += (white - low) * 0.18;
                band += (low - band) * 0.055;
                level += (target - level) * smoothing;
                phase += step;
                phase -= System.Math.Floor(phase);
                double roll = 0.35 * (low - band) + 0.08 * System.Math.Sin(phase * 2 * System.Math.PI);
                double strike = 0.42 * white + 0.18 * System.Math.Sin(phase * 6 * System.Math.PI);
                samples[i] = (float)System.Math.Clamp(level * roll + ring * strike, -1, 1);
                ring *= decay;
            }
        }

        public void Dispose()
        {
            voice?.Stop();
            voice = null;
        }
    }
}
#endif
