// The allocation counts of Expect and of a system call read 0 for a thread that allocates nothing while a background collection runs (manual 22).
using System;
using System.Diagnostics;
using System.Threading;
using Jage;
using Jage.Testing;

namespace RunnerFixture
{
    // A background gen2 collection over a graph whose concurrent mark outlasts the setup; the measured stretch waits for its end.
    internal static class RfBackgroundGc
    {
        private static object?[]? _graph;
        private static int _ended;
        internal static object? Keep;

        internal static void Hold()
        {
            _graph = new object?[1 << 20];
            for (int i = 0; i < _graph.Length; ++i) _graph[i] = new object?[1];
            GC.Collect();
            GC.WaitForPendingFinalizers();
        }

        internal static void Release() => _graph = null;

        internal static bool Ended => Volatile.Read(ref _ended) != 0;

        // starts the collection and leaves this thread a fresh allocation buffer with room left, which the collection's final mark voids
        internal static void Start()
        {
            long index = GC.GetGCMemoryInfo(GCKind.Background).Index;
            Volatile.Write(ref _ended, 0);
            var watcher = new Thread(() =>
            {
                long end = Stopwatch.GetTimestamp() + 10 * Stopwatch.Frequency;
                while (GC.GetGCMemoryInfo(GCKind.Background).Index == index && Stopwatch.GetTimestamp() < end) Thread.Sleep(1);
                if (GC.GetGCMemoryInfo(GCKind.Background).Index != index) Volatile.Write(ref _ended, 1);
            }) { IsBackground = true };
            GC.Collect(2, GCCollectionMode.Forced, blocking: false);
            watcher.Start();
            Keep = new object();
        }

        // spins without allocating until the collection ended or ten seconds passed
        internal static void AwaitEnd()
        {
            long end = Stopwatch.GetTimestamp() + 10 * Stopwatch.Frequency;
            while (!Ended && Stopwatch.GetTimestamp() < end) Thread.SpinWait(64);
        }
    }

    public class RunnerPassingAllocationCounts
    {
        private const int Attempts = 16;
        private static object? Sink;

        // Expect's blocking gen0 waits the running collection out, then empties the buffer the collection would void
        [Test]
        public void ExpectReadsNothingWhenCalledWhileABackgroundCollectionRuns()
        {
            RfBackgroundGc.Hold();
            try
            {
                int read = 0;
                string reads = "";
                for (int i = 0; i < Attempts; ++i)
                {
                    RfBackgroundGc.Start();
                    try
                    {
                        Expect.AllocationFree(RfBackgroundGc.AwaitEnd);
                    }
                    catch (ExpectationFailedException e)
                    {
                        ++read;
                        reads += e.Message.Substring(e.Message.LastIndexOf(':') + 1).Trim() + ";";
                    }
                    Expect.True(RfBackgroundGc.Ended, "the background collection ended before the action returned");
                }
                Expect.Equal(0, read, "actions that read bytes of {0}, reads {1}", Attempts, reads);
                RfBackgroundGc.Start();
                Expect.AllocatesGC(() => { RfBackgroundGc.AwaitEnd(); Sink = new object(); });
                RfBackgroundGc.Start();
                Expect.Throws<ExpectationFailedException>(() => Expect.AllocationFree(() => { RfBackgroundGc.AwaitEnd(); Sink = new object(); }));
            }
            finally
            {
                RfBackgroundGc.Release();
            }
        }

        [Test]
        public void ASystemCallCountsNothingWhenABackgroundCollectionEndsInIt()
        {
            _ = ThreadAllocations.Start().TryRead(out _);
            RfBackgroundGc.Hold();
            try
            {
                int read = 0;
                string reads = "";
                for (int i = 0; i < Attempts; ++i)
                {
                    RfBackgroundGc.Start();
                    var call = ThreadAllocations.Start();
                    RfBackgroundGc.AwaitEnd();
                    bool counted = call.TryRead(out long bytes);
                    Expect.True(RfBackgroundGc.Ended, "the background collection ended inside the call");
                    if (counted && bytes != 0) ++read;
                    reads += bytes + (counted ? " counted;" : " refused;");
                }
                Expect.Equal(0, read, "calls that counted bytes of {0}, reads {1}", Attempts, reads);
            }
            finally
            {
                RfBackgroundGc.Release();
            }
        }

        // a call no collection suspends: one that does reads 0 by design, so a suspension in this short window takes the next call
        [Test]
        public void ASystemCallCountsOneObject()
        {
            _ = ThreadAllocations.Start().TryRead(out _);
            long bytes = 0;
            bool counted = false;
            for (int i = 0; i < 3; ++i)
            {
                long paused = GC.GetTotalPauseDuration().Ticks;
                var call = ThreadAllocations.Start();
                Sink = new object();
                counted = call.TryRead(out bytes);
                if (GC.GetTotalPauseDuration().Ticks == paused) break;
            }
            Expect.True(counted && bytes > 0, "one object counted, read {0}", bytes);
        }

        // above the retired rest a collection can add, a suspended call counts what it read; a call no pause reached takes the next
        [Test]
        public void ASystemCallCountsMoreThanTheRestLimitWhenABackgroundCollectionEndsInIt()
        {
            _ = ThreadAllocations.Start().TryRead(out _);
            RfBackgroundGc.Hold();
            try
            {
                long bytes = 0;
                bool counted = false;
                bool suspended = false;
                int attempt = 0;
                while (!suspended && attempt < Attempts)
                {
                    ++attempt;
                    RfBackgroundGc.Start();
                    long paused = GC.GetTotalPauseDuration().Ticks;
                    var call = ThreadAllocations.Start();
                    Sink = new byte[2 * ThreadAllocations.RetiredRestLimit];
                    RfBackgroundGc.AwaitEnd();
                    counted = call.TryRead(out bytes);
                    Expect.True(RfBackgroundGc.Ended, "the background collection ended, attempt {0}", attempt);
                    suspended = GC.GetTotalPauseDuration().Ticks != paused;
                }
                Expect.True(suspended, "a collection suspended one of {0} calls", Attempts);
                Expect.True(counted && bytes > 2 * ThreadAllocations.RetiredRestLimit, "the array counted, read {0}", bytes);
            }
            finally
            {
                RfBackgroundGc.Release();
            }
        }
    }
}
