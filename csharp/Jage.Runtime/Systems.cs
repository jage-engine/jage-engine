// source: boost2013, eastlake2026, own, manual 22 "C# surface"
using System;
using System.Collections.Generic;
using System.Diagnostics.CodeAnalysis;
using System.Reflection;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Runtime.Loader;
using System.Threading;
using Jage.Native;

namespace Jage.Components
{
    /// <summary>A shared update interval in base steps. Set the value on entities with World.SetShared or CommandBuffer.SetShared.</summary>
    public partial struct SimulationLod : ISharedComponent<SimulationLod>
    {
        public static SimulationLod Sleeping => default;
        public readonly bool IsValid => phase < period || (period == 0 && phase == 0);
        public static ulong Pack(in SimulationLod value) => value.period | ((ulong)value.phase << 32);
        public static SimulationLod Unpack(ulong value) => new() { period = unchecked((uint)value), phase = (uint)(value >> 32) };
    }
}

namespace Jage
{
    // A game's handlers in the runtime's statics (manual 22, "Runtime statics"): a delegate is a context's when its method or its target is.
    internal static class GameHandlers
    {
        // the handlers left once the owner's are out; the same list when the owner has none in it
        internal static T? Drop<T>(T? handlers, AssemblyLoadContext? owner) where T : Delegate
        {
            if (handlers == null || owner == null || !RuntimeFeature.IsDynamicCodeSupported) return null;
            Delegate? kept = null;
            bool dropped = false;
            foreach (Delegate handler in handlers.GetInvocationList())
            {
                if (Owns(owner, handler)) dropped = true;
                else kept = Delegate.Combine(kept, handler);
            }
            return dropped ? (T?)kept : handlers;
        }

        // the context's code or types, also inside a delegate or a runtime closure the target holds (manual 22, "Runtime statics")
        // true under NativeAOT, where one game runs and ILC trims the walk with the method metadata it would keep
        internal static bool Owns(AssemblyLoadContext owner, Delegate handler) => !RuntimeFeature.IsDynamicCodeSupported || Owns(owner, handler, 2);

        [UnconditionalSuppressMessage("Trimming", "IL2075", Justification = "CoreCLR hosting only: a context is only given where games load into one")]
        private static bool Owns(AssemblyLoadContext owner, Delegate handler, int depth)
        {
            MethodInfo method = handler.Method;
            if (Holds(owner, method.Module.Assembly) || (method.DeclaringType != null && TypeOwned(owner, method.DeclaringType))) return true;
            if (method.IsGenericMethod)
                foreach (Type argument in method.GetGenericArguments())
                    if (TypeOwned(owner, argument)) return true;
            object? target = handler.Target;
            if (target == null) return false;
            if (target is Delegate inner) return depth > 0 && Owns(owner, inner, depth - 1);
            Type type = target.GetType();
            if (TypeOwned(owner, type)) return true;
            if (depth == 0 || type.Assembly != typeof(GameHandlers).Assembly || !type.IsDefined(typeof(CompilerGeneratedAttribute), false)) return false;
            foreach (FieldInfo field in type.GetFields(BindingFlags.Instance | BindingFlags.Public | BindingFlags.NonPublic))
            {
                object? value = field.GetValue(target);
                if (value is Delegate captured ? Owns(owner, captured, depth - 1) : value != null && TypeOwned(owner, value.GetType())) return true;
            }
            return false;
        }

        // an object of the context's types, kept by a list of the runtime
        internal static bool Made(AssemblyLoadContext owner, object made) => !RuntimeFeature.IsDynamicCodeSupported || TypeOwned(owner, made.GetType());

        private static bool Holds(AssemblyLoadContext owner, Assembly assembly) => AssemblyLoadContext.GetLoadContext(assembly) == owner;

        private static bool TypeOwned(AssemblyLoadContext owner, Type type)
        {
            if (Holds(owner, type.Assembly)) return true;
            if (!type.IsGenericType) return false;
            foreach (Type argument in type.GetGenericArguments())
                if (TypeOwned(owner, argument)) return true;
            return false;
        }

        internal static Dispatch.OwnerScope Scope(Delegate handler) => new(Hosting.Host.OwnerOf(handler));

        // the game whose code the callback is, else the one noted when it was given, unless that one has left
        internal static Dispatch.OwnerScope Scope(object? callback, Unit? noted) =>
            new((callback is Delegate code ? Hosting.Host.OwnerOf(code) : null) ?? (noted is { Closing: false } ? noted : null));

        internal static void Invoke(Action? handlers)
        {
            if (handlers == null) return;
            if (!RuntimeFeature.IsDynamicCodeSupported) { handlers(); return; }
            foreach (Action h in Delegate.EnumerateInvocationList(handlers))
            {
                using var _ = Scope(h);
                h();
            }
        }

        internal static void Invoke<T1>(Action<T1>? handlers, T1 a1)
        {
            if (handlers == null) return;
            if (!RuntimeFeature.IsDynamicCodeSupported) { handlers(a1); return; }
            foreach (Action<T1> h in Delegate.EnumerateInvocationList(handlers))
            {
                using var _ = Scope(h);
                h(a1);
            }
        }

        internal static void Invoke<T1, T2>(Action<T1, T2>? handlers, T1 a1, T2 a2)
        {
            if (handlers == null) return;
            if (!RuntimeFeature.IsDynamicCodeSupported) { handlers(a1, a2); return; }
            foreach (Action<T1, T2> h in Delegate.EnumerateInvocationList(handlers))
            {
                using var _ = Scope(h);
                h(a1, a2);
            }
        }

        internal static void Invoke<T1, T2, T3>(Action<T1, T2, T3>? handlers, T1 a1, T2 a2, T3 a3)
        {
            if (handlers == null) return;
            if (!RuntimeFeature.IsDynamicCodeSupported) { handlers(a1, a2, a3); return; }
            foreach (Action<T1, T2, T3> h in Delegate.EnumerateInvocationList(handlers))
            {
                using var _ = Scope(h);
                h(a1, a2, a3);
            }
        }
    }

    public enum SystemGroup : uint { Simulation = 0, LateSimulation = 1, Presentation = 2, Input = 3, Predicted = 4 }

    /// <summary>A system the engine or a C++ module declared with JAGE_SYSTEM; the generated Jage.Systems.Declared holds them.</summary>
    public readonly struct DeclaredSystem
    {
        public DeclaredSystem(string name, ulong hash, string subsystem, SystemGroup group, uint hz, uint phase, int order, ulong[] reads, ulong[] writes)
        {
            Name = name; Hash = hash; Subsystem = subsystem; Group = group; Hz = hz; Phase = phase; Order = order; Reads = reads; Writes = writes;
        }
        public string Name { get; }
        public ulong Hash { get; }
        public string Subsystem { get; }
        public SystemGroup Group { get; }
        public uint Hz { get; }
        public uint Phase { get; }
        public int Order { get; }
        public ulong[] Reads { get; }
        public ulong[] Writes { get; }
    }

    /// <summary>What a system declares in Declare: its name, group, rate and order, and the components it reads and writes, which make its query and the scheduler's dependencies.</summary>
    public sealed class SystemBuilder
    {
        internal string SystemName = "system";
        internal string? SystemDoc;
        internal SystemGroup SystemGroupValue = SystemGroup.Simulation;
        internal uint Rate, PhaseValue;
        internal bool UseSimulationLod;
        internal int OrderValue;
        internal bool HasWith;
        internal readonly List<ulong> All = new(), None = new(), Reads = new(), Writes = new(), Present = new(), Disabled = new(), SharedTypes = new(), SharedValues = new();

        /// <summary>Takes the rate, group, order and the component access of a C++ declaration; the query types stay the system's own.</summary>
        public SystemBuilder From(in DeclaredSystem d)
        {
            SystemName = d.Name; SystemGroupValue = d.Group; Rate = d.Hz; PhaseValue = d.Phase; OrderValue = d.Order;
            Reads.AddRange(d.Reads);
            Writes.AddRange(d.Writes);
            return this;
        }
        /// <summary>The system's name in the profiler, the logs and the editor.</summary>
        public SystemBuilder Name(string name) { SystemName = name; return this; }
        /// <summary>A line that describes the system (jage docs, the editor).</summary>
        public SystemBuilder Doc(string doc) { SystemDoc = doc; return this; }
        /// <summary>The group the system runs in, Simulation by default.</summary>
        public SystemBuilder Group(SystemGroup group) { SystemGroupValue = group; return this; }
        /// <summary>Runs the system at this rate instead of every step.</summary>
        public SystemBuilder Hz(uint hz) { Rate = hz; return this; }
        /// <summary>The step a reduced-rate system runs on within its period.</summary>
        public SystemBuilder Phase(uint phase) { PhaseValue = phase; return this; }
        /// <summary>The order among the systems of its group.</summary>
        public SystemBuilder Order(int order) { OrderValue = order; return this; }
        /// <summary>The query needs component T and the system reads it.</summary>
        public SystemBuilder Read<T>() where T : unmanaged, IComponent { All.Add(T.TypeHash); Reads.Add(T.TypeHash); return this; }
        /// <summary>The query needs component T and the system writes it.</summary>
        public SystemBuilder Write<T>() where T : unmanaged, IComponent { All.Add(T.TypeHash); Writes.Add(T.TypeHash); return this; }
        /// <summary>The query needs component T; the system touches no value of it.</summary>
        public SystemBuilder With<T>() where T : unmanaged, IComponent { HasWith = true; All.Add(T.TypeHash); return this; }
        /// <summary>The query leaves out the rows with component T.</summary>
        public SystemBuilder Without<T>() where T : unmanaged, IComponent { None.Add(T.TypeHash); return this; }
        /// <summary>the rows that carry T in either enable state</summary>
        public SystemBuilder WithPresent<T>() where T : unmanaged, IComponent { Present.Add(T.TypeHash); return this; }
        /// <summary>the rows whose T is present and off</summary>
        public SystemBuilder WithDisabled<T>() where T : unmanaged, IComponent, IEnableable { Disabled.Add(T.TypeHash); return this; }
        /// <summary>the rows that carry T in either state, whose bit the system turns on and off (a write of T)</summary>
        public SystemBuilder Toggles<T>() where T : unmanaged, IComponent, IEnableable { Present.Add(T.TypeHash); Writes.Add(T.TypeHash); return this; }
        /// <summary>Run this fixed-step chunk system only on due SimulationLod groups, with the group's delta time.</summary>
        public SystemBuilder WithSimulationLod() { UseSimulationLod = true; return this; }
        /// <summary>the chunks whose shared value of T is this one</summary>
        public SystemBuilder WithShared<T>(in T value) where T : unmanaged, ISharedComponent<T> { SharedTypes.Add(T.TypeHash); SharedValues.Add(T.Pack(value)); return this; }
        /// <summary>The system reads component T outside its query (another entity's), for the scheduler.</summary>
        public SystemBuilder ReadsElsewhere<T>() where T : unmanaged, IComponent { Reads.Add(T.TypeHash); return this; }
        /// <summary>The system writes component T outside its query (another entity's), for the scheduler.</summary>
        public SystemBuilder WritesElsewhere<T>() where T : unmanaged, IComponent { Writes.Add(T.TypeHash); return this; }
    }

    /// <summary>What a system's call gets: its world, the step's time and the world's command buffer.</summary>
    public unsafe ref struct SystemContext
    {
        private readonly JageTick* _t;
        /// <summary>The world the system runs on.</summary>
        public readonly World World;
        internal SystemContext(JageWorld* w, JageTick* t) { World = new World(w); _t = t; }
        internal SystemContext(World world, JageTick* t) { World = world; _t = t; }
        /// <summary>The time this step advances, in seconds.</summary>
        public float DeltaTime => (float)_t->dt;
        /// <summary>DeltaTime as a double.</summary>
        public double DeltaTimeExact => _t->dt;
        /// <summary>DeltaTime in nanoseconds.</summary>
        public long DeltaTimeNs => _t->dt_ns;
        /// <summary>The number of the simulation step; in a joined client's world the server's, so it jumps when the client joins.</summary>
        public ulong Step => _t->step;
        public ulong Cycle => _t->cycle;
        /// <summary>The simulation's UTC time in nanoseconds since the Unix epoch.</summary>
        public long UtcNs => _t->utc_ns;
        public double Alpha => _t->alpha;
        /// <summary>The seconds this world has run; in the Presentation group the frame's. In the Predicted group of a joined client the server's: Step over the tick rate.</summary>
        public double ElapsedTime => _t->elapsed;
        /// <summary>Where the picture is seen from: the Scene view's camera in Edit Mode, else the world's main camera (the identity without one and on a dedicated server).</summary>
        public ViewPose View => EditModeFrame.Running ? EditModeFrame.View : ViewPose.OfMainCamera(World);
        /// <summary>Goes up when colliders came or went (a streamed chunk, an edit): what was placed by a physics query is placed again. 0 while a game runs.</summary>
        public ulong CollidersRevision => EditModeFrame.Running ? EditModeFrame.CollidersRevision : 0;
        /// <summary>The world's command buffer: structural changes made from a system.</summary>
        public Commands Commands => World.Commands;
        /// <summary>Declared incoming accesses are joined before this callback; ParallelFor also joins before returning.</summary>
        public JobCounter Dependency => default;
    }

    /// <summary>A system that runs on the main thread: OnUpdate once per run of the system, with ctx.World and ctx.Commands.</summary>
    public interface ISystem
    {
        /// <summary>Declares the system once: name, components, rate (SystemBuilder).</summary>
        void Declare(SystemBuilder b);
        /// <summary>Called when the system is registered during game setup, before boot scenes load.</summary>
        void OnCreate(World world) { }
        /// <summary>Called once before the system's first OnUpdate, after boot scenes have loaded and their assets are bound.</summary>
        void OnStart(World world) { }
        /// <summary>Called on every run of the system.</summary>
        void OnUpdate(ref SystemContext ctx);
        /// <summary>Called when the system is removed.</summary>
        void OnDestroy() { }
    }

    /// <summary>A system that runs on job workers: Execute once per chunk of the query Declare names, in parallel; structural changes go through ctx.Commands.</summary>
    public interface IChunkSystem
    {
        void Declare(SystemBuilder b);
        /// <summary>Called for each chunk of the declared query, on job workers.</summary>
        void Execute(ref SystemContext ctx, in Chunk chunk);
    }

    internal static class ScriptFault
    {
        internal static void Report(string name, Exception error) => Log.Error("script", $"{name} threw and is stopped: {error}");
    }

    internal sealed unsafe class SystemBox
    {
        internal ISystem? Main;
        internal IChunkSystem? Chunk;
        internal JageSim* Sim;
        internal World World;
        internal uint Id;
        internal string Name = "";
        internal bool Started;
        internal bool Failed;
        internal bool Disabled;  // switched off from outside (SystemRef.Enabled, a group's Enabled)
        internal SystemBuilder? Builder;
        internal GCHandle Handle;
        internal Unit? Owner;
        internal static readonly List<SystemBox> Live = new();
        private static readonly Dictionary<nint, SystemBox> ByHandle = new();

        internal static void Track(nint ptr, SystemBox box) { lock (ByHandle) ByHandle[ptr] = box; }

        internal static bool HasSystem(JageSim* sim, string name)
        {
            foreach (var box in Live)
                if (box.Sim == sim && box.Name == name) return true;
            return false;
        }

        internal static void ReleaseRuntime(JageSim* sim)
        {
            if (sim == null || !Engine.Attached) return;
            List<(nint Sim, uint Id)>? drop = null;
            foreach (var box in Live)
            {
                if (box.Owner != null || box.Sim != sim) continue;
                (drop ??= new List<(nint, uint)>()).Add(((nint)box.Sim, box.Id));
            }
            if (drop == null) return;
            foreach (var item in drop) Engine.Api->sim_remove_system((JageSim*)item.Sim, item.Id);
        }

        internal static void ReleaseAllRuntime()
        {
            if (!Engine.Attached) return;
            List<(nint Sim, uint Id)>? drop = null;
            foreach (var box in Live)
            {
                if (box.Owner != null) continue;
                (drop ??= new List<(nint, uint)>()).Add(((nint)box.Sim, box.Id));
            }
            if (drop == null) return;
            foreach (var item in drop) Engine.Api->sim_remove_system((JageSim*)item.Sim, item.Id);
        }

        internal static void ReleaseByHandle(nint ptr)
        {
            SystemBox? box;
            lock (ByHandle) { if (!ByHandle.Remove(ptr, out box)) return; }
            box.Owner?.Systems.Remove(box);
            try { box.Main?.OnDestroy(); }
            catch (Exception e) { Fault.Report("script", $"{box.Name}.OnDestroy threw", e, box.Sim); }
            if (box.Handle.IsAllocated) box.Handle.Free();
            Live.Remove(box);
            box.Main = null;
            box.Chunk = null;
        }

        internal void Fail(Exception e)
        {
            Failed = true;
            Fault.Report("script", $"{Name} threw and is stopped", e, Sim, Id);
        }
    }

    // runs the code inside as the given unit (the outer one when null), as a system's update runs as its unit
    internal readonly ref struct RunsAs
    {
        private readonly Dispatch.OwnerScope _scope;
        internal RunsAs(Unit? unit) { _scope = new Dispatch.OwnerScope(unit ?? Dispatch.CurrentUnit); }
        public void Dispose() => _scope.Dispose();
    }

    // names this behaviour as what the thread runs, inside its runner's system
    internal readonly ref struct RunsFor
    {
        private readonly object? _previous;
        internal RunsFor(IBehaviour behaviour) { _previous = Dispatch.Running; Dispatch.Running = behaviour; }
        public void Dispose() => Dispatch.Running = _previous;
    }

    // names the start of the game that runs on this thread (Setup, OnCreate, OnStart), for the line of a call that finds no renderer
    internal readonly ref struct Starts
    {
        [ThreadStatic] private static string? _now, _of;
        private readonly string? _outerNow, _outerOf;
        internal Starts(string now, string of) { _outerNow = _now; _outerOf = _of; _now = now; _of = of; }
        public void Dispose() { _now = _outerNow; _of = _outerOf; }
        internal static string Here => _now == null ? "the game's code" : $"{_now} of {_of}";
    }

    internal static class NoRenderer
    {
        private static readonly HashSet<string> SaidOfNoUnit = new();

        // a call whose work is lost because the run has no renderer yet says so, once a game, call and place
        internal static void Lost(string call, string lost)
        {
            if (!Engine.Attached || SystemInfo.GraphicsDeviceName.Length != 0) return;
            string line = $"{call} in {Starts.Here} {lost}: the run has no renderer at that moment";
            var said = Unit.Creating?.LostCalls ?? SaidOfNoUnit;
            lock (said) if (!said.Add(line)) return;
            if (Application.IsEditor) Log.Warning("render", line); else Log.Info("render", line);
        }
    }

    internal static unsafe class Dispatch
    {
        // whose code the thread runs: every entry into a game's code sets it and puts the outer one back, so the innermost entry decides
        [ThreadStatic] internal static Unit? CurrentUnit;

        // runs the code inside as exactly this unit, as none when null, and outside another game's await
        internal readonly struct OwnerScope : IDisposable
        {
            private readonly Unit? _previous;
            private readonly Behaviours.AwaitContext? _hidden;
            internal OwnerScope(Unit? unit)
            {
                _previous = CurrentUnit;
                _hidden = Behaviours.HideAwait(unit);
                CurrentUnit = unit;
            }
            public void Dispose()
            {
                CurrentUnit = _previous;
                if (_hidden != null) Behaviours.ShowAwait(_hidden);
            }
        }

        // the system or behaviour this thread runs outside a job, for an exception's text, and the world of its system
        [ThreadStatic] internal static object? Running;
        [ThreadStatic] private static ulong _runningWorld;
        [ThreadStatic] private static bool _stepping;
        internal static string RunningName => NameOf(OwnerOfJob() ?? Running);
        private static string NameOf(object? who) => who switch
        {
            SystemBox box => "system " + box.Name,
            IBehaviour behaviour => "behaviour " + (behaviour.GetType().FullName ?? behaviour.GetType().Name),
            _ => "",
        };
        [UnmanagedCallersOnly]
        internal static void Main(JageWorld* w, JageTick* t, void* user)
        {
            var box = (SystemBox)GCHandle.FromIntPtr((nint)user).Target!;
            if (box.Failed || box.Disabled) return;
            var allocations = ThreadAllocations.Start();
            var previous = CurrentUnit;
            var running = Running;
            ulong world = _runningWorld;
            bool stepping = _stepping;
            _stepping = box.Builder != null && box.Builder.SystemGroupValue != SystemGroup.Presentation;
            CurrentUnit = box.Owner;
            Running = box;
            try
            {
                var ctx = new SystemContext(box.World.Handle == w && box.World.IsValid ? box.World : new World(w), t);
                _runningWorld = ctx.World.Id;
                if (!box.Started)
                {
                    box.Started = true;
                    using var starts = new Starts("OnStart", box.Name);
                    box.Main!.OnStart(ctx.World);
                }
                box.Main!.OnUpdate(ref ctx);
            }
            catch (Exception e) { box.Fail(e); }
            finally { CurrentUnit = previous; Running = running; _runningWorld = world; _stepping = stepping; }
            if (allocations.TryRead(out long bytes) && bytes != 0) Engine.Api->managed_alloc(box.Sim, box.Id, bytes);
        }

        // Padded per-worker chunk depth indexed by jobs_current_worker so fresh workers never allocate managed TLS.
        private const int MaxTrackedWorkers = 1024;
        private const int CacheLineInts = 16;
        private static readonly int[] ChunkDepth = new int[MaxTrackedWorkers * CacheLineInts];

        // Non-job thread fallback in its own type with NoInlining accessors so job workers never touch TLS.
        private static class UntrackedChunkDepth
        {
            [ThreadStatic] private static int _depth;
            [ThreadStatic] private static JobRun _run;
            [MethodImpl(MethodImplOptions.NoInlining)] internal static JobRun Run() => _run;
            [MethodImpl(MethodImplOptions.NoInlining)] internal static void SetRun(in JobRun run) => _run = run;
            [MethodImpl(MethodImplOptions.NoInlining)] internal static bool Active() => _depth != 0;
            [MethodImpl(MethodImplOptions.NoInlining)] internal static void Enter() => _depth++;
            [MethodImpl(MethodImplOptions.NoInlining)] internal static void Exit() => _depth--;
        }

        // What a worker's managed code runs for, by worker as ChunkDepth: the world whose rows other workers walk meanwhile, and who asked.
        internal struct JobRun
        {
            internal ulong World;      // 0: no job
            internal object? Owner;    // the system or behaviour, null when neither ran
            internal bool Chunk;       // a chunk system's Execute, else a parallel job
        }
        private const int CacheLineRuns = 4;
        private static readonly JobRun[] JobRuns = new JobRun[MaxTrackedWorkers * CacheLineRuns];

        private static JobRun RunOf(uint worker) => worker < MaxTrackedWorkers ? JobRuns[(int)worker * CacheLineRuns] : UntrackedChunkDepth.Run();
        internal static JobRun EnterJob(in JobRun run)
        {
            uint worker = Engine.Api->jobs_current_worker();
            JobRun previous = RunOf(worker);
            SetRun(run, worker);
            return previous;
        }
        internal static void LeaveJob(in JobRun previous) => SetRun(previous, Engine.Api->jobs_current_worker());
        private static void SetRun(in JobRun run, uint worker)
        {
            if (worker < MaxTrackedWorkers) JobRuns[(int)worker * CacheLineRuns] = run;
            else UntrackedChunkDepth.SetRun(run);
        }

        /// <summary>the world whose rows the job on this thread runs beside, 0 outside a job</summary>
        internal static ulong JobWorld
        {
            get
            {
                uint worker = Engine.Api->jobs_current_worker();
                return worker < MaxTrackedWorkers ? JobRuns[(int)worker * CacheLineRuns].World : UntrackedChunkDepth.Run().World;
            }
        }
        private static object? OwnerOfJob() => RunOf(Engine.Api->jobs_current_worker()).Owner;

        /// <summary>what a parallel job started here runs for: this job's own world, else the running system's or behaviour's, else the game's</summary>
        internal static JobRun RunForJobs()
        {
            JobRun run = RunOf(Engine.Api->jobs_current_worker());
            if (run.World == 0) run = new JobRun { World = _runningWorld != 0 ? _runningWorld : WorldSims.KnownId, Owner = Running };
            run.Chunk = false;
            return run;
        }

        /// <summary>throws in a system of the simulation and in a job: what one machine shows is not the same on another, nor in a tick that runs again</summary>
        internal static void RefuseInSimulation(string call, string instead)
        {
            if (_stepping || JobWorld != 0) throw new InvalidOperationException(call + " in " + RunningName + ": it is what this machine shows, a system of the simulation reads " + instead);
        }

        [System.Diagnostics.CodeAnalysis.DoesNotReturn, MethodImpl(MethodImplOptions.NoInlining)]
        internal static void RefuseInJob(string call, Type? type)
        {
            JobRun run = RunOf(Engine.Api->jobs_current_worker());
            string who = NameOf(run.Owner);
            throw new InvalidOperationException("World." + call + (type != null ? "<" + type.Name + ">" : "") +
                (run.Chunk ? " in Execute of " + who : " in a parallel job" + (who.Length == 0 ? "" : " of " + who)) + ": job workers walk the world's rows at the same time. " +
                (run.Chunk ? "Record the change with ctx.Commands, it is made after the system." : "Collect what is to change by the job's index and change it after ParallelFor returned."));
        }

        internal static bool InChunkSystem
        {
            get
            {
                uint worker = Engine.Api != null ? Engine.Api->jobs_current_worker() : uint.MaxValue;
                return worker < MaxTrackedWorkers ? ChunkDepth[(int)worker * CacheLineInts] != 0 : UntrackedChunkDepth.Active();
            }
        }

        [UnmanagedCallersOnly]
        internal static void Each(JageWorld* w, JageChunk* c, JageTick* t, void* user)
        {
            var box = (SystemBox)GCHandle.FromIntPtr((nint)user).Target!;
            if (box.Failed || box.Disabled) return;
            var allocations = ThreadAllocations.Start();
            uint worker = Engine.Api->jobs_current_worker();
            if (worker < MaxTrackedWorkers) ChunkDepth[(int)worker * CacheLineInts]++;
            else UntrackedChunkDepth.Enter();
            JobRun outer = RunOf(worker);
            try
            {
                var ctx = new SystemContext(box.World.Handle == w && box.World.IsValid ? box.World : new World(w), t);
                SetRun(new JobRun { World = ctx.World.Id, Owner = box, Chunk = true }, worker);
                box.Chunk!.Execute(ref ctx, new Chunk(c));
            }
            catch (Exception e) { box.Fail(e); }
            finally
            {
                SetRun(outer, worker);
                if (worker < MaxTrackedWorkers) ChunkDepth[(int)worker * CacheLineInts]--;
                else UntrackedChunkDepth.Exit();
            }
            if (allocations.TryRead(out long bytes) && bytes != 0) Engine.Api->managed_alloc(box.Sim, box.Id, bytes);
        }
    }

    /// <summary>The systems and handles a loaded game owns; released before its context unloads.</summary>
    public sealed unsafe class Unit
    {
        internal readonly List<SystemBox> Systems = new();
        internal readonly HashSet<string> LostCalls = new();  // NoRenderer's lines, each said once
        internal bool Closing;
        internal Jage.Components.CsgUvLayout NewShapes;  // Csg.DefaultUvLayout
        public string Name { get; }
        internal Unit(string name) { Name = name; }
        // the unit whose code makes an object now (a handler, a callback, an await, a system, a UI event, a setup), else the only game entered
        internal static Unit? Creating => Dispatch.CurrentUnit ?? Hosting.GameRunner.Current ?? Jage.Hosting.Host.Sole;
        // an object made where no unit's code ran while several games were entered has no owner and goes with any unit
        internal bool Owns(Unit? owner) => owner == null || owner == this;

        // The systems this unit put into one simulation leave its schedule (a networked world that ends).
        internal void ReleaseSim(JageSim* sim)
        {
            Behaviours.ClearUnit(this, new World(Engine.Api->sim_world(sim)));
            // out of the list before its OnDestroy, which may end further worlds
            for (int i = Systems.Count - 1; i >= 0; i = Math.Min(i, Systems.Count) - 1)
            {
                var s = Systems[i];
                if (s.Sim != sim) continue;
                Systems.RemoveAt(i);
                Free(s);
            }
            if (!WorldSims.HasUnitOn(sim)) SystemBox.ReleaseRuntime(sim);
        }

        private static void Free(SystemBox s)
        {
            // the simulation owns releasing state through JAGE_CONTROL_SYSTEM_RELEASE when the removal applies
            Engine.Api->sim_remove_system(s.Sim, s.Id);
        }

        internal event Action? Releasing;
        internal void Release()
        {
            Releasing?.Invoke();
            Releasing = null;
            Closing = true;
            Sequences.Release(this);
            Behaviours.ClearUnit(this);
            while (Systems.Count > 0)
            {
                var s = Systems[0];
                Systems.RemoveAt(0);
                Free(s);
            }
            // the networked worlds the game made go with it; its bootstrap makes them again on a reload
            NetWorlds.ReleaseUnit(this);
            ServerSettings.Release(this);
            // the documents, scheduled items and action maps this unit made go with it, another game's stay
#if JAGE_ENGINE_SERVICES
            Jage.UI.Ui.Release(this);
#endif
            Jage.Input.InputActionMap.Release(this);
            // after the game's OnDestroy, which may still reach World.Default
            WorldSims.Release(this);
        }
    }

    public sealed unsafe class GameSetup
    {
        private readonly JageSim* _sim;
        private readonly Unit _unit;
        internal GameSetup(JageSim* sim, bool reload, Unit unit) { _sim = sim; IsReload = reload; _unit = unit; }

        /// <summary>false on the first load: create the start state then; on a reload the world already holds it</summary>
        public bool IsReload { get; }
        public World World => new(Engine.Api->sim_world(_sim));
        public Simulation Simulation => new(_sim);
        internal Unit Unit => _unit;

        internal void RunSetup(IGame game)
        {
            using var parts = Profiler.Begin(Profiler.Name("game-setup"));  // one part per system it adds, which system_declare names
            using (new Starts("Setup", game.GetType().FullName ?? game.GetType().Name)) game.Setup(this);
            var declared = new List<GameSystemAttribute>(game.GetType().Assembly.GetCustomAttributes<GameSystemAttribute>());
            if (declared.Count == 0) return;
            declared.Sort(static (a, b) =>
            {
                int order = string.CompareOrdinal(a.SystemType.FullName, b.SystemType.FullName);
                return order != 0 ? order : string.CompareOrdinal(a.SystemType.Assembly.FullName, b.SystemType.Assembly.FullName);
            });
            var installed = new HashSet<Type>();
            foreach (var box in _unit.Systems)
            {
                if (box.Sim != _sim) continue;
                if (box.Main != null) installed.Add(box.Main.GetType());
                if (box.Chunk != null) installed.Add(box.Chunk.GetType());
            }
            foreach (var item in declared)
            {
                Type type = item.SystemType;
                if (!installed.Add(type)) continue;
                if (type.IsAbstract || type.ContainsGenericParameters ||
                    (!type.IsValueType && type.GetConstructor(Type.EmptyTypes) == null) ||
                    (!typeof(IChunkSystem).IsAssignableFrom(type) && !typeof(ISystem).IsAssignableFrom(type)))
                {
                    Log.Error("script", $"{type.FullName}: [GameSystem] needs a concrete ISystem or IChunkSystem with a public parameterless constructor");
                    continue;
                }
                switch (Activator.CreateInstance(type))
                {
                    case IChunkSystem chunk: Add(chunk); break;
                    case ISystem main: Add(main); break;
                }
            }
        }

        public uint Add(ISystem system)
        {
            var b = new SystemBuilder();
            system.Declare(b);
            return Register(b, new SystemBox { Main = system });
        }

        public uint Add(IChunkSystem system)
        {
            var b = new SystemBuilder();
            system.Declare(b);
            return Register(b, new SystemBox { Chunk = system });
        }

        internal void AddRuntime(ISystem system)
        {
            var b = new SystemBuilder();
            system.Declare(b);
            if (SystemBox.HasSystem(_sim, b.SystemName)) return;
            Register(b, new SystemBox { Main = system }, runtime: true);
        }

        private uint Register(SystemBuilder b, SystemBox box, bool runtime = false)
        {
            if (box.Main != null && (b.HasWith || b.None.Count + b.Present.Count + b.Disabled.Count + b.SharedTypes.Count != 0))
            {
                Log.Error("script", $"{b.SystemName}: query filters require a chunk system");
                return uint.MaxValue;
            }
            if (b.UseSimulationLod)
            {
                if (box.Main != null)
                {
                    Log.Error("script", $"{b.SystemName}: WithSimulationLod requires a chunk system");
                    return uint.MaxValue;
                }
                if (b.SystemGroupValue == SystemGroup.Presentation || b.PhaseValue != 0 ||
                    (b.Rate != 0 && b.Rate != Simulation.State.base_hz))
                {
                    Log.Error("script", $"{b.SystemName}: WithSimulationLod requires a fixed-step system at the base rate with phase zero");
                    return uint.MaxValue;
                }
            }
            box.World = World;
            using (new Starts("OnCreate", b.SystemName)) box.Main?.OnCreate(World);
            box.Sim = _sim;
            box.Owner = runtime ? null : _unit;
            box.Name = b.SystemName;
            box.Handle = GCHandle.Alloc(box);
            nint handlePtr = GCHandle.ToIntPtr(box.Handle);
            SystemBox.Track(handlePtr, box);
            Span<byte> name = stackalloc byte[256];
            var readList = new List<ulong>(b.Reads);
            readList.AddRange(b.Present);
            readList.AddRange(b.Disabled);
            ulong[] all = b.All.ToArray(), none = b.None.ToArray(), writes = b.Writes.ToArray(), reads = readList.ToArray();
            ulong[] present = b.Present.ToArray(), disabled = b.Disabled.ToArray(), sharedTypes = b.SharedTypes.ToArray(), sharedValues = b.SharedValues.ToArray();
            ulong lodType = Components.SimulationLod.TypeHash;
            bool filtered = b.UseSimulationLod || present.Length + disabled.Length + sharedTypes.Length != 0;
            fixed (ulong* pa = all) fixed (ulong* pn = none) fixed (ulong* pw = writes) fixed (ulong* pr = reads)
            fixed (ulong* pp = present) fixed (ulong* pd = disabled) fixed (ulong* pst = sharedTypes) fixed (ulong* psv = sharedValues)
            {
                var f = new JageQueryFilter
                {
                    disabled = pd, present = pp, shared_types = pst, shared_values = psv,
                    shared_any = b.UseSimulationLod ? &lodType : null, shared_any_count = b.UseSimulationLod ? 1u : 0u,
                    disabled_count = (uint)disabled.Length, present_count = (uint)present.Length, shared_count = (uint)sharedTypes.Length,
                };
                var q = new JageQueryDesc { all = pa, none = pn, all_count = (uint)all.Length, none_count = (uint)none.Length };
                var d = new JageSystemDesc
                {
                    name = Text.Utf8Z(b.SystemName, name),
                    group = (uint)b.SystemGroupValue,
                    hz = b.Rate,
                    phase = b.PhaseValue,
                    order = b.OrderValue,
                    writes = pw,
                    write_count = (uint)writes.Length,
                    reads = pr,
                    read_count = (uint)reads.Length,
                    user = (void*)GCHandle.ToIntPtr(box.Handle),
                };
                if (box.Chunk != null)
                {
                    d.query = &q;
                    d.each = &Dispatch.Each;
                }
                else
                {
                    d.main = &Dispatch.Main;
                }
                box.Id = filtered && box.Chunk != null ? Engine.Api->sim_add_system_filtered(_sim, &d, &f) : Engine.Api->sim_add_system(_sim, &d);
                if (box.Id != uint.MaxValue)
                {
                    // the registry (system.list, docs) lists it until the system or the game goes
                    Span<byte> doc = stackalloc byte[512];
                    Engine.Api->system_declare(_sim, &d, b.SystemDoc == null ? null : Text.Utf8Z(b.SystemDoc, doc));
                }
            }
            if (box.Id == uint.MaxValue)
            {
                SystemBox.ReleaseByHandle(handlePtr);
                throw new InvalidOperationException($"the engine refused system {b.SystemName} (the console names the reason)");
            }
            box.Builder = b;
            if (!runtime) _unit.Systems.Add(box);
            SystemBox.Live.Add(box);
            return box.Id;
        }
    }

    public interface IGame
    {
        void Setup(GameSetup game);
    }

    /// <summary>Add this system after the game's explicit setup unless its type is already registered.</summary>
    [AttributeUsage(AttributeTargets.Assembly, AllowMultiple = true)]
    public sealed class GameSystemAttribute : Attribute
    {
        public GameSystemAttribute([DynamicallyAccessedMembers(DynamicallyAccessedMemberTypes.PublicParameterlessConstructor)] Type systemType) { SystemType = systemType; }
        [DynamicallyAccessedMembers(DynamicallyAccessedMemberTypes.PublicParameterlessConstructor)]
        public Type SystemType { get; }
    }

    /// <summary>The C# part of an engine module. The entry of a game that references its assembly makes one and registers it after the schema types and before the game's Setup, at every start and reload.</summary>
    public interface IEngineModule
    {
        /// <summary>Sets what the module gives the runtime (ServerSettings.Parsers, Sessions.TicketSource): it goes when the game leaves. Null, or why the game cannot start with this module.</summary>
        string? Register();
    }

    /// <summary>Names an assembly's engine module; every game that references the assembly registers it (manual chapter 22). An assembly may name several.</summary>
    [AttributeUsage(AttributeTargets.Assembly, AllowMultiple = true)]
    public sealed class EngineModuleAttribute : Attribute
    {
        public EngineModuleAttribute([DynamicallyAccessedMembers(DynamicallyAccessedMemberTypes.PublicParameterlessConstructor)] Type module) { Module = module; }
        [DynamicallyAccessedMembers(DynamicallyAccessedMemberTypes.PublicParameterlessConstructor)]
        public Type Module { get; }
    }

    /// <summary>The game type of an assembly; the source generator emits its entry from it.</summary>
    [AttributeUsage(AttributeTargets.Assembly)]
    public sealed class GameAttribute : Attribute
    {
        public GameAttribute([DynamicallyAccessedMembers(DynamicallyAccessedMemberTypes.PublicParameterlessConstructor)] Type game) { Game = game; }
        [DynamicallyAccessedMembers(DynamicallyAccessedMemberTypes.PublicParameterlessConstructor)]
        public Type Game { get; }
    }

    /// <summary>Names the type whose public static void BeforeWindow() method runs once on the main thread before any window or splash opens (manual 26, "Start gate").</summary>
    [AttributeUsage(AttributeTargets.Assembly)]
    public sealed class StartGateAttribute : Attribute
    {
        public StartGateAttribute(Type gateType) { GateType = gateType; }
        public Type GateType { get; }
    }

    public readonly partial struct World
    {
        /// <summary>main thread: the game's systems in this world in the order they were added, the runtime's own left out; a copy</summary>
        public IReadOnlyList<ISystem> Systems
        {
            get
            {
                var mine = new List<ISystem>();
                foreach (var b in SystemGroups.Boxes(this)) if (b.Main != null && b.Main.GetType().Assembly != typeof(World).Assembly) mine.Add(b.Main);
                return mine;
            }
        }
    }
}

namespace Jage.Hosting
{
    public static unsafe class Layout
    {
        private struct Pad<T> where T : unmanaged { public byte B; public T Value; }
        private static readonly Dictionary<ulong, ulong> Fingerprints = new();

        public static uint AlignOf<T>() where T : unmanaged
        {
            Pad<T> p = default;
            return (uint)((byte*)&p.Value - &p.B);
        }

        /// <summary>the fingerprint of a C# type as this assembly registered it, 0 before registration</summary>
        public static ulong Of(ulong typeHash)
        {
            lock (Fingerprints) return Fingerprints.TryGetValue(typeHash, out ulong v) ? v : 0;
        }

        public static void Record(JageTypeDesc* types, int count)
        {
            lock (Fingerprints)
                for (int i = 0; i < count; ++i) Fingerprints[Fnv(types[i].name)] = Fingerprint(&types[i]);
        }

        private static ulong Fnv(byte* s)
        {
            ulong h = 14695981039346656037UL;
            for (; *s != 0; ++s) { h ^= *s; h *= 1099511628211UL; }
            return h;
        }

        private static ulong Mix(ulong a, ulong b) => a ^ (b + 0x9e3779b97f4a7c15UL + (a << 6) + (a >> 2));

        /// <summary>schema::layout_fingerprint over a description, nested layouts from the registry</summary>
        public static ulong Fingerprint(JageTypeDesc* t)
        {
            ulong self = Fnv(t->name), h = self;
            h = Mix(h, t->size);
            h = Mix(h, t->align);
            for (uint i = 0; i < t->field_count; ++i)
            {
                JageFieldDesc* f = &t->fields[i];
                h = Mix(h, Fnv(f->name));
                h = Mix(h, f->kind);
                h = Mix(h, f->offset);
                h = Mix(h, f->size);
                h = Mix(h, Math.Max(f->count, 1u));
                h = Mix(h, f->type);
                h = Mix(h, f->element);
                h = Mix(h, f->element_size);
                bool nested = f->kind == (uint)Kind.Struct || f->element == (uint)Kind.Struct;
                if (nested && f->type != 0 && f->type != self)
                {
                    ulong n = Engine.Api->type_layout(f->type);
                    if (n != 0) h = Mix(h, n);
                }
            }
            for (uint i = 0; i < t->entry_count; ++i)
            {
                h = Mix(h, Fnv(t->entries[i].name));
                h = Mix(h, (ulong)t->entries[i].value);
            }
            return h;
        }
    }

    /// <summary>What a generated game entry calls, in CoreCLR and NativeAOT alike.</summary>
    public static unsafe class GameRunner
    {
        internal sealed class StartRefusedException : Exception { }
        internal static bool InStartGate;
        public static bool StartRefused { get; private set; }
        internal static Unit? Current;
        private static Unit? _static;

        /// <summary>Runs a [assembly: Jage.StartGate] BeforeWindow() method before any window opens, in CoreCLR and NativeAOT alike.</summary>
        public static int RunStartGate(JageApi* api, delegate*<void> beforeWindow)
        {
            if (Engine.Api != api && !Engine.Attach(api)) return 0;
            Jage.Hosting.NativeImports.Install();
            Gc.Attach();
            if (beforeWindow == null) return 1;
            bool prev = InStartGate;
            StartRefused = false;
            InStartGate = true;
            try
            {
                beforeWindow();
                return 1;
            }
            catch (StartRefusedException)
            {
                StartRefused = true;
                return 1;
            }
            catch (Exception e)
            {
                Log.Error("script", $"StartGate.BeforeWindow threw: {e}");
                return 0;
            }
            finally { InStartGate = prev; }
        }
        internal static Unit? StaticEntered => _static;
        internal static Unit Static => _static ??= new Unit("static");

        /// <summary>Enters a game unit and registers its schema types. A brand-new type is found by every lookup on any thread from its registration on, so the game's next statement spawns it; a changed type registered inside a frame, on a worker thread or off the simulation owner thread queues until the next safe point (spawning it in the same frame gets the old type, migrated at the safe point).</summary>
        public static int Enter(JageApi* api, JageSim* sim, uint flags, delegate*<bool> registerTypes, IGame game)
            => Enter(api, sim, flags, registerTypes, game, null);

        public static int Enter(JageApi* api, JageSim* sim, uint flags, delegate*<bool> registerTypes, IGame game, [CalledInline] Action<GameSetup>? registerScreens)
            => Enter(api, sim, flags, registerTypes, game, registerScreens, []);

        public static int Enter(JageApi* api, JageSim* sim, uint flags, delegate*<bool> registerTypes, IGame game, [CalledInline] Action<GameSetup>? registerScreens, IEngineModule[] modules)
        {
            if (Engine.Api != api && !Engine.Attach(api)) return 0;
            Jage.Hosting.NativeImports.Install();
            Gc.Attach();
            if (!Jage.Generated.Types.Register() || !registerTypes()) return 0;
            var unit = Current ?? (_static ??= new Unit("static"));
            try
            {
                WorldSims.Register(new World(api->sim_world(sim)), sim, unit, host: true);
                var setup = new GameSetup(sim, (flags & Abi.JAGE_ENTRY_RELOAD) != 0, unit);
                Scenes.Install(setup);
                Capture.Install(setup);
                Annotations.Install(setup);
#if JAGE_ENGINE_SERVICES
                // the scene documents' prompts bind in the UI's frame, which a game that makes no document of its own still needs
                if (Services.Available(Abi.JAGE_SERVICE_UI)) Jage.UI.Ui.Attach();
#endif
                foreach (IEngineModule module in modules)
                    if (module.Register() is { } why)
                    {
                        Log.Error("script", $"{game.GetType().Name} does not start, its module {module.GetType().FullName} says: {why}");
                        if (Current == null) Exit();
                        return 0;
                    }
                registerScreens?.Invoke(setup);
                setup.RunSetup(game);
            }
            catch (Exception e)
            {
                Log.Error("script", $"{game.GetType().Name}.Setup threw: {e}");
                // a statically linked game the engine refuses gets no exit call: it leaves here
                if (Current == null) Exit();
                return 0;
            }
            return 1;
        }

        public static void Exit() => Exit(true);

        internal static void Exit(bool release)
        {
            _static?.Release();
            _static = null;
            // the last game left: whatever UI and action maps remain go too
#if JAGE_ENGINE_SERVICES
            Jage.UI.Ui.ReleaseAll();
#endif
            Jage.Input.InputActionMap.ReleaseAll();
            Jage.Input.InputDevices.ResetAll();
            Jage.Input.InputGlyphSets.ResetAll();
            DropGameHandlers(null);
            Jage.Input.InputGlyphSets.RaiseAfterLeave();
            // the last unit is gone: runtime pump systems and host world bindings leave too
            SystemBox.ReleaseAllRuntime();
            WorldSims.ReleaseAll();
            if (!release) return;
            GC.Collect();
            GC.WaitForPendingFinalizers();
            ReleaseEngineMemory();
        }

        // every static event and game-set callback of the runtime (manual 22, "Runtime statics"): a handler kept here keeps its game's context;
        // owner null drops every game's handlers (the last game left), a context only its own (that unit left)
        internal static void DropGameHandlers(AssemblyLoadContext? owner)
        {
            foreach (Action<AssemblyLoadContext?> drop in HandlerDrops) Fault.Guard(owner, drop);
        }

        private static readonly Action<AssemblyLoadContext?>[] HandlerDrops =
        {
            Jage.Application.DropGameHandlers,
            Jage.Quality.DropGameHandlers,
            Jage.Ar.DropGameHandlers,
#if JAGE_ENGINE_SERVICES
            Jage.Audio.AudioSettings.DropGameHandlers,
            Jage.Audio.AudioDirector.DropGameHandlers,
            Jage.Audio.MusicPlayer.DropGameHandlers,
            Jage.Audio.VoiceOver.DropGameHandlers,
            Jage.Rendering.CameraEvents.DropGameHandlers,
#endif
            Jage.Capture.DropGameHandlers,
            Jage.Annotations.DropGameHandlers,
            Jage.Input.InputDevices.DropGameHandlers,
            Jage.Input.InputGlyphSets.DropGameHandlers,
            Jage.Scenes.DropGameHandlers,
            Jage.Sequences.DropGameHandlers,
            Jage.Log.DropGameHandlers,
            Jage.Speech.DropGameHandlers,
            Jage.Share.DropGameHandlers,
            Jage.Input.Keyboard.DropGameHandlers,
            Jage.LocalizationManager.DropGameHandlers,
            Jage.PackKeys.DropGameHandlers,
            Jage.Authority.DropGameHandlers,
            Jage.Store.DropGameHandlers,
            Jage.NetWorlds.DropGameHandlers,
            Jage.ServerSettings.DropGameHandlers,
            Jage.Sessions.DropGameHandlers,
            Jage.Behaviours.DropGameHandlers,
        };

        // the last game left and its finalizers ran: the frame arena's blocks and the safety slots go back to the engine
        internal static void ReleaseEngineMemory()
        {
            Jage.Collections.TempArena.ReleaseBlocks();
#if JAGE_ENGINE_SERVICES
            Jage.Rendering.Texture.ForgetRun();
#endif
            Jage.Collections.ArraySafety.ReleaseAll();
        }
    }
}
