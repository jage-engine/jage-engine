using System;
using System.Runtime.InteropServices;
using Jage;

namespace ServicesFixture
{
    public static unsafe partial class Calls
    {
        [UnmanagedCallersOnly]
        public static int RailReplay(byte* utf8, int length) => Call(utf8, length, r =>
        {
            using var file = new System.IO.BinaryReader(System.IO.File.OpenRead(r.Args[0]));
            using var line = Railway.Build(r.Args[1]);
            if (!line.Ok) { r.Put("failed", line.Report); return; }
            int differences = 0, cars = 0, overhead = 0, deck = 0;
            void Number(double value)
            {
                if (file.ReadInt64() != BitConverter.DoubleToInt64Bits(value)) ++differences;
            }
            void Point(Vec3d v) { Number(v.x); Number(v.y); Number(v.z); }
            void Frame(RailFrame f) { Point(f.Centre); Point(f.Forward); Point(f.Left); Point(f.Up); }
            void Axle(RailAxle a)
            {
                Frame(a.Frame);
                Point(a.Left);
                Point(a.Right);
                Number(a.Track);
                Number(a.Metre);
                Number(a.Rotation);
                Number(a.Joints);
            }
            for (int train = 0; train < line.Trains.Length; ++train)
            {
                var service = line.Trains[train];
                for (int tick = 0; tick <= 2700; ++tick)
                for (int n = 0; n < service.Cars; ++n)
                {
                    if (!line.Sample(train, n, tick / 60.0, System.Math.Max(tick - 1, 0) / 60.0, out var car))
                    {
                        r.Put("failed", tick);
                        return;
                    }
                    ++cars;
                    Number(car.Travel);
                    Number(car.Speed);
                    Frame(car.Body);
                    Frame(car.FrontBogie);
                    Frame(car.RearBogie);
                    Point(car.Front);
                    Point(car.Rear);
                    Axle(car.First);
                    Axle(car.Second);
                    Axle(car.Third);
                    Axle(car.Fourth);
                    if (service.Way == "high" && (car.First.Left - car.First.Right).Length == 0 &&
                        System.Math.Abs(car.Body.Centre.y - 7.4) < 1e-8 && car.First.Left.y == 10) ++overhead;
                    double crossing = service.Cars == 6 ? 155 : 70;
                    if (service.Way == "main" && System.Math.Abs(car.First.Left.x - crossing) < 1.75 &&
                        car.First.Left.y == 0 && car.First.Right.y == 0) ++deck;
                }
            }
            r.Put("cars", cars);
            r.Put("deck", deck);
            r.Put("suspended", overhead);
            r.Put("differences", differences);
            r.Put("complete", file.BaseStream.Position == file.BaseStream.Length);
        });

        [UnmanagedCallersOnly]
        public static int RailDepartures(byte* utf8, int length) => Call(utf8, length, r =>
        {
            using var partial = Railway.Build(r.Args[0].Replace("\"on\":\"main\",\"at\":\"a+100\"", "\"on\":\"road\",\"at\":\"r+5\""));
            r.Put("partial", !partial.Ok && partial.Available && partial.Sample(0, 0, 1, 0, out _) &&
                partial.Report.Contains("Attach loop to another track or cross the road without snapping."));
            using var narrow = Railway.Build(r.Args[0].Replace("-4.5", "-1.0"));
            r.Put("narrow", !narrow.Ok && narrow.Available && narrow.Trains.Length == 1 &&
                narrow.Report.Contains("Move loop farther from main to make room for a switch."));
            const string kind = """
                {"format":"jage-waykind","version":1,"name":"wired","rail":{"gauge":1.2},
                 "strips":[{"type":"overhead","width":1},{"type":"track","use":"rail","width":3.6}]}
                """;
            var custom = new RailPlan(r.Args[0].Replace("railway", "wired"));
            using var wired = custom.Dispatch(0, kind);
            r.Put("wired", wired.Ok && wired.Report.Contains("\"overhead\":true") &&
                wired.Sample(0, 0, 0, 0, out var car) && Math.Abs((car.First.Left-car.First.Right).Length-1.272) < 0.00001);
            var plan = new RailPlan(r.Args[0]);
            bool set = plan.SetTrain("main", 3, 72, [250], 5) && plan.CloseCrossings("main", true)
                && plan.SetWoodenSleepers("loop", true) && !plan.SetWoodenSleepers("missing", true);
            using var branch = plan.Dispatch();
            r.Put("built", set && branch.Ok && branch.Trains.Length == 1 && branch.Trains[0].Cars == 3);
            r.Put("switch", branch.Sample(0, 0, 9, 8, out var first) && first.Body.Centre.z < -4.49);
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
            r.Put("live", branch.CloseCrossings("main", false) && !branch.SetSwitch("loop", true, false, 1) &&
                branch.ControlReport.Contains("Wait until") && branch.SetSwitch("loop", true, false, 28) &&
                branch.Sample(0, 0, 9, 8, out var saved) && saved.Body.Centre.z == first.Body.Centre.z);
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
