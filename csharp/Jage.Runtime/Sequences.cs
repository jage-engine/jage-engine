// source: own, manual 22 "Sequence callbacks"
using System;
using System.Buffers;
using System.Collections.Generic;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Runtime.Loader;
using System.Text;
using System.Text.Json;
using System.Threading.Tasks;
using Jage.Components;
using Jage.Input;

namespace Jage
{
    public enum SequenceState { Invalid, Playing, Paused, Held, Finished }
    public enum SequenceResult { Finished, Skipped, Stopped }
    public enum SequencePhase { Fire, Enter, Update, Exit }
    public readonly record struct SequenceBindingName(string Name);

    /// <summary>One call of a sequence action: its phase and local time, the world, play and director it runs for.</summary>
    public readonly struct SequenceActionContext
    {
        private readonly ulong _world;
        private readonly uint _scope;
        public SequencePhase Phase { get; }
        public long LocalNanoseconds { get; }
        public bool Skipped { get; }
        public World World { get; }
        /// <summary>The play the action runs in; invalid on the simulation clock, where the director names the run.</summary>
        public SequenceHandle Handle { get; }
        public Entity Director { get; }

        internal SequenceActionContext(SequencePhase phase, long local, bool skipped, World world, ulong worldId,
            SequenceHandle handle, Entity director, uint scope)
        {
            Phase = phase;
            LocalNanoseconds = local;
            Skipped = skipped;
            World = world;
            Handle = handle;
            Director = director;
            _world = worldId;
            _scope = scope;
        }

        /// <summary>The entity a binding name of this clip's sequence resolves to, Entity.Null when unbound or dead.</summary>
        public Entity Resolve(string name) =>
            Sequences.Resolve(_world, Handle.Run?.Serial ?? 0, Director.Id, _scope, name);
        public Entity Resolve(SequenceBindingName name) => Resolve(name.Name);
    }

    /// <summary>A static game method registered with the sequence action palette by the schema generator.</summary>
    [AttributeUsage(AttributeTargets.Method)]
    public sealed class SequenceActionAttribute(string name) : Attribute
    {
        public string Name { get; } = name;
        public bool Always { get; init; }
        public bool Simulation { get; init; }
        /// <summary>A span action runs Enter, Update and Exit over its clip; otherwise it fires once at the clip's start.</summary>
        public bool Span { get; init; }
    }

    /// <summary>Local playback in the presented world or an explicitly chosen world.</summary>
    public sealed class SequencePlaySettings
    {
        public World World { get; init; }
        public IReadOnlyDictionary<string, Entity>? Bindings { get; init; }
        public SequenceClock Clock { get; init; }
        public SequenceWrap Wrap { get; init; }
        public double Rate { get; init; } = 1;
        public double StartTime { get; init; }
        public Saves? Saves { get; init; }
        public bool HoldInput { get; init; }
        public IReadOnlyList<string>? HideDocuments { get; init; }
    }

    internal sealed class SequenceRun
    {
        internal readonly Unit? Owner = Unit.Creating;
        internal readonly TaskCompletionSource<SequenceResult> End = new();
        internal IDisposable? Guard;
        internal Saves? PendingSaves;
        internal ulong World, Serial;
        internal int Hz;
        internal long Fraction;
        internal SequenceSkip? Skip;
    }

    /// <summary>Await a play for its terminal result. Stop also releases held presentation state.</summary>
    public readonly unsafe struct SequenceHandle
    {
        internal readonly SequenceRun? Run;
        internal SequenceHandle(SequenceRun run) => Run = run;
        private bool Control(uint operation, double rate = 0, long time = 0) => Run is { Serial: > 0 } r &&
            Engine.Api->sequence_control(r.World, r.Serial, operation, rate, time) != 0;
        private SequenceState Read(long* time = null, long* duration = null, double* rate = null) =>
            Run is { Serial: > 0 } r ? (SequenceState)Engine.Api->sequence_status(r.World, r.Serial, time, duration, rate) : SequenceState.Invalid;
        public SequenceState State => Read();
        /// <summary>The entity a binding name of this play's sequence resolves to, Entity.Null when unbound or dead.</summary>
        public Entity Resolve(string name) =>
            Run is { Serial: > 0 } r ? Sequences.Resolve(r.World, r.Serial, 0, 0, name) : Entity.Null;
        public bool IsReady => Run is { Serial: > 0 } r && Engine.Api->sequence_ready(r.World, r.Serial) != 0;
        public bool Release(string name)
        {
            if (Run is not { Serial: > 0 } r || string.IsNullOrEmpty(name)) return false;
            byte[] data = Encoding.UTF8.GetBytes(name);
            fixed (byte* bytes = data)
                return Engine.Api->sequence_release(r.World, r.Serial, bytes, (uint)data.Length) != 0;
        }
        public double Time { get { long ns = 0; Read(&ns); return ns / 1e9; } }
        public double Duration { get { long ns = 0; Read(null, &ns); return ns / 1e9; } }
        public double Rate
        {
            get { double speed = 0; Read(null, null, &speed); return speed; }
            set => Control(5, value);
        }
        public bool Pause() => Control(0);
        public bool Resume()
        {
            if (Run?.PendingSaves is not { } saves) return Control(1);
            Run.Guard = saves.Guard("sequence");
            Run.PendingSaves = null;
            if (Control(1)) return true;
            Run.Guard?.Dispose();
            Run.Guard = null;
            return false;
        }
        public bool Seek(double seconds) => Sequences.Time(seconds, out long ns) && Control(2, time: ns);
        public bool Skip() => Control(3);
        public bool Stop() => Control(4);
        public TaskAwaiter<SequenceResult> GetAwaiter() =>
            (Run?.End.Task ?? Task.FromResult(SequenceResult.Stopped)).GetAwaiter();

        /// <summary>Advance this play alone by exact frame intervals, carrying the fractional nanosecond between calls.</summary>
        public bool AdvanceFrames(int frames, int hz)
        {
            if (Run == null || frames < 0 || hz <= 0 || hz > 1_000_000_000) return false;
            if (Run.Hz != hz) { Run.Hz = hz; Run.Fraction = 0; }
            for (int i = 0; i < frames; ++i)
            {
                long n = Run.Fraction + 1_000_000_000;
                if (!Control(6, time: n / hz)) return false;
                Run.Fraction = n % hz;
            }
            return true;
        }
    }

    public sealed class SequenceSkip : IDisposable
    {
        private readonly SequenceHandle _handle;
        private readonly InputAction _action;
        private readonly float _seconds;
        private float _held;
        private bool _disposed;
        public float Progress { get; private set; }

        internal SequenceSkip(SequenceHandle handle, InputAction action, float seconds)
        {
            _handle = handle;
            _action = action;
            _seconds = seconds;
            if (handle.Run == null || handle.Run.End.Task.IsCompleted || !float.IsFinite(seconds) || seconds < 0) return;
            handle.Run.Skip?.Dispose();
            handle.Run.Skip = this;
            Services.FrameEnded += Frame;
        }

        private void Frame(float dt)
        {
            if (_disposed) return;
            if (!_action.IsPressed) { _held = Progress = 0; return; }
            _held += Math.Max(0, dt);
            Progress = _seconds == 0 ? 1 : Math.Min(1, _held / _seconds);
            if (Progress >= 1) _handle.Skip();
        }

        public void Dispose()
        {
            if (_disposed) return;
            _disposed = true;
            Services.FrameEnded -= Frame;
            if (_handle.Run?.Skip == this) _handle.Run.Skip = null;
        }
    }

    public static class Directors
    {
        public static SequenceHandle Play(World world, Entity director) =>
            Sequences.Start(default, director, new SequencePlaySettings { World = world });
    }

    public static class Subtitles
    {
        public static bool Enabled
        {
            get => field;
            set { field = value; Sequences.UpdateSubtitles(); }
        } = true;
        public static float Scale
        {
            get => field;
            set { if (float.IsFinite(value) && value > 0) { field = value; Sequences.UpdateSubtitles(); } }
        } = 1;
    }

    public static unsafe class Sequences
    {
        private static ulong _cookie;
        private static readonly Dictionary<ulong, SequenceRun> Runs = new();
        private static readonly Dictionary<ulong, Func<string, JsonElement, Action<SequenceActionContext>?>> Sources = new();
        private static readonly Dictionary<(ulong Cookie, ulong World, ulong Serial, ulong Director, uint Clip), BoundAction> Bound = new();

        private sealed class BoundAction
        {
            internal byte[] Name = [], Args = [];
            internal Action<SequenceActionContext>? Call;
            internal SequenceRun? Run;
            internal Unit? Owner;  // the game whose assembly declares the action
        }
        public static bool InputHeld => Engine.Attached && Engine.Api->sequence_input_held() != 0;
        private static Action<string, string>? _subtitleChanged;
        [CalledPerEvent] public static event Action<string, string>? SubtitleChanged
        {
            add { _subtitleChanged += value; UpdateSubtitles(); }
            remove { _subtitleChanged -= value; UpdateSubtitles(); }
        }

        internal static void UpdateSubtitles()
        {
            if (Engine.Attached) Engine.Api->sequence_subtitles(Subtitles.Enabled ? 1 : 0, Subtitles.Scale,
                _subtitleChanged == null ? null : &Caption);
        }

        [UnmanagedCallersOnly]
        private static void Caption(ulong cookie, ulong world, ulong serial, uint kind, byte* text, uint n, byte* speaker, uint m)
        {
            try { GameHandlers.Invoke(_subtitleChanged, n == 0 ? "" : Encoding.UTF8.GetString(text, (int)n),
                m == 0 ? "" : Encoding.UTF8.GetString(speaker, (int)m)); }
            catch (Exception e) { Fault.Report("sequencer", "subtitle callback failed", e); }
        }

        [CalledPerEvent] public static event Action<string, string, SequenceHandle>? Signal;
        [CalledPerEvent] public static event Action<SequenceHandle, SequenceResult>? Finished;

        /// <summary>The index-th signal of a simulation director: every simulation step of this frame, in step order; false past the end (chapter 54).</summary>
        public static bool SimulationSignal(World world, int index, out SequenceSignal signal)
        {
            SequenceSignal v = default;
            bool found = index >= 0 && Engine.Api->sequence_signal(world.Checked, (uint)index, &v, (uint)sizeof(SequenceSignal)) != 0;
            signal = v;
            return found;
        }

        /// <summary>The index-th simulation action of a simulation director: every simulation step of this frame, in step order; false past the end (chapter 54).</summary>
        public static bool SimulationAction(World world, int index, out SequenceAction action)
        {
            SequenceAction v = default;
            bool found = index >= 0 && Engine.Api->sequence_simulation_action(world.Checked, (uint)index, &v, (uint)sizeof(SequenceAction)) != 0;
            action = v;
            return found;
        }

        public static SequenceHandle Prepare(AssetRef asset, SequencePlaySettings? settings = null) =>
            Start(asset, default, settings ?? new SequencePlaySettings(), true);

        public static SequenceHandle Play(AssetRef asset, SequencePlaySettings? settings = null) =>
            Start(asset, default, settings ?? new SequencePlaySettings());

        public static SequenceSkip BindSkip(SequenceHandle handle, InputAction action, float holdSeconds) =>
            new(handle, action, holdSeconds);

        public static SequenceSkip BindSkip(InputAction action, float holdSeconds)
        {
            ulong last = 0;
            SequenceHandle handle = default;
            foreach (var (key, run) in Runs)
                if (key > last && !run.End.Task.IsCompleted && run.Owner == Unit.Creating)
                { last = key; handle = new(run); }
            return BindSkip(handle, action, holdSeconds);
        }

        internal static bool Time(double seconds, out long ns)
        {
            double value = Math.Round(seconds * 1e9, MidpointRounding.AwayFromZero);
            if (!(value >= 0 && value < (double)long.MaxValue)) { ns = 0; return false; }
            ns = (long)value;
            return true;
        }

        internal static SequenceHandle Start(AssetRef asset, Entity director, SequencePlaySettings settings, bool prepare = false)
        {
            var world = settings.World.IsValid ? settings.World : Player.Presented;
            if (!world.IsValid || (asset.id == 0 && director.IsNull) || settings.Clock != SequenceClock.Presentation ||
                !Time(settings.StartTime, out long ns) || !double.IsFinite(settings.Rate) || Unit.Creating?.Closing == true) return default;
            var bytes = new ArrayBufferWriter<byte>();
            using (var json = new Utf8JsonWriter(bytes))
            {
                json.WriteStartObject();
                json.WriteBoolean("prepare", prepare);
                json.WriteBoolean("hold_input", settings.HoldInput);
                json.WriteStartArray("hide_documents");
                if (settings.HideDocuments != null)
                    foreach (string name in settings.HideDocuments) json.WriteStringValue(name);
                json.WriteEndArray();
                json.WriteStartObject("bindings");
                if (settings.Bindings != null)
                    foreach (var (key, entity) in settings.Bindings) json.WriteNumber(key, entity.Id);
                json.WriteEndObject();
                json.WriteEndObject();
            }
            var run = new SequenceRun { Guard = prepare ? null : settings.Saves?.Guard("sequence"),
                PendingSaves = prepare ? settings.Saves : null };
            ulong cookie = ++_cookie;
            Runs.Add(cookie, run);
            ulong worldId = 0;
            ulong serial;
            fixed (byte* data = bytes.WrittenSpan)
                serial = Engine.Api->sequence_play(world.Checked, asset.id, director.Id, settings.Rate, ns,
                    (uint)settings.Wrap, data, (uint)bytes.WrittenCount, cookie, &Notify, &worldId);
            if (serial == 0)
            {
                Runs.Remove(cookie);
                run.Guard?.Dispose();
                return default;
            }
            run.World = worldId;
            if (Runs.ContainsKey(cookie)) run.Serial = serial;
            return new(run);
        }

        /// <summary>Called by Jage.Generated.Types.Register for the action methods in one assembly. bind turns a name and its
        /// arguments into the call once per clip and play; a span reuses it for every frame until its exit.</summary>
        public static bool RegisterActions(string declarations, [CalledPerEvent] Func<string, JsonElement, Action<SequenceActionContext>?> bind)
        {
            foreach (var source in Sources.Values) if (source == bind) return true;
            ulong cookie = ++_cookie;
            using var data = new Utf8(declarations, stackalloc byte[512]);
            if (Engine.Api->sequence_actions(cookie, data.Ptr, data.Length, &Act) == 0) return false;
            Sources.Add(cookie, bind);
            return true;
        }

        internal static Entity Resolve(ulong world, ulong serial, ulong director, uint scope, string name)
        {
            if (!Engine.Attached || string.IsNullOrEmpty(name)) return Entity.Null;
            using var data = new Utf8(name, stackalloc byte[256]);
            return new Entity(Engine.Api->sequence_binding(world, serial, director, scope, data.Ptr, data.Length));
        }

        private static SequenceRun? RunOf(ulong world, ulong serial)
        {
            if (serial == 0) return null;
            foreach (var run in Runs.Values)
                if (run.World == world && run.Serial == serial) return run;
            return new SequenceRun { World = world, Serial = serial };
        }

        [UnmanagedCallersOnly]
        private static void Act(ulong cookie, Native.JageWorld* world, ulong worldId, ulong serial, ulong director, uint phase, uint skipped,
            long local, uint scope, uint clip, byte* name, uint n, byte* args, uint size)
        {
            try
            {
                if (!Sources.TryGetValue(cookie, out var bind)) return;
                var key = (cookie, worldId, serial, director, clip);
                var text = new ReadOnlySpan<byte>(name, (int)n);
                var data = new ReadOnlySpan<byte>(args, (int)size);
                var step = (SequencePhase)phase;
                if (!Bound.TryGetValue(key, out var bound) || !text.SequenceEqual(bound.Name) || !data.SequenceEqual(bound.Args))
                {
                    using var parsed = JsonDocument.Parse(data.ToArray());
                    bound = new BoundAction { Name = text.ToArray(), Args = data.ToArray(), Run = RunOf(worldId, serial), Owner = Hosting.Host.OwnerOf(bind) };
                    using (new Dispatch.OwnerScope(bound.Owner)) bound.Call = bind(Encoding.UTF8.GetString(text), parsed.RootElement);
                    if (step is SequencePhase.Enter or SequencePhase.Update) Bound[key] = bound;
                }
                if (step is SequencePhase.Fire or SequencePhase.Exit) Bound.Remove(key);
                using var _ = new Dispatch.OwnerScope(bound.Owner);
                bound.Call?.Invoke(new SequenceActionContext(step, local, skipped != 0, new World(world), worldId,
                    bound.Run == null ? default : new SequenceHandle(bound.Run), new Entity(director), scope));
            }
            catch (Exception e) { Fault.Report("sequencer", "sequence action failed", e); }
        }

        [UnmanagedCallersOnly]
        private static void Notify(ulong cookie, ulong world, ulong serial, uint kind, byte* name, uint n, byte* payload, uint size)
        {
            try
            {
                if (!Runs.TryGetValue(cookie, out var run)) return;
                if (kind == 5)
                {
                    run.Guard?.Dispose();
                    run.Guard = null;
                    return;
                }
                run.World = world;
                run.Serial = kind == 4 ? 0 : serial;
                if (kind == 4) Runs.Remove(cookie);
                var handle = new SequenceHandle(run);
                if (kind == 0)
                {
                    GameHandlers.Invoke(Signal, Encoding.UTF8.GetString(name, (int)n), size == 0 ? "" : Encoding.UTF8.GetString(payload, (int)size), handle);
                    return;
                }
                if (run.End.Task.IsCompleted) return;
                run.Skip?.Dispose();
                run.Guard?.Dispose();
                run.Guard = null;
                var reason = kind == 4 ? SequenceResult.Stopped : (SequenceResult)(kind - 1);
                run.End.TrySetResult(reason);
                GameHandlers.Invoke(Finished, handle, reason);
            }
            catch (Exception e) { Fault.Report("sequencer", "sequence callback failed", e); }
        }

        internal static void Release(Unit unit)
        {
            foreach (var run in new List<SequenceRun>(Runs.Values))
                if (unit.Owns(run.Owner)) new SequenceHandle(run).Stop();
        }

        internal static void DropGameHandlers(AssemblyLoadContext? owner)
        {
            if (_subtitleChanged != null)
            {
                _subtitleChanged = GameHandlers.Drop(_subtitleChanged, owner);
                UpdateSubtitles();
            }
            Signal = GameHandlers.Drop(Signal, owner);
            Finished = GameHandlers.Drop(Finished, owner);
            foreach (var key in new List<ulong>(Sources.Keys))
            {
                if (owner != null && !GameHandlers.Owns(owner, Sources[key])) continue;
                Engine.Api->sequence_actions(key, null, 0, null);
                Sources.Remove(key);
                foreach (var bound in new List<(ulong Cookie, ulong World, ulong Serial, ulong Director, uint Clip)>(Bound.Keys))
                    if (bound.Cookie == key) Bound.Remove(bound);
            }
            if (owner == null)
                foreach (var run in new List<SequenceRun>(Runs.Values)) new SequenceHandle(run).Stop();
        }
    }
}
