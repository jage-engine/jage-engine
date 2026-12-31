// source: own, manual 22 "Allocation analyser"
using System;

namespace Jage
{
    // The managed bytes the calling thread allocates over a stretch (manual 22, "Allocation analyser").
    internal readonly struct ThreadAllocations
    {
        // an upper bound on the unused rest a GC pause adds: CLR_SIZE (8 KiB + 32) plus a free-list rest below 48 bytes
        internal const long RetiredRestLimit = 8 * 1024 + 32 + 48;

        private readonly long _bytes;
        private readonly long _pauseTicks;

        private ThreadAllocations(long pauseTicks, long bytes)
        {
            _pauseTicks = pauseTicks;
            _bytes = bytes;
        }

        internal static ThreadAllocations Start()
        {
            long pauseTicks = GC.GetTotalPauseDuration().Ticks;
            return new ThreadAllocations(pauseTicks, GC.GetAllocatedBytesForCurrentThread());
        }

        // empties the thread's allocation buffer and waits a running background collection out, so a stretch that allocates nothing reads 0
        internal static ThreadAllocations StartEmpty()
        {
            GC.Collect(0, GCCollectionMode.Forced, blocking: true);
            return Start();
        }

        // the count as it stands, exact after StartEmpty
        internal long Bytes => GC.GetAllocatedBytesForCurrentThread() - _bytes;

        // false when a GC paused the runtime since Start and the bytes are no more than the retired rest of the context can be
        internal bool TryRead(out long bytes)
        {
            bytes = Bytes;
            return GC.GetTotalPauseDuration().Ticks == _pauseTicks || bytes > RetiredRestLimit;
        }
    }
}
