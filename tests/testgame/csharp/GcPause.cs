// The hook "gc-pause": a background gen2 ends inside the call of a system that allocates nothing (manual 22, "Allocation analyser").
using System;
using System.Collections.Generic;
using System.Threading;
using Jage;

namespace TestGame
{
    public static class GcPause
    {
        public const int Rounds = 3, MaxAttempts = 20, LastStep = 250;
        internal static bool Running;
        internal static int Seen, Attempts;
        internal static bool Done => Seen >= Rounds || Attempts >= MaxAttempts;

        public static void Add(GameSetup game)
        {
            game.Add(new GcPauseTrigger());
            game.Add(new GcPauseQuiet());
        }

        private static long _spins;
        private static int _stop;

        // the hook "gc-hijack": collections while another thread spins in managed code, so the GC suspends it with a signal
        public static void SpinWhileCollecting()
        {
            var spinner = new Thread(SpinUntilStopped) { IsBackground = true };
            spinner.Start();
            while (Volatile.Read(ref _spins) == 0) Thread.Yield();
            int before = GC.CollectionCount(0);
            for (int i = 0; i < 8; ++i) GC.Collect();
            Volatile.Write(ref _stop, 1);
            spinner.Join();
#pragma warning disable JAGE0001
            Console.WriteLine("testgame gc-hijack: " + (GC.CollectionCount(0) - before) + " collections while a thread spun");
#pragma warning restore JAGE0001
        }

        private static void SpinUntilStopped()
        {
            while (Volatile.Read(ref _stop) == 0) Volatile.Write(ref _spins, _spins + 1);
        }
    }

    // starts a background gen2 that has not ended when its call returns
    public sealed class GcPauseTrigger : ISystem
    {
        private readonly List<object> _marked = new();
        private object? _fresh;

        public void Declare(SystemBuilder b) => b.Name("tg-gc-trigger").WritesElsewhere<TgHealth>().Order(8);

#pragma warning disable JAGE0001  // the trigger allocates the heap a background gen2 marks
        public void OnUpdate(ref SystemContext ctx)
        {
            GcPause.Running = false;
            if (GcPause.Done) { _marked.Clear(); _fresh = null; return; }
            ++GcPause.Attempts;
            if (_marked.Count == 0)
                for (int i = 0; i < 2_000_000; ++i) _marked.Add(new object());
            long background = GC.GetGCMemoryInfo(GCKind.Background).Index, blocking = GC.GetGCMemoryInfo(GCKind.FullBlocking).Index;
            int gen2 = GC.CollectionCount(2);
            // the collection marks the retained objects concurrently after the call returns; the object takes a buffer it voids
            GC.Collect(2, GCCollectionMode.Forced, blocking: false);
            _fresh = new object();
            GcPause.Running = GC.CollectionCount(2) != gen2 && GC.GetGCMemoryInfo(GCKind.Background).Index == background
                && GC.GetGCMemoryInfo(GCKind.FullBlocking).Index == blocking;
        }
#pragma warning restore JAGE0001
    }

    // spins without allocating until the running background gen2 pauses the runtime again
    public sealed class GcPauseQuiet : ISystem
    {
        public void Declare(SystemBuilder b) => b.Name("tg-gc-quiet").WritesElsewhere<TgHealth>().Order(9);

        public void OnUpdate(ref SystemContext ctx)
        {
            if (GcPause.Running)
            {
                TimeSpan start = GC.GetTotalPauseDuration();
                long end = Environment.TickCount64 + 2_000;
                while (GC.GetTotalPauseDuration() == start && Environment.TickCount64 < end) { }
                if (GC.GetTotalPauseDuration() != start) ++GcPause.Seen;
            }
            if (GcPause.Seen < GcPause.Rounds && (GcPause.Attempts >= GcPause.MaxAttempts || ctx.Step == GcPause.LastStep))
                throw new InvalidOperationException("JAGE_TESTGAME_HOOK=gc-pause: a background gen2 paused " + GcPause.Seen + " of " + GcPause.Attempts + " calls");
        }
    }
}
