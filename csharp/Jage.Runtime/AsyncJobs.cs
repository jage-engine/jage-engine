// source: own, manual 22 "Shared data, lists and jobs"
using System;
using System.Collections.Generic;
using System.Runtime.CompilerServices;
using System.Threading;
using Jage.Collections;

namespace Jage
{
    /// <summary>A job that runs to its end on its own, with no index range.</summary>
    public interface IJob
    {
        void Execute();
    }

    /// <summary>What a job started with Jobs.Schedule reports: poll IsDone in any frame, or Wait for it. A default counter is done.</summary>
    public readonly struct JobCounter
    {
        private readonly JobRun? _run;
        internal JobCounter(JobRun run) { _run = run; }

        public bool IsDone => _run == null || _run.IsDone;
        public void Wait() => _run?.Wait();

        /// <summary>done when every counter is</summary>
        public static JobCounter Combine(JobCounter a, JobCounter b) => new(new JobGroup(new[] { a, b }));
        public static JobCounter Combine(JobCounter a, JobCounter b, JobCounter c) => new(new JobGroup(new[] { a, b, c }));
        public static JobCounter Combine(ReadOnlySpan<JobCounter> all) => new(new JobGroup(all.ToArray()));
    }

    internal abstract class JobRun
    {
        public abstract bool IsDone { get; }
        public abstract void Wait();
    }

    internal sealed class JobGroup : JobRun
    {
        private readonly JobCounter[] _parts;
        public JobGroup(JobCounter[] parts) { _parts = parts; }

        public override bool IsDone
        {
            get
            {
                foreach (var p in _parts) if (!p.IsDone) return false;
                return true;
            }
        }

        public override void Wait()
        {
            foreach (var p in _parts) p.Wait();
        }
    }

    // These threads can wait across frames without occupying the simulation pool (manual 22, "Job threads").
    internal sealed class JobThread : JobRun
    {
        private const int StackBytes = 8 << 20;
        private const int Reserve = 2;       // the threads that stay for good
        private const int IdleMs = 10_000;   // every other one ends this long after its last job
        private readonly Action _body;
        private readonly JobCounter _after;
        private readonly object _lock = new();
        private volatile bool _done;
        private ExecutionContext? _context;

        private static readonly Queue<JobThread> Pending = new();  // the lock of the fields below, too
        private static readonly List<Worker> Idle = new();         // the one that went idle last is woken first
        private static int _coming;   // threads started or woken that have not looked at Pending yet
        private static int _created;

        private sealed class Worker
        {
            internal readonly SemaphoreSlim Wake = new(0);
            internal readonly Thread Thread = Thread.CurrentThread;
            internal bool Resting;
        }

        // the job threads started so far
        internal static int Created => Volatile.Read(ref _created);

        internal static void Prepare()
        {
            lock (Pending)
            {
                if (_created != 0) return;
                _created = _coming = Reserve;
            }
            for (int i = 0; i < Reserve; ++i) StartWorker();
        }

        private static void StartWorker() =>
            new Thread(Work, StackBytes) { IsBackground = true, Name = "jage-job" }.UnsafeStart();

        // waits, at most a second, until every job thread that is starting sleeps: from there on it allocates nothing
        internal static void AwaitStarted()
        {
            for (long end = Environment.TickCount64 + 1000; !Settled() && Environment.TickCount64 < end;) Thread.Sleep(1);
        }

        private static bool Settled()
        {
            lock (Pending)
            {
                if (_coming != 0) return false;
                foreach (var worker in Idle)
                    if ((worker.Thread.ThreadState & ThreadState.WaitSleepJoin) == 0) return false;
                return true;
            }
        }

        public JobThread([CalledPerEvent] Action body, JobCounter after)
        {
            _body = body;
            _after = after;
            _context = ExecutionContext.Capture();
            if (Created == 0) Prepare();
            Worker? woken = null;
            lock (Pending)
            {
                Pending.Enqueue(this);
                if (Idle.Count != 0)
                {
                    woken = Idle[^1];
                    Idle.RemoveAt(Idle.Count - 1);
                    ++_coming;
                }
            }
            woken?.Wake.Release();
        }

        private static void Work()
        {
            var clean = ExecutionContext.Capture()!;
            var me = new Worker();
            while (AwaitWork(me)) RunNext(me, clean);
        }

        // false when this thread had nothing to do for so long that it ends
        private static bool AwaitWork(Worker me)
        {
            while (me.Resting)
            {
                if (me.Wake.Wait(IdleMs)) break;
                lock (Pending)
                    if (Idle.Count > Reserve && Idle.Remove(me)) return false;
            }
            return true;
        }

        // a frame of its own, so that a waiting thread holds nothing of its last job
        [MethodImpl(MethodImplOptions.NoInlining)]
        private static void RunNext(Worker me, ExecutionContext clean)
        {
            JobThread job;
            bool start;
            lock (Pending)
            {
                --_coming;
                if (Rest(me)) return;
                job = Pending.Dequeue();
                // a thread stays free even if every running job waits for another job
                start = Idle.Count + _coming == 0;
                if (start)
                {
                    ++_coming;
                    ++_created;
                }
            }
            if (start) StartWorker();
            ExecutionContext.Run(job._context ?? clean, static state => ((JobThread)state!).Run(), job);
            job._context = null;
            // free before the job is done, so what its waiter schedules next finds this thread
            lock (Pending)
                if (!Rest(me)) ++_coming;
            lock (job._lock)
            {
                job._done = true;
                Monitor.PulseAll(job._lock);
            }
        }

        // goes idle when no job waits; under the lock
        private static bool Rest(Worker me)
        {
            me.Resting = Pending.Count == 0;
            if (me.Resting) Idle.Add(me);
            return me.Resting;
        }

        public override bool IsDone => _done;

        public override void Wait()
        {
            if (_done) return;
            lock (_lock)
                while (!_done) Monitor.Wait(_lock);
        }

        private void Run()
        {
            try
            {
                _after.Wait();
                // Temp allocations of the job outlive the frame that scheduled it
                using (TempArena.BeginJob()) _body();
            }
            catch (Exception e)
            {
                Fault.Report("jobs", "a scheduled job failed", e);
            }
        }
    }

    public static partial class Jobs
    {
        private sealed class ScheduledJob<T> where T : struct, IJob
        {
            private T _job;
            public ScheduledJob(in T job) { _job = job; }
            public void Execute() => _job.Execute();
        }

        private sealed class ScheduledRange<T> where T : struct, IJobParallelFor
        {
            private T _job;
            private readonly int _count, _batch;
            public ScheduledRange(in T job, int count, int batch) { _job = job; _count = count; _batch = batch; }
            public void Execute() => ParallelFor(ref _job, _count, _batch);
        }

        /// <summary>starts the job on a thread of its own after `after` is done; the job struct is copied, so outputs go through native containers</summary>
        public static JobCounter Schedule<T>(in T job, JobCounter after = default) where T : struct, IJob =>
            new(new JobThread(new ScheduledJob<T>(job).Execute, after));

        /// <summary>the same for an index range, run over the job pool by that thread</summary>
        public static JobCounter ScheduleParallelFor<T>(in T job, int count, int batch = 0, JobCounter after = default) where T : struct, IJobParallelFor =>
            new(new JobThread(new ScheduledRange<T>(job, count, batch).Execute, after));
    }
}
