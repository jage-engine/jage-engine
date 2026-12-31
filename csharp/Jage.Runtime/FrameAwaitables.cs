// source: own, manual 22 "Awaiting frames from game code"
using System;
using System.Collections.Generic;
using System.Runtime.CompilerServices;
using System.Runtime.ExceptionServices;
using System.Runtime.InteropServices;
using System.Threading;
using System.Threading.Tasks;

namespace Jage
{
    /// <summary>The frame waits of one behaviour's async code (manual 22, "Awaiting frames from game code").</summary>
    public readonly struct FrameAwaitables
    {
        private readonly Behaviours.AwaitContext _context;
        internal FrameAwaitables(Behaviours.AwaitContext context) => _context = context;
        public FrameAwaitable NextFrame(CancellationToken cancellation = default) => new(_context, AwaitPoint.Frame, cancellation);
        public FrameAwaitable FixedStep(CancellationToken cancellation = default) => new(_context, AwaitPoint.Fixed, cancellation);
        public FrameAwaitable EndOfFrame(CancellationToken cancellation = default) => new(_context, AwaitPoint.End, cancellation);
        public FrameAwaitable Seconds(double seconds, bool unscaled = false, CancellationToken cancellation = default)
        {
            if (!double.IsFinite(seconds) || seconds < 0) throw new ArgumentOutOfRangeException(nameof(seconds));
            return new(_context, unscaled ? AwaitPoint.Unscaled : AwaitPoint.Seconds, cancellation, seconds);
        }
        public FrameAwaitable Until([CalledPerFrame] Func<bool> condition, CancellationToken cancellation = default)
        {
            ArgumentNullException.ThrowIfNull(condition);
            return new(_context, AwaitPoint.Condition, cancellation, condition: condition);
        }
        public FrameAwaitable Background(CancellationToken cancellation = default) => new(_context, AwaitPoint.Background, cancellation);
        public FrameAwaitable MainThread(CancellationToken cancellation = default) => new(_context, AwaitPoint.Main, cancellation);
    }

    internal enum AwaitPoint : byte { Frame, Fixed, End, Seconds, Unscaled, Condition, Background, Main, Posted }

    public readonly struct FrameAwaitable : ICriticalNotifyCompletion
    {
        private readonly Behaviours.AwaitContext _context;
        private readonly AwaitPoint _point;
        private readonly CancellationToken _cancellation;
        private readonly double _seconds;
        private readonly Func<bool>? _condition;
        internal FrameAwaitable(Behaviours.AwaitContext context, AwaitPoint point, CancellationToken cancellation,
            double seconds = 0, [CalledPerFrame] Func<bool>? condition = null)
        {
            _context = context; _point = point; _cancellation = cancellation; _seconds = seconds; _condition = condition;
        }
        public FrameAwaitable GetAwaiter()
        {
            if (_context == null) throw new InvalidOperationException("an await needs Behaviours.Await(owner)");
            if (!_context.Stopped && _point != AwaitPoint.Main) _context.Runner.CheckThread();
            return this;
        }
        public bool IsCompleted => false;
        public void GetResult()
        {
            // A worker commits the hop once. Cancellation before that point resumes on the script thread.
            if (_point == AwaitPoint.Background && !_context.Runner.OnThread) return;
            if (_point == AwaitPoint.Condition && _context.ConditionCancellation is { } cancelled) throw cancelled;
            _cancellation.ThrowIfCancellationRequested();
        }
        public void OnCompleted([CalledPerEvent] Action continuation) => UnsafeOnCompleted(continuation);
        public void UnsafeOnCompleted([CalledPerEvent] Action continuation)
        {
            if (_context == null) throw new InvalidOperationException("an await needs Behaviours.Await(owner)");
            ArgumentNullException.ThrowIfNull(continuation);
            try { _context.Schedule(_point, continuation, _cancellation, _seconds, _condition); }
            catch (Exception e)
            {
                if (_context.Runner.OnThread) _context.Fail(e);
                else _context.PostFailure(e);
            }
        }
    }

    public static partial class Behaviours
    {
        private static readonly List<AwaitRunner> AwaitRunners = new();
        [ThreadStatic] private static AwaitContext? ActiveAwaitContext;
        [ThreadStatic] internal static World Presenting;
        private static volatile int ScriptThread;  // 0 until the first world runs; the lists here are this thread's

        // the await context code of this unit may come back to: another game's ends with a behaviour this unit does not know
        internal static AwaitContext? AwaitContextOf(Unit? unit) => ActiveAwaitContext is { Unit: { } own } && own != unit ? null : ActiveAwaitContext;

        // takes another game's await context off the thread and returns it for ShowAwait, null when there was none
        internal static AwaitContext? HideAwait(Unit? unit)
        {
            if (ActiveAwaitContext is not { } context || AwaitContextOf(unit) != null) return null;
            ActiveAwaitContext = null;
            SynchronizationContext.SetSynchronizationContext(null);
            return context;
        }
        internal static void ShowAwait(AwaitContext context)
        {
            ActiveAwaitContext = context;
            SynchronizationContext.SetSynchronizationContext(context);
        }

        internal static void PostTweenContinuation(AwaitContext context, Action continuation)
        {
            if (!context.Alive) return;
            if (context.Runner.Simulation.IsValid)
                context.Runner.Add(new Pending { Context = context, Point = AwaitPoint.Fixed, Continue = continuation });
            else
                context.Runner.Post(new Pending { Context = context, Point = AwaitPoint.Posted, Extra = (SendOrPostCallback)(static s => ((Action)s!)()), State = continuation });
        }

        // before the maps and lists of the script thread are read
        private static void RequireScriptThread(string what)
        {
            int script = ScriptThread;
            if (script != 0 && Environment.CurrentManagedThreadId != script)
                throw new InvalidOperationException(what + " runs on the script thread: await MainThread first");
        }

        public static FrameAwaitables Await(IBehaviour owner)
        {
            RequireScriptThread("Behaviours.Await");
            if (!ByBehaviour.TryGetValue(owner, out var attached) || attached.Gone)
                throw new InvalidOperationException("an await needs an attached behaviour");
            return new FrameAwaitables(Context(attached));
        }

        /// <summary>runs an async method of the behaviour; its fault reaches the script fault path with the behaviour's name</summary>
        public static void RunAsync(IBehaviour owner, [CalledInline] Func<FrameAwaitables, Task> method)
        {
            ArgumentNullException.ThrowIfNull(method);
            RequireScriptThread("Behaviours.RunAsync");
            if (!ByBehaviour.TryGetValue(owner, out var attached) || attached.Gone)
                throw new InvalidOperationException("an async method needs an attached behaviour");
            var context = Context(attached);
            context.Runner.CheckThread();
            if (!context.Alive) return;
            using var scope = new AwaitScope(context);
            try { context.Runner.Observe(context, method(new FrameAwaitables(context))); }
            catch (Exception e) { context.Fail(e); }
        }

        /// <summary>the continuations stored, observed tasks and background segments queued, over every world</summary>
        public static int PendingAwaits
        {
            get
            {
                int count = 0;
                foreach (var runner in AwaitRunners) count += runner.PendingCount;
                return count;
            }
        }

        /// <summary>the entry slots every world's runner holds, used or free</summary>
        public static int AwaitCapacity
        {
            get
            {
                int count = 0;
                foreach (var runner in AwaitRunners) count += runner.Capacity;
                return count;
            }
        }

        private static AwaitRunner Runner(World world)
        {
            ForgetEndedElsewhere();
            foreach (var runner in AwaitRunners) if (runner.World == world) return runner;
#pragma warning disable JAGE0018  // once per world
            var made = new AwaitRunner(world);
#pragma warning restore JAGE0018
            AwaitRunners.Add(made);
            return made;
        }

#pragma warning disable JAGE0018  // once per behaviour
        private static AwaitContext Context(Attached attached) => attached.Async ??= new AwaitContext(attached, Runner(attached.World));
#pragma warning restore JAGE0018

        private static readonly List<AwaitRunner> Ending = new();

        internal static void EndAwaitFrame()
        {
            if (AwaitRunners.Count == 0) return;
            Ending.AddRange(AwaitRunners);
            foreach (var runner in Ending) runner.EndFrame();
            Ending.Clear();
        }

        // play stop: no continuation runs after it; the behaviours' lifecycle ends with their units as before
        internal static void StopAwaits()
        {
            foreach (var runner in AwaitRunners) runner.Stop();
            AwaitRunners.Clear();
        }

        private readonly struct AwaitScope : IDisposable
        {
            private readonly SynchronizationContext? _previous;
            private readonly AwaitContext? _context;
            private readonly Unit? _unit;
            internal AwaitScope(AwaitContext context)
            {
                _previous = SynchronizationContext.Current;
                _context = ActiveAwaitContext;
                _unit = Dispatch.CurrentUnit;
                ActiveAwaitContext = context;
                Dispatch.CurrentUnit = context.Unit ?? _unit;
                SynchronizationContext.SetSynchronizationContext(context);
            }
            public void Dispose() { ActiveAwaitContext = _context; Dispatch.CurrentUnit = _unit; SynchronizationContext.SetSynchronizationContext(_previous); }
        }

        // one per behaviour: its async code's synchronization context, which posts back into the world's runner
        internal sealed class AwaitContext : SynchronizationContext
        {
            private readonly Attached _owner;
            internal readonly AwaitRunner Runner;
            private readonly List<BackgroundWork> _workers = new();
            internal OperationCanceledException? ConditionCancellation;
            internal volatile bool Stopped;
            internal readonly List<Task> Tasks = new(0);  // observed and not ended, in the order they started
            internal bool Observed;                       // in the runner's list of contexts with tasks
            private string? _name;

            internal AwaitContext(Attached owner, AwaitRunner runner) { _owner = owner; Runner = runner; runner.Track(this); }
            internal Unit? Unit => _owner.Unit;
            internal bool Alive => !Stopped && !_owner.Gone && !_owner.Failed;
            internal int WorkerCount { get { lock (this) return _workers.Count; } }
            internal bool CanResume => Alive && _owner.World.IsValid && _owner.World.Exists(_owner.Behaviour.HostEntity);
            internal void ResumeScene(Action continuation)
            {
                if (!Runner.OnThread)
                {
                    Post(static state => ((Action)state!)(), continuation);
                    return;
                }
                if (!CanResume) { Stop(); return; }
                using var scope = new AwaitScope(this);
                try { continuation(); }
                catch (Exception error) { Fail(error); }
            }

            public override SynchronizationContext CreateCopy() => this;
            public override void Post(SendOrPostCallback callback, object? state)
            {
                if (state is ExceptionDispatchInfo error && Runner.OnThread)
                {
                    if (Stopped && ActiveAwaitContext == this && error.SourceException is not OperationCanceledException)
                        ReportFault(error.SourceException);
                    else Fail(error.SourceException);
                    return;
                }
                Runner.Post(new Pending { Context = this, Point = AwaitPoint.Posted, Extra = callback, State = state });
            }
            public override void Send(SendOrPostCallback callback, object? state) => throw new NotSupportedException("script continuations use Post");

            internal void Schedule(AwaitPoint point, Action continuation, CancellationToken cancellation, double seconds, Func<bool>? condition)
            {
                if (Stopped) return;
                var pending = new Pending { Context = this, Point = point, Continue = continuation, Cancellation = cancellation,
                    Remaining = seconds, Extra = condition };
                if (point == AwaitPoint.Main) { Runner.Post(pending); return; }
                Runner.CheckThread();
                if (!Alive) { Stop(); return; }
                if (point == AwaitPoint.Background)
                {
                    if (cancellation.IsCancellationRequested) { Runner.Post(pending); return; }
                    var work = new BackgroundWork(this, continuation, cancellation);
                    lock (this)
                    {
                        if (Stopped) return;
                        _workers.Add(work);
                    }
                    ThreadPool.UnsafeQueueUserWorkItem(static w => w.Run(), work, false);
                    return;
                }
                Runner.Add(pending);
            }

            internal void Close()
            {
                lock (this)
                {
                    Stopped = true;
                    foreach (var work in _workers) work.Cancel();
                    _workers.Clear();
                }
            }

            internal void Stop()
            {
                Close();
                Runner.Discard(this);
            }

            internal void PostFailure(Exception error) => Runner.Post(new Pending { Context = this, Point = AwaitPoint.Posted, Extra = error });

            internal void Fail(Exception error)
            {
                if (Stopped || error is OperationCanceledException) return;
                _owner.Failed = true;
                Stop();
                ReportFault(error);
            }

            private void ReportFault(Exception error) =>
                ScriptFault.Report(_name ??= _owner.Behaviour.GetType().FullName ?? _owner.Behaviour.GetType().Name, error);

            // a hop onto the .NET thread pool; the segment runs without a script context until it awaits MainThread
            private sealed class BackgroundWork
            {
                private AwaitContext? _context;
                private Action? _continuation;
                private CancellationToken _cancellation;
                internal BackgroundWork(AwaitContext context, Action continuation, CancellationToken cancellation)
                { _context = context; _continuation = continuation; _cancellation = cancellation; }
                internal void Cancel() { _context = null; _continuation = null; _cancellation = default; }
                internal void Run()
                {
                    var context = Volatile.Read(ref _context);
                    if (context == null) return;
                    lock (context)
                    {
                        if (!context._workers.Remove(this) || context.Stopped) return;
                    }
                    var previous = SynchronizationContext.Current;
                    SynchronizationContext.SetSynchronizationContext(null);
                    // Temp allocations of the segment live until it awaits MainThread or ends
                    try
                    {
                        using var arena = Jage.Collections.TempArena.BeginJob();
                        if (_cancellation.IsCancellationRequested)
                            context.Runner.Post(new Pending { Context = context, Point = AwaitPoint.Main, Continue = _continuation, Cancellation = _cancellation });
                        else _continuation!();
                    }
                    catch (Exception e) { context.PostFailure(e); }
                    finally { Cancel(); SynchronizationContext.SetSynchronizationContext(previous); }
                }
            }
        }

        internal struct Pending
        {
            internal AwaitContext? Context;
            internal Action? Continue;
            internal object? Extra;   // the condition, a posted callback, a fault or an observed task
            internal object? State;
            internal CancellationToken Cancellation;
            internal long Sequence;
            internal ulong Due;
            internal double Remaining;
            internal AwaitPoint Point;
        }

        // A world's continuations, kept per point in the order the awaits were made; the behaviour hosts drive it.
        internal sealed class AwaitRunner
        {
            internal readonly World World;
            internal Simulation Simulation;
            internal readonly List<StepHost> Hosts = new();
            internal Unit? Owner => Hosts.Count != 0 ? Hosts[0].Owner : null;
            private readonly List<Pending> _fixed = new(), _frame = new(), _end = new(), _incoming = new(), _merge = new();
            private readonly List<AwaitContext> _observed = new();
            private readonly List<AwaitContext> _contexts = new();
            private int _thread;
            private bool _pumping, _stopped, _stepped;
            private ulong _step, _framePoint, _endPoint;
            private long _sequence;

            internal AwaitRunner(World world) { World = world; _thread = Environment.CurrentManagedThreadId; ScriptThread = _thread; }
            internal bool OnThread => Environment.CurrentManagedThreadId == _thread;
            internal void CheckThread()
            {
                if (!OnThread)
                    throw new InvalidOperationException("await MainThread before using a frame wait or the world");
            }
            internal void Add(Pending pending)
            {
                if (_stopped || pending.Context!.Stopped) return;
                if (!Simulation.IsValid) throw new InvalidOperationException("Behaviours.Install must bind the world before a frame wait");
                pending.Sequence = Interlocked.Increment(ref _sequence);
                switch (pending.Point)
                {
                    case AwaitPoint.Fixed: pending.Due = _step + 1; _fixed.Add(pending); break;
                    case AwaitPoint.End: pending.Due = _endPoint + 1; _end.Add(pending); break;
                    default: pending.Due = _framePoint + 1; _frame.Add(pending); break;
                }
            }
            internal void Post(Pending pending)
            {
                lock (_incoming)
                {
                    if (_stopped || pending.Context!.Stopped) return;
                    pending.Sequence = Interlocked.Increment(ref _sequence);
                    _incoming.Add(pending);
                }
            }
            internal void Observe(AwaitContext context, Task task)
            {
                ArgumentNullException.ThrowIfNull(task);
                if (_stopped || context.Stopped) return;
                if (task.IsCompleted) { Report(context, task); return; }
                context.Tasks.Add(task);
                if (context.Observed) return;
                context.Observed = true;
                _observed.Add(context);
            }
            private static void Report(AwaitContext context, Task task)
            {
                if (!task.IsFaulted || context.Stopped) return;
                var error = task.Exception!;
                context.Fail(error.InnerException ?? error);
            }
            // counted here, not read from the simulation, whose step a restore moves back
            internal void BeginStep()
            {
                ScriptThread = _thread = Environment.CurrentManagedThreadId;
                ++_step;
            }
            internal void EndStep()
            {
                if (!_stopped && World != Presenting && _framePoint == 0 && Simulation.FrameCount == 0) Drain(_fixed, _step);
                Pump(_fixed, AwaitPoint.Fixed, _step, false);
                _stepped = true;
            }
            internal void BeginFrame()
            {
                ScriptThread = _thread = Environment.CurrentManagedThreadId;
                Drain(_frame, ++_framePoint);
            }
            private void Drain(List<Pending> due, ulong now)
            {
                lock (_incoming)
                {
                    if (_incoming.Count == 0) return;
                    foreach (ref var incoming in CollectionsMarshal.AsSpan(_incoming)) incoming.Due = now;
                    Merge(due);
                    _incoming.Clear();
                }
            }
            // both lists are in sequence order: the posts join the entries without a sort
            private void Merge(List<Pending> due)
            {
                _merge.Clear();
                int a = 0, b = 0;
                while (a < due.Count || b < _incoming.Count)
                {
                    bool takeDue = b == _incoming.Count || (a < due.Count && due[a].Sequence < _incoming[b].Sequence);
                    _merge.Add(takeDue ? due[a++] : _incoming[b++]);
                }
                due.Clear();
                due.AddRange(_merge);
                _merge.Clear();
            }
            // a frame without a step (paused) still resumes the fixed waits whose token was cancelled
            internal void Frame()
            {
                if (!_stepped && _fixed.Count != 0) Pump(_fixed, AwaitPoint.Fixed, 0, true);
                _stepped = false;
                Pump(_frame, AwaitPoint.Frame, _framePoint, false);
            }
            internal void EndFrame()
            {
                if (_stopped) return;
                ++_endPoint;
                Pump(_end, AwaitPoint.End, _endPoint, false);
            }
            private void Pump(List<Pending> list, AwaitPoint point, ulong now, bool cancelledOnly)
            {
                if (_stopped || _pumping) return;
                _pumping = true;
                double scaled = 0, unscaled = 0;
                if (point == AwaitPoint.Frame && list.Count != 0) { scaled = Simulation.FrameSeconds; unscaled = Simulation.UnscaledFrameSeconds; }
                bool removed = false;
                try
                {
                    int count = list.Count;
                    for (int i = 0; i < count && !_stopped; ++i)
                    {
                        ref var slot = ref CollectionsMarshal.AsSpan(list)[i];
                        var context = slot.Context;
                        if (context == null) { removed = true; continue; }
                        bool cancelled = slot.Cancellation.IsCancellationRequested;
                        if (cancelledOnly && !cancelled) continue;
                        if (!cancelled)
                        {
                            if (slot.Due > now) continue;
                            if (slot.Point == AwaitPoint.Seconds || slot.Point == AwaitPoint.Unscaled)
                            {
                                slot.Remaining -= slot.Point == AwaitPoint.Unscaled ? unscaled : scaled;
                                if (slot.Remaining > 0) continue;
                            }
                        }
                        if (!context.CanResume) { context.Stop(); removed = true; continue; }
                        if (!cancelled && slot.Point == AwaitPoint.Condition)
                        {
                            bool met;
                            using (new AwaitScope(context))
                            {
                                try { met = ((Func<bool>)slot.Extra!)(); }
                                catch (OperationCanceledException e) { context.ConditionCancellation = e; met = true; }
                                catch (Exception e) { context.Fail(e); removed = true; continue; }
                            }
                            if (!met) continue;
                            slot = ref CollectionsMarshal.AsSpan(list)[i];
                            if (slot.Context == null || !context.CanResume) { context.Stop(); removed = true; continue; }
                        }
                        var run = slot;
                        slot = default;
                        removed = true;
                        using var scope = new AwaitScope(context);
                        try
                        {
                            if (run.Point != AwaitPoint.Posted) run.Continue!();
                            else if (run.Extra is SendOrPostCallback callback) callback(run.State);
                            else context.Fail((Exception)run.Extra!);
                        }
                        catch (Exception e) { context.Fail(e); }
                        finally { context.ConditionCancellation = null; }
                        if (context.Tasks.Count != 0) ReportTasks(context);
                    }
                    if (_observed.Count != 0) ReportTasks();
                }
                finally
                {
                    _pumping = false;
                    if (removed) Compact(list);
                }
            }
            // tasks that ended without a continuation here: on another thread, or in a synchronous part
            private void ReportTasks()
            {
                int kept = 0;
                for (int i = 0; i < _observed.Count; ++i)
                {
                    var context = _observed[i];
                    ReportTasks(context);
                    if (_stopped) return;
                    context.Observed = context.Tasks.Count != 0;
                    if (context.Observed) _observed[kept++] = context;
                }
                _observed.RemoveRange(kept, _observed.Count - kept);
            }
            // a fault stops the behaviour, which clears its list
            private static void ReportTasks(AwaitContext context)
            {
                var tasks = context.Tasks;
                for (int i = 0; i < tasks.Count;)
                {
                    var task = tasks[i];
                    if (!task.IsCompleted) { ++i; continue; }
                    tasks.RemoveAt(i);
                    Report(context, task);
                }
            }
            private static void Compact(List<Pending> list)
            {
                var span = CollectionsMarshal.AsSpan(list);
                int kept = 0;
                for (int i = 0; i < span.Length; ++i)
                    if (span[i].Context is { Stopped: false }) span[kept++] = span[i];
                if (kept < span.Length) list.RemoveRange(kept, span.Length - kept);
            }
            private static void Clear(List<Pending> list, AwaitContext context)
            {
                foreach (ref var slot in CollectionsMarshal.AsSpan(list)) if (slot.Context == context) slot = default;
            }
            internal void Discard(AwaitContext context)
            {
                Clear(_fixed, context);
                Clear(_frame, context);
                Clear(_end, context);
                context.Tasks.Clear();
                lock (_incoming) Clear(_incoming, context);
                _contexts.Remove(context);
                if (_pumping) return;  // the pump's end takes its slots and tasks out
                if (context.Observed) { context.Observed = false; _observed.Remove(context); }
                Compact(_fixed);
                Compact(_frame);
                Compact(_end);
                lock (_incoming) Compact(_incoming);
            }
            internal void Track(AwaitContext context)
            {
                if (_stopped || context.Unit is { Closing: true }) context.Stopped = true;
                else _contexts.Add(context);
            }
            internal void Stop()
            {
                lock (_incoming) { _stopped = true; _incoming.Clear(); }
                Drop(_fixed);
                Drop(_frame);
                Drop(_end);
                foreach (var context in _observed) context.Tasks.Clear();
                _observed.Clear();
                while (_contexts.Count != 0)
                {
                    var context = _contexts[^1];
                    _contexts.RemoveAt(_contexts.Count - 1);
                    context.Close();
                }
            }
            private void Drop(List<Pending> list)
            {
                if (!_pumping) { list.Clear(); return; }
                foreach (ref var slot in CollectionsMarshal.AsSpan(list)) slot = default;
            }
            internal int PendingCount
            {
                get
                {
                    int count = Used(_fixed) + Used(_frame) + Used(_end);
                    foreach (var context in _observed) count += context.Tasks.Count;
                    lock (_incoming) count += Used(_incoming);
                    foreach (var context in _contexts) count += context.WorkerCount;
                    return count;
                }
            }
            internal int Capacity => _fixed.Capacity + _frame.Capacity + _end.Capacity + _incoming.Capacity;
            private static int Used(List<Pending> list)
            {
                int count = 0;
                foreach (ref var slot in CollectionsMarshal.AsSpan(list)) if (slot.Context is { Stopped: false }) ++count;
                return count;
            }
        }
    }
}
