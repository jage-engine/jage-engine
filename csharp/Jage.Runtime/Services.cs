// source: own, manual 22 "Engine services"
using System;
using System.Collections.Generic;
using System.Runtime;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Runtime.Loader;
using System.Text;
using System.Threading;
using Jage.Native;

namespace Jage
{
    internal static unsafe class Text
    {
        // UTF-8 with a terminating zero in `buffer`; text longer than the buffer is cut at a code point
        internal static byte* Utf8Z(string text, Span<byte> buffer)
        {
            int n = Encoding.UTF8.GetByteCount(text);
            if (n >= buffer.Length) n = Encoding.UTF8.GetBytes(text.AsSpan(0, Math.Min(text.Length, (buffer.Length - 1) / 3)), buffer);
            else n = Encoding.UTF8.GetBytes(text, buffer);
            buffer[n] = 0;
            return (byte*)Unsafe.AsPointer(ref MemoryMarshal.GetReference(buffer));
        }
    }

    /// <summary>Lines into the engine's diagnostics (the editor's Console), each with a subsystem name.</summary>
    public static unsafe class Log
    {
        /// <summary>An information line.</summary>
        public static void Info(string subsystem, string text) => Emit(1, subsystem, text);
        /// <summary>A warning line.</summary>
        public static void Warning(string subsystem, string text) => Emit(2, subsystem, text);
        /// <summary>An error line.</summary>
        public static void Error(string subsystem, string text) => Emit(3, subsystem, text);
        /// <summary>$"..." binds here: formatted on the stack, no string unless an Emitted handler takes one</summary>
        public static void Info(string subsystem, ref LogText text) => Emit(1, subsystem, ref text);
        public static void Warning(string subsystem, ref LogText text) => Emit(2, subsystem, ref text);
        public static void Error(string subsystem, ref LogText text) => Emit(3, subsystem, ref text);

        /// <summary>raised on the emitting thread before the engine sees the message, attached or not</summary>
        [CalledPerEvent] public static event Action<int, string, string>? Emitted;
        // raised and subscribed on any thread: the drop swaps the list the way += and -= do
        internal static void DropGameHandlers(AssemblyLoadContext? owner)
        {
            Action<int, string, string>? seen, kept;
            do
            {
                seen = Emitted;
                kept = GameHandlers.Drop(seen, owner);
            } while (!ReferenceEquals(Interlocked.CompareExchange(ref Emitted, kept, seen), seen));
        }

        internal static void Raise(int severity, string subsystem, string text) => GameHandlers.Invoke(Emitted, severity, subsystem, text);

        public static void Emit(int severity, string subsystem, string text)
        {
            GameHandlers.Invoke(Emitted, severity, subsystem, text);
            if (!Engine.Attached) return;
            Span<byte> s = stackalloc byte[64];
            byte[] t = Encoding.UTF8.GetBytes(text);
            fixed (byte* p = t) Engine.Api->diag_emit(severity, Text.Utf8Z(subsystem, s), p, (uint)t.Length);
        }

        public static void Emit(int severity, string subsystem, ref LogText text)
        {
            if (Emitted is { } handlers) GameHandlers.Invoke(handlers, severity, subsystem, text.ToString());
            if (!Engine.Attached) return;
            Span<byte> s = stackalloc byte[64];
            Span<byte> t = stackalloc byte[LogText.Capacity * 3];
            int n = text.Utf8(t);
            fixed (byte* p = t) Engine.Api->diag_emit(severity, Text.Utf8Z(subsystem, s), p, (uint)n);
        }
    }

    // Game code that threw into the engine: one event, a line to the run's faults and its full text with the stack, which the engine
    // emits as the fault's Error (manual 22, "Faults")
    internal static unsafe class Fault
    {
        internal static void Report(string subsystem, string what, Exception e) => Report(subsystem, what, e, null, uint.MaxValue);

        /// <summary>One step of the runtime's own release of a game: what it throws is a fault, and the steps after it still run.</summary>
        internal static void Guard<T>(T of, Action<T> step)
        {
            try { step(of); }
            catch (Exception e) { Report("managed", "the release of a game threw", e); }
        }

        internal static void Report(string subsystem, string what, Exception e, JageSim* sim, uint system = uint.MaxValue)
        {
            string detail = $"{what}: {e}";
            if (!Engine.Attached) { Log.Error(subsystem, detail); return; }
            string message = e.Message;
            int end = message.IndexOfAny(new[] { '\r', '\n' });
            byte[] line = Encoding.UTF8.GetBytes($"{what}: {e.GetType().Name}: {(end < 0 ? message : message[..end])}");
            byte[] text = Encoding.UTF8.GetBytes(detail);
            Span<byte> s = stackalloc byte[64];
            Log.Raise(3, subsystem, detail);
            fixed (byte* l = line) fixed (byte* d = text) Engine.Api->script_fault_emit(sim, system, Text.Utf8Z(subsystem, s), l, (uint)line.Length, d, (uint)text.Length);
        }
    }

    /// <summary>Random bytes for secrets and salts (.NET's RandomNumberGenerator): the system's secure generator, a fixed stream in a fixed-rate run (jage play --fixed-hz), which replays the same</summary>
    public static unsafe class Entropy
    {
        public static void Fill(Span<byte> data)
        {
            if (!Engine.Attached) { System.Security.Cryptography.RandomNumberGenerator.Fill(data); return; }
            fixed (byte* p = data) Engine.Api->entropy_fill(p, (uint)data.Length);
        }
        public static Source Create() => new();

        public sealed class Source : IDisposable
        {
            public void GetBytes(byte[] data) => Fill(data);
            public void GetBytes(Span<byte> data) => Fill(data);
            public void Dispose() { }
        }
    }

    public static unsafe class Profiler
    {
        /// <summary>a stable id: resolve names once (a static readonly field), not per frame</summary>
        public static uint Name(string name)
        {
            byte[] t = Encoding.UTF8.GetBytes(name);
            fixed (byte* p = t) return Engine.Api->profile_name(p, (uint)t.Length);
        }

        public static Zone Begin(uint name)
        {
            Engine.Api->profile_begin(name);
            return default;
        }

        public static void Counter(uint name, long value) => Engine.Api->profile_counter(name, value);
        public static long TimeNs => Engine.Api->time_ns();
        public static bool IsRecording => Application.Get(Abi.JAGE_APP_PROFILER_RECORD) != 0;
        /// <summary>True while a bench or play run records long frames. Named game systems appear under game code.</summary>
        public static bool IsRecordingLongFrames => Engine.Attached && Application.Get(Abi.JAGE_APP_LONG_FRAMES) != 0;
        public static long LostRecords => Application.Get(Abi.JAGE_APP_PROFILER_LOST);
        public static bool StartRecording() => Engine.Attached && Engine.Api->app_set(Abi.JAGE_APP_PROFILER_RECORD, 1) != 0;
        public static bool StopRecording() => Engine.Attached && Engine.Api->app_set(Abi.JAGE_APP_PROFILER_RECORD, 0) != 0;
        /// <summary>Attaches a profiler consumer (enabling GPU frame timestamps and profiler rings) until the returned handle is disposed.</summary>
        public static IDisposable Attach() => new Attachment();

        private sealed class Attachment : IDisposable
        {
            private int _active;
            internal Attachment()
            {
                if (!Engine.Attached) return;
                _active = 1;
                Application.Set(Abi.JAGE_APP_PROFILER_ATTACH, 1);
            }
            public void Dispose()
            {
                Release();
                GC.SuppressFinalize(this);
            }
            ~Attachment() => Release();
            private void Release()
            {
                if (System.Threading.Interlocked.Exchange(ref _active, 0) == 1 && Engine.Attached)
                    Application.Set(Abi.JAGE_APP_PROFILER_ATTACH, 0);
            }
        }

        public readonly struct Zone : IDisposable
        {
            public void Dispose() => Engine.Api->profile_end();
        }
    }

    public static unsafe class EngineMemory
    {
        public static void* Alloc(long bytes, int align) => Engine.Api->memory_alloc((ulong)bytes, (uint)align);
        public static void Free(void* p) => Engine.Api->memory_free(p);
        public static string Intern(string text, out ulong id)
        {
            byte[] t = Encoding.UTF8.GetBytes(text);
            fixed (byte* p = t) id = Engine.Api->intern(p, (uint)t.Length);
            return text;
        }
        public static StringId Intern(string text) { Intern(text, out ulong id); return new StringId { hash = id }; }
        /// <summary>a localisation term key as a schema field value: the engine keeps its text, so the field serialises as the key</summary>
        public static LocalizedString Term(string key) { Intern(key, out ulong id); return new LocalizedString { term = id }; }
        public static LocalizedAsset AssetTerm(string key) { Intern(key, out ulong id); return new LocalizedAsset { term = id }; }
        public static string? Text(LocalizedString key) => Text(new StringId { hash = key.term });
        public static string? Text(LocalizedAsset key) => Text(new StringId { hash = key.term });
        public static string? Text(StringId id)
        {
            byte* p = null;
            uint n = Engine.Api->intern_text(id.hash, &p);
            return p == null ? null : Encoding.UTF8.GetString(p, (int)n);
        }
    }

    public interface IJobParallelFor
    {
        void Execute(int index);
    }

    public static unsafe partial class Jobs
    {
        private struct Context
        {
            public void* Job;
            public delegate*<void*, ulong, ulong, void> Run;
            public nint Arena;  // the scheduling job's Temp arena (a GCHandle), 0 on a frame's thread
            public ulong World;  // the world the job runs beside, and the system that started it (its GCHandle), 0: none
            public nint System;
        }

        private static class Runner<T> where T : struct, IJobParallelFor
        {
            public static void Run(void* job, ulong begin, ulong end)
            {
                ref T j = ref Unsafe.AsRef<T>(job);
                for (ulong i = begin; i < end; ++i) j.Execute((int)i);
            }
        }

        // what a batch threw, by its run's context: an exception must not leave a worker thread (it would end the process)
        private static readonly Dictionary<nint, Exception> Failures = new();

        [UnmanagedCallersOnly]
        private static void Range(void* user, ulong begin, ulong end)
        {
            var fault = InvokeWorker(&RunRange, user, begin, end);
            if (fault != null) lock (Failures) Failures.TryAdd((nint)user, fault);
        }

        private static void RunRange(void* user, ulong begin, ulong end)
        {
            var c = (Context*)user;
            var outer = Dispatch.EnterJob(new Dispatch.JobRun { World = c->World, Owner = c->System != 0 ? GCHandle.FromIntPtr(c->System).Target : null });
            try
            {
                if (c->Arena == 0) c->Run(c->Job, begin, end);
                else using (Jage.Collections.TempArena.Enter((Jage.Collections.TempArena.JobArena)GCHandle.FromIntPtr(c->Arena).Target!)) c->Run(c->Job, begin, end);
            }
            finally { Dispatch.LeaveJob(outer); }
        }

        internal static Exception? InvokeWorker(delegate*<void*, ulong, ulong, void> run, void* user, ulong first, ulong second)
        {
            try
            {
                run(user, first, second);
                return null;
            }
            catch (Exception e) { return e; }
        }

        public static int WorkerCount => (int)Engine.Api->jobs_worker_count();

        /// <summary>runs job.Execute over [0, count) on the job pool and waits; the job struct is shared by every batch</summary>
        public static void ParallelFor<T>(ref T job, int count, int batch = 0) where T : struct, IJobParallelFor
        {
            // `job` may live in a movable object; the workers get a stack copy, which never moves
            T local = job;
            var arena = Jage.Collections.TempArena.CurrentJob;
            var held = arena != null ? GCHandle.Alloc(arena) : default;
            var from = Dispatch.RunForJobs();
            var c = new Context
            {
                Job = Unsafe.AsPointer(ref local), Run = &Runner<T>.Run, Arena = arena != null ? GCHandle.ToIntPtr(held) : 0,
                World = from.World, System = from.Owner is SystemBox box && box.Handle.IsAllocated ? GCHandle.ToIntPtr(box.Handle) : 0,
            };
            Engine.Api->jobs_parallel_for(null, (ulong)count, (ulong)batch, &Range, &c);
            if (held.IsAllocated) held.Free();
            job = local;
            // the batch that threw stops, the exception is reported as a fault on the waiting thread
            Exception? failed;
            lock (Failures) Failures.Remove((nint)(&c), out failed);
            if (failed != null) Fault.Report("jobs", "a parallel job failed", failed);
        }
    }

    /// <summary>The GC side of the runtime: per-frame reports, play-mode latency, no-GC regions (manual chapter 22).</summary>
    public static unsafe class Gc
    {
        private static bool _attached;
        private static int _gen0, _gen1, _gen2;
        private static long _pauseTicks, _allocated;
        private static GCLatencyMode _before = GCLatencyMode.Interactive;

        internal static void Attach()
        {
            if (_attached) return;
            _attached = true;
            Engine.Api->managed_attach(&Control);
            Snapshot();
        }

        public static string Profile => AppContext.GetData("Jage.Gc.Profile") as string ?? "none";
        public static bool SustainedLowLatency => AppContext.GetData("Jage.Gc.SustainedLowLatency") as string == "true";
        public static long NoGcRegionBytes => long.TryParse(AppContext.GetData("Jage.Gc.NoGcRegionBytes") as string, out long v) ? v : 0;

        private static void Snapshot()
        {
            _gen0 = GC.CollectionCount(0);
            _gen1 = GC.CollectionCount(1);
            _gen2 = GC.CollectionCount(2);
            _pauseTicks = GC.GetTotalPauseDuration().Ticks;
            _allocated = GC.GetTotalAllocatedBytes(false);
        }

        public static void BeginPlay()
        {
            _before = GCSettings.LatencyMode;
            if (SustainedLowLatency) GCSettings.LatencyMode = GCLatencyMode.SustainedLowLatency;
        }

        public static void EndPlay()
        {
            Behaviours.StopAwaits();
            if (GCSettings.LatencyMode != GCLatencyMode.NoGCRegion) GCSettings.LatencyMode = _before;
        }

        /// <summary>loads run inside it so their garbage waits for a collection outside the play frames</summary>
        // Mono's browser runtime (manual 22, "C# in the browser") has no no-GC region and no per-kind memory info
        public static bool BeginNoGcRegion(long bytes) => bytes > 0 && !OperatingSystem.IsBrowser() && GCSettings.LatencyMode != GCLatencyMode.NoGCRegion && GC.TryStartNoGCRegion(bytes);

        public static void EndNoGcRegion()
        {
            if (GCSettings.LatencyMode == GCLatencyMode.NoGCRegion) GC.EndNoGCRegion();
        }

        public static long Collect()
        {
            if (!OperatingSystem.IsBrowser()) JobThread.AwaitStarted();
            GC.Collect(2, GCCollectionMode.Forced, true, true);
            GC.WaitForPendingFinalizers();
            GC.Collect(2, GCCollectionMode.Forced, true, true);
            // what survived this collection; GetTotalMemory also counts the 8 KiB allocation context any thread claims right after it
            var info = OperatingSystem.IsBrowser() ? GC.GetGCMemoryInfo() : GC.GetGCMemoryInfo(GCKind.FullBlocking);
            long heap = 0;
            foreach (var g in info.GenerationInfo) heap += g.SizeAfterBytes;
            if (heap == 0) heap = info.HeapSizeBytes;
            Snapshot();
            return heap;
        }

        private static void FrameEnd(long dtBits)
        {
            Services.EndFrame(BitConverter.Int32BitsToSingle(unchecked((int)dtBits)));
            int g0 = GC.CollectionCount(0), g1 = GC.CollectionCount(1), g2 = GC.CollectionCount(2);
            long pause = GC.GetTotalPauseDuration().Ticks, allocated = GC.GetTotalAllocatedBytes(false);
            var s = new JageGcStats
            {
                pause_ns = (pause - _pauseTicks) * 100,
                allocated_bytes = allocated - _allocated,
                heap_bytes = GC.GetTotalMemory(false),
                gen0 = (uint)(g0 - _gen0),
                gen1 = (uint)(g1 - _gen1),
                gen2 = (uint)(g2 - _gen2),
            };
            if (g0 != _gen0 && !OperatingSystem.IsBrowser())
            {
                // a collection happened: its own pauses (GCMemoryInfo allocates, so only now)
                for (int k = 0; k < 3; ++k)
                {
                    var info = GC.GetGCMemoryInfo((GCKind)(k + 1));
                    if (info.Index == 0) continue;
                    foreach (var p in info.PauseDurations) s.max_pause_ns = Math.Max(s.max_pause_ns, p.Ticks * 100);
                    s.promoted_bytes += info.PromotedBytes;
                }
                if (s.max_pause_ns == 0) s.max_pause_ns = s.pause_ns;
            }
            Snapshot();
            Jage.Collections.TempArena.Reset();
            Engine.Api->managed_report(&s);
        }

        [UnmanagedCallersOnly]
        private static long Control(uint op, long arg)
        {
            try
            {
                switch (op)
                {
                    case Abi.JAGE_CONTROL_FRAME_END: FrameEnd(arg); return Services.NeedsFrameStart ? 1 : 0;
                    case Abi.JAGE_CONTROL_FRAME_START: Services.StartFrame(); return 0;
                    case Abi.JAGE_CONTROL_PLAY_BEGIN: BeginPlay(); return 0;
                    case Abi.JAGE_CONTROL_PLAY_END: EndPlay(); return 0;
                    case Abi.JAGE_CONTROL_WORLD_END:
                        {
                            var ended = new World((JageWorld*)(nint)arg);
                            Jage.Tweens.Tweens.ForgetWorld(ended);
                            Behaviours.ForgetWorld(ended);
                            return 0;
                        }
                    case Abi.JAGE_CONTROL_QUIT_FRAME: Application.QuitFrame(); return 0;
                    case Abi.JAGE_CONTROL_SUSPEND_FRAME: Application.SuspendFrame(); return Services.NeedsFrameStart ? 1 : 0;
                    case Abi.JAGE_CONTROL_SYSTEM_RELEASE: SystemBox.ReleaseByHandle((nint)arg); return 0;
#if JAGE_ENGINE_SERVICES
                    case Abi.JAGE_CONTROL_RENDER_ADOPT: Jage.Rendering.RenderRun.Bind(); return 0;
                    case Abi.JAGE_CONTROL_RENDER_RESET: Jage.Rendering.RenderRun.Reset(); Jage.Input.InputGlyphSets.ResetAll(); return 0;
#endif
                    case Abi.JAGE_CONTROL_NO_GC_BEGIN: return BeginNoGcRegion(arg > 0 ? arg : NoGcRegionBytes) ? 1 : 0;
                    case Abi.JAGE_CONTROL_NO_GC_END: EndNoGcRegion(); return 0;
                    case Abi.JAGE_CONTROL_COLLECT: return Collect();
                    case Abi.JAGE_CONTROL_HEAP_BYTES: return GC.GetTotalMemory(false);
                    case Abi.JAGE_CONTROL_HEAP_COMMITTED: return Math.Max(GC.GetTotalMemory(false), GC.GetGCMemoryInfo().TotalCommittedBytes);
                    case Abi.JAGE_CONTROL_DEBUGGER: return System.Diagnostics.Debugger.IsAttached ? 1 : 0;
                    case Abi.JAGE_CONTROL_GC_SERVER: return GCSettings.IsServerGC ? 1 : 0;
                    case Abi.JAGE_CONTROL_GC_LIMIT: return GC.GetGCMemoryInfo().TotalAvailableMemoryBytes;
                    default: return -1;
                }
            }
            catch (Exception e)
            {
                Log.Error("managed", $"GC control {op} threw: {e}");
                return -1;
            }
        }
    }

    public unsafe readonly struct Simulation
    {
        private readonly JageSim* _s;
        public Simulation(JageSim* s) { _s = s; }
        public JageSim* Handle => _s;
        /// <summary>the simulation that steps World.Default: the running test's, else the host's (manual 22, "The default world")</summary>
        public static Simulation Default { get => WorldSims.DefaultSim; set => WorldSims.OverrideSim(value); }
        public static Simulation Create(World world, uint baseHz = 30, long epochNs = 0) => new(Engine.Api->sim_create(world.Checked, baseHz, epochNs));
        public void Destroy() { if (_s == null) return; Behaviours.Clear(World); WorldSims.Destroyed(this); Engine.Api->sim_destroy(_s); }
        public World World => new(Engine.Api->sim_world(Checked));
        /// <summary>The last step that ran; in a joined client's world the server's number of it</summary>
        public ulong Step => Engine.Api->sim_step(Checked);
        public long NowNs => Engine.Api->sim_now(Checked);
        public JageFrameResult Frame(long realNs) { JageFrameResult r; Engine.Api->sim_frame(Checked, realNs, &r); return r; }
        public ulong Run(ulong steps) => Engine.Api->sim_run(Checked, steps);
        public ulong RunUntil(ulong step) => Engine.Api->sim_run_until(Checked, step);
        public ulong RunUntilUtc(long utcNs) => Engine.Api->sim_run_until_utc(Checked, utcNs);
        public JagePacedResult RunPaced(ulong steps) { JagePacedResult r; Engine.Api->sim_run_paced(Checked, steps, &r); return r; }
        public ulong StepOnce() => Engine.Api->sim_step_once(Checked);
        public void Pause(bool paused) => Engine.Api->sim_pause(Checked, paused ? 1 : 0);
        public void SetPace(bool realTime) => Engine.Api->sim_set_pace(Checked, realTime ? 0u : 1u);
        public bool SetScale(uint num, uint den = 1) => Engine.Api->sim_set_scale(Checked, num, den) != 0;
        public void StopAt(ulong step) => Engine.Api->sim_stop_at(Checked, step);
        public void StopAtUtc(long utcNs) => Engine.Api->sim_stop_at_utc(Checked, utcNs);
        public Jage.Components.SimTimeState State { get { Jage.Components.SimTimeState s; Engine.Api->sim_state(Checked, &s); return s; } }
        public bool Restore(in Jage.Components.SimTimeState state) { fixed (Jage.Components.SimTimeState* p = &state) return Engine.Api->sim_restore(Checked, p) != 0; }
        public bool RemoveSystem(uint id) => Engine.Api->sim_remove_system(Checked, id) != 0;
        /// <summary>The time statics as values of this simulation (chapter 17)</summary>
        public uint CaptureFramerate { get => Engine.Api->sim_capture_framerate(Checked); set => Engine.Api->sim_set_capture_framerate(Checked, value); }
        public ulong FrameCount => Engine.Api->sim_frames(Checked);
        /// <summary>The seconds this world has run: they go on without a jump when a client takes its server's step</summary>
        public double ElapsedSeconds => Engine.Api->sim_elapsed(Checked);
        public double TimeScale { get => Engine.Api->sim_time_scale(Checked); set => Engine.Api->sim_set_time_scale(Checked, value); }
        /// <summary>the last frame's real seconds, and scaled by the time scale (Time.unscaledDeltaTime, Time.deltaTime outside a system)</summary>
        public double UnscaledFrameSeconds => Engine.Api->sim_frame_seconds(Checked);
        public double FrameSeconds => Engine.Api->sim_frame_seconds(Checked) * Engine.Api->sim_time_scale(Checked);
        /// <summary>a frame whose steps an explicit driver ran: counts it and runs the Presentation systems</summary>
        public void Present(long realNs) => Engine.Api->sim_present(Checked, realNs);
        public bool IsValid => _s != null;
        // every member but Destroy, Handle and IsValid needs a time domain: a default value throws instead of passing null to the engine
        private JageSim* Checked => _s != null ? _s : throw new InvalidOperationException(ToolRun.NoWorld("a default Simulation has no time domain"));
    }
}
