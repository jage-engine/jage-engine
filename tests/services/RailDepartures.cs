using System;
using System.Runtime.InteropServices;
using Jage;

namespace ServicesFixture
{
    public static unsafe partial class Calls
    {
        [UnmanagedCallersOnly]
        public static int RailDepartures(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var plan = new RailPlan(r.Args[0]);
            bool set = plan.SetTrain("main", 3, 72, [250], 5) && plan.CloseCrossings("main", true)
                && plan.SetWoodenSleepers("loop", true) && !plan.SetWoodenSleepers("missing", true);
            using var branch = plan.Dispatch();
            r.Put("built", set && branch.Ok && branch.Trains.Length == 1 && branch.Trains[0].Cars == 3);
            r.Put("switch", branch.Sample(0, 0, 9, 8, out var first) && first.Body.Centre.z < -7.99);
            r.Put("coupling", branch.Sample(0, 1, 9, 8, out var second) && (first.Rear - second.Front).Length < 1);
            r.Put("stop", branch.Sample(0, 0, 14, 13, out var stopped) && stopped.Speed == 0 && stopped.Travel == 250);
            r.Put("exit", branch.Sample(0, 0, 28, 27, out var end) && end.Body.Forward.x > 0.99 && end.Body.Centre.x > 490);
            for (int i = 0; i < 10; ++i) branch.Sample(0, 0, i / 10.0, 0, out _);
            var start = ThreadAllocations.StartEmpty();
            bool all = true;
            for (int i = 0; i < 100; ++i) all &= branch.Sample(0, 0, i / 10.0, 0, out _);
            long allocated = start.Bytes;
            r.Put("allocated", allocated);
            r.Put("noalloc", all && allocated == 0);
            set = plan.SetSwitch("loop", true, false) && plan.SetSwitch("loop", false, false);
            using var straight = plan.Dispatch();
            r.Put("straight", set && straight.Sample(0, 0, 9, 8, out var main) && System.Math.Abs(main.Body.Centre.z) < 0.001 &&
                branch.Sample(0, 0, 9, 8, out var again) && again.Body.Centre.z == first.Body.Centre.z);
            using var sound = new RailWheelSound();
            Span<float> samples = stackalloc float[512];
            sound.Update(in stopped);
            sound.Fill(samples, 0, 48000);
            bool silent = !samples.ContainsAnyExcept(0f);
            sound.Update(in first);
            sound.Fill(samples, 512, 48000);
            double peak = 0;
            foreach (float sample in samples) peak = System.Math.Max(peak, System.Math.Abs(sample));
            bool strike = peak > 0.2 && peak <= 1;
            sound.Update(in stopped);
            for (int i = 0; i < 50; ++i) sound.Fill(samples, (ulong)(1024 + i * 512), 48000);
            bool quiet = true;
            foreach (float sample in samples) quiet &= System.Math.Abs(sample) < 0.0001;
            r.Put("audio", silent && strike && quiet);
            branch.Dispose();
            r.Put("release", !branch.Sample(0, 0, 10, 9, out _));
        });
    }
}
