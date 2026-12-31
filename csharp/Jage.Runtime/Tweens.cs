// source: eastlake2026, own, manual 43 "C# surface"
using System;
using System.Collections.Generic;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Text;
using System.Threading;
using Jage.Native;

namespace Jage.Tweens
{
    /// <summary>The 31 built-in eases, in the exact order of jage::tween::Ease (manual chapter 43).</summary>
    public enum Ease : ushort
    {
        Linear = 0,
        InSine, OutSine, InOutSine,
        InQuad, OutQuad, InOutQuad,
        InCubic, OutCubic, InOutCubic,
        InQuart, OutQuart, InOutQuart,
        InQuint, OutQuint, InOutQuint,
        InExpo, OutExpo, InOutExpo,
        InCirc, OutCirc, InOutCirc,
        InBack, OutBack, InOutBack,
        InElastic, OutElastic, InOutElastic,
        InBounce, OutBounce, InOutBounce,
    }

    /// <summary>How a tween repeats: Restart from the start, Yoyo back and forth, Incremental onward by the span each loop.</summary>
    public enum Loop : byte
    {
        Restart = 0,
        Yoyo = 1,
        Incremental = 2,
    }

    /// <summary>How an awaited tween ended.</summary>
    public enum TweenEnd : byte
    {
        Completed = 0,
        Killed = 1,
    }

    /// <summary>Presentation stage update points (manual chapter 43).</summary>
    public enum TweenPoint : byte
    {
        Frame = 0,
        Late = 1,
    }

    /// <summary>A 16-byte handle naming one simulation-tier track or presentation-tier stage row (manual chapter 43).</summary>
    [StructLayout(LayoutKind.Sequential, Size = 16)]
    public readonly unsafe struct Tween : IEquatable<Tween>
    {
        private readonly ulong _owner;
        private readonly uint _serial;
        private readonly byte _lane;
        private readonly byte _worldEpoch;
        private readonly ushort _worldSlot;

        internal Tween(ulong owner, uint serial, byte lane, byte worldEpoch, ushort worldSlot)
        {
            _owner = owner;
            _serial = serial;
            _lane = lane;
            _worldEpoch = worldEpoch;
            _worldSlot = worldSlot;
        }

        public bool IsValid => _serial != 0;
        public bool IsStage => _lane == Tweens.LaneStage;
        public Entity Entity => new(_owner);
        public bool IsAlive => IsAliveIn(World.Default);
        public bool IsPlaying => IsPlayingIn(World.Default);
        public float Progress => ProgressIn(World.Default);
        public int LoopsDone => LoopsDoneIn(World.Default);
        public double Phase => PhaseIn(World.Default);

        public bool IsAliveIn(World world)
        {
            int state = Tweens.QueryState(world, this, out _, out _, out _, out _, out _);
            return state == Tweens.StateRunning || state == Tweens.StatePaused;
        }

        public bool IsPlayingIn(World world)
        {
            return Tweens.QueryState(world, this, out _, out _, out _, out _, out _) == Tweens.StateRunning;
        }

        public float ProgressIn(World world)
        {
            int state = Tweens.QueryState(world, this, out long loops, out ulong frac, out int totalLoops, out _, out _);
            if (state == Tweens.StateCompleted) return 1f;
            if (state != Tweens.StateRunning && state != Tweens.StatePaused) return 0f;
            if (loops < 0) return 0f;
            double f = frac * (1.0 / 18446744073709551616.0);
            if (totalLoops > 1) return (float)Math.Clamp((loops + f) / totalLoops, 0.0, 1.0);
            return (float)Math.Clamp(f, 0.0, 1.0);
        }

        public int LoopsDoneIn(World world)
        {
            int state = Tweens.QueryState(world, this, out long loops, out _, out int totalLoops, out _, out _);
            if (state == Tweens.StateCompleted)
                return totalLoops > 0 ? totalLoops : (loops > 0 ? (int)Math.Min(loops, int.MaxValue) : 1);
            if (state != Tweens.StateRunning && state != Tweens.StatePaused) return 0;
            return loops > 0 ? (int)Math.Min(loops, int.MaxValue) : 0;
        }

        public double PhaseIn(World world)
        {
            int state = Tweens.QueryState(world, this, out long loops, out ulong frac, out _, out _, out _);
            if (state != Tweens.StateRunning && state != Tweens.StatePaused) return double.NaN;
            return loops + frac * (1.0 / 18446744073709551616.0);
        }

        internal JageTweenHandle ToNative() => new() { owner = _owner, serial = _serial, lane = _lane, world_epoch = _worldEpoch, world_slot = _worldSlot };
        internal ulong OwnerId => _owner;
        internal uint Serial => _serial;
        internal byte Lane => _lane;
        internal byte WorldEpoch => _worldEpoch;
        internal ushort WorldSlot => _worldSlot;

        /// <summary>Starts on World.Default (zero ABI crossings: writes directly into the world's shared native start queue).</summary>
        [MethodImpl(MethodImplOptions.AggressiveInlining)]
        public static Tween Move(Entity entity, Vec3 to, float duration) => Tweens.Move(World.Default, entity, to, duration);
        [MethodImpl(MethodImplOptions.AggressiveInlining)]
        public static Tween Scale(Entity entity, Vec3 to, float duration) => Tweens.Scale(World.Default, entity, to, duration);
        [MethodImpl(MethodImplOptions.AggressiveInlining)]
        public static Tween Rotate(Entity entity, Quat to, float duration) => Tweens.Rotate(World.Default, entity, to, duration);
        [MethodImpl(MethodImplOptions.AggressiveInlining)]
        public static Tween RotateEuler(Entity entity, Vec3 degrees, float duration) => Tweens.RotateEuler(World.Default, entity, degrees, duration);
        [MethodImpl(MethodImplOptions.AggressiveInlining)]
        public static Tween Field<T>(Entity entity, FieldRef<T> field, T to, float duration) where T : unmanaged => Tweens.Field(World.Default, entity, field, to, duration);

        /// <summary>Command-scope starts safe from IChunkSystem workers (recorded via CommandBuffer, deterministic across worker counts).</summary>
        public static Tween Move(ref SystemContext ctx, Entity entity, Vec3 to, float duration, Ease ease = Jage.Tweens.Ease.OutQuad,
            float delay = 0f, int loops = 1, Loop loop = Jage.Tweens.Loop.Restart, bool relative = false, bool from = false,
            bool bySpeed = false, bool snap = false, double timeScale = 1.0, uint tag = 0, ushort group = 0)
            => Tweens.Move(ctx.Commands, ctx.World, entity, to, duration, ease, delay, loops, loop, relative, from, bySpeed, snap, timeScale, tag, group);

        public static Tween Scale(ref SystemContext ctx, Entity entity, Vec3 to, float duration, Ease ease = Jage.Tweens.Ease.OutQuad,
            float delay = 0f, int loops = 1, Loop loop = Jage.Tweens.Loop.Restart, bool relative = false, bool from = false,
            bool bySpeed = false, bool snap = false, double timeScale = 1.0, uint tag = 0, ushort group = 0)
            => Tweens.Scale(ctx.Commands, ctx.World, entity, to, duration, ease, delay, loops, loop, relative, from, bySpeed, snap, timeScale, tag, group);

        public static Tween Rotate(ref SystemContext ctx, Entity entity, Quat to, float duration, Ease ease = Jage.Tweens.Ease.OutQuad,
            float delay = 0f, int loops = 1, Loop loop = Jage.Tweens.Loop.Restart, bool relative = false, bool from = false,
            bool bySpeed = false, bool snap = false, double timeScale = 1.0, uint tag = 0, ushort group = 0)
            => Tweens.Rotate(ctx.Commands, ctx.World, entity, to, duration, ease, delay, loops, loop, relative, from, bySpeed, snap, timeScale, tag, group);

        public static Tween RotateEuler(ref SystemContext ctx, Entity entity, Vec3 degrees, float duration, Ease ease = Jage.Tweens.Ease.OutQuad,
            float delay = 0f, int loops = 1, Loop loop = Jage.Tweens.Loop.Restart, bool relative = false, bool from = false,
            bool bySpeed = false, bool snap = false, double timeScale = 1.0, uint tag = 0, ushort group = 0)
            => Tweens.RotateEuler(ctx.Commands, ctx.World, entity, degrees, duration, ease, delay, loops, loop, relative, from, bySpeed, snap, timeScale, tag, group);

        public static Tween Field<T>(ref SystemContext ctx, Entity entity, FieldRef<T> field, T to, float duration, Ease ease = Jage.Tweens.Ease.OutQuad,
            float delay = 0f, int loops = 1, Loop loop = Jage.Tweens.Loop.Restart, bool relative = false, bool from = false,
            bool bySpeed = false, bool snap = false, double timeScale = 1.0, uint tag = 0, ushort group = 0) where T : unmanaged
            => Tweens.Field(ctx.Commands, ctx.World, entity, field, to, duration, ease, delay, loops, loop, relative, from, bySpeed, snap, timeScale, tag, group);

        /// <summary>Presentation-tier managed setter starts (batched once per frame point, zero managed allocations after warm-up).</summary>
        public static Tween Value<TState>(TState state, [CalledPerFrame] Action<TState, float> setter, float from, float to, float duration) where TState : class
            => Tweens.Value(World.Default, state, setter, from, to, duration);
        public static Tween Value<TState>(TState state, [CalledPerFrame] Action<TState, double> setter, double from, double to, float duration) where TState : class
            => Tweens.Value(World.Default, state, setter, from, to, duration);
        public static Tween Value<TState>(TState state, [CalledPerFrame] Action<TState, Vec2> setter, Vec2 from, Vec2 to, float duration) where TState : class
            => Tweens.Value(World.Default, state, setter, from, to, duration);
        public static Tween Value<TState>(TState state, [CalledPerFrame] Action<TState, Vec3> setter, Vec3 from, Vec3 to, float duration) where TState : class
            => Tweens.Value(World.Default, state, setter, from, to, duration);
        public static Tween Value<TState>(TState state, [CalledPerFrame] Action<TState, Vec4> setter, Vec4 from, Vec4 to, float duration) where TState : class
            => Tweens.Value(World.Default, state, setter, from, to, duration);
        public static Tween Value<TState>(TState state, [CalledPerFrame] Action<TState, Color> setter, Color from, Color to, float duration) where TState : class
            => Tweens.Value(World.Default, state, setter, from, to, duration);

        /// <summary>Presentation-tier material, property-block and audio starts.</summary>
        public static Tween PropertyBlockFloat(Entity entity, string property, float to, float duration)
            => Tweens.PropertyBlockFloat(World.Default, entity, property, to, duration);
        public static Tween PropertyBlockFloat(Entity entity, string property, float from, float to, float duration)
            => Tweens.PropertyBlockFloat(World.Default, entity, property, from, to, duration);
        public static Tween PropertyBlockColor(Entity entity, string property, Color to, float duration)
            => Tweens.PropertyBlockColor(World.Default, entity, property, to, duration);
        public static Tween PropertyBlockColor(Entity entity, string property, Color from, Color to, float duration)
            => Tweens.PropertyBlockColor(World.Default, entity, property, from, to, duration);
        public static Tween PropertyBlockVector(Entity entity, string property, Vec4 to, float duration)
            => Tweens.PropertyBlockVector(World.Default, entity, property, to, duration);
        public static Tween PropertyBlockVector(Entity entity, string property, Vec4 from, Vec4 to, float duration)
            => Tweens.PropertyBlockVector(World.Default, entity, property, from, to, duration);

        public static Tween MaterialFloat(ulong materialId, string property, float to, float duration)
            => Tweens.MaterialFloat(World.Default, materialId, property, to, duration);
        public static Tween MaterialFloat(ulong materialId, string property, float from, float to, float duration)
            => Tweens.MaterialFloat(World.Default, materialId, property, from, to, duration);
        public static Tween MaterialColor(ulong materialId, string property, Color to, float duration)
            => Tweens.MaterialColor(World.Default, materialId, property, to, duration);
        public static Tween MaterialColor(ulong materialId, string property, Color from, Color to, float duration)
            => Tweens.MaterialColor(World.Default, materialId, property, from, to, duration);
        public static Tween MaterialVector(ulong materialId, string property, Vec4 to, float duration)
            => Tweens.MaterialVector(World.Default, materialId, property, to, duration);
        public static Tween MaterialVector(ulong materialId, string property, Vec4 from, Vec4 to, float duration)
            => Tweens.MaterialVector(World.Default, materialId, property, from, to, duration);

        public static Tween BusVolume(uint busId, float to, float duration)
            => Tweens.BusVolume(World.Default, busId, to, duration);
        public static Tween BusVolume(uint busId, float from, float to, float duration)
            => Tweens.BusVolume(World.Default, busId, from, to, duration);
        public static Tween AudioParameter(string name, float to, float duration)
            => Tweens.AudioParameter(World.Default, name, to, duration);
        public static Tween AudioParameter(string name, float from, float to, float duration)
            => Tweens.AudioParameter(World.Default, name, from, to, duration);

#if JAGE_ENGINE_SERVICES
        public static Tween MaterialFloat(Jage.Rendering.Material material, string property, float to, float duration)
            => Tweens.MaterialFloat(World.Default, material.Id, property, to, duration);
        public static Tween MaterialFloat(Jage.Rendering.Material material, string property, float from, float to, float duration)
            => Tweens.MaterialFloat(World.Default, material.Id, property, from, to, duration);
        public static Tween MaterialColor(Jage.Rendering.Material material, string property, Color to, float duration)
            => Tweens.MaterialColor(World.Default, material.Id, property, to, duration);
        public static Tween MaterialColor(Jage.Rendering.Material material, string property, Color from, Color to, float duration)
            => Tweens.MaterialColor(World.Default, material.Id, property, from, to, duration);
        public static Tween MaterialVector(Jage.Rendering.Material material, string property, Vec4 to, float duration)
            => Tweens.MaterialVector(World.Default, material.Id, property, to, duration);
        public static Tween MaterialVector(Jage.Rendering.Material material, string property, Vec4 from, Vec4 to, float duration)
            => Tweens.MaterialVector(World.Default, material.Id, property, from, to, duration);
        public static Tween BusVolume(Jage.Audio.Bus bus, float to, float duration)
            => Tweens.BusVolume(World.Default, bus.Define(), to, duration);
        public static Tween BusVolume(Jage.Audio.Bus bus, float from, float to, float duration)
            => Tweens.BusVolume(World.Default, bus.Define(), from, to, duration);
#endif

        /// <summary>Fluent modifiers patch the queued record in place with zero ABI crossings.</summary>
        [MethodImpl(MethodImplOptions.AggressiveInlining)]
        public Tween Ease(Ease ease) => PatchEase(World.Default, ease);
        [MethodImpl(MethodImplOptions.AggressiveInlining)]
        public Tween Loops(int count, Loop mode = Jage.Tweens.Loop.Restart) => PatchLoops(World.Default, count, mode);
        [MethodImpl(MethodImplOptions.AggressiveInlining)]
        public Tween Delay(float seconds) => PatchDelay(World.Default, seconds);
        [MethodImpl(MethodImplOptions.AggressiveInlining)]
        public Tween Relative() => PatchFlag(World.Default, Tweens.FlagRelative);
        [MethodImpl(MethodImplOptions.AggressiveInlining)]
        public Tween From() => PatchFlag(World.Default, Tweens.FlagFrom);
        [MethodImpl(MethodImplOptions.AggressiveInlining)]
        public Tween BySpeed() => PatchFlag(World.Default, Tweens.FlagBySpeed);
        [MethodImpl(MethodImplOptions.AggressiveInlining)]
        public Tween Snap() => PatchFlag(World.Default, Tweens.FlagSnap);
        [MethodImpl(MethodImplOptions.AggressiveInlining)]
        public Tween TimeScale(double scale) => PatchRate(World.Default, scale);
        [MethodImpl(MethodImplOptions.AggressiveInlining)]
        public Tween Tag(uint tag) => PatchTag(World.Default, tag);
        [MethodImpl(MethodImplOptions.AggressiveInlining)]
        public Tween Group(ushort group) => PatchGroup(World.Default, group);
        public Tween Owner(IBehaviour owner) => Owner(World.Default, owner);
        public Tween Frame() => MoveOrPatchPoint(World.Default, TweenPoint.Frame);
        public Tween Late() => MoveOrPatchPoint(World.Default, TweenPoint.Late);
        public Tween Unscaled() => PatchUnscaled(World.Default);

        [MethodImpl(MethodImplOptions.AggressiveInlining)]
        public Tween Ease(World world, Ease ease) => PatchEase(world, ease);
        [MethodImpl(MethodImplOptions.AggressiveInlining)]
        public Tween Loops(World world, int count, Loop mode = Jage.Tweens.Loop.Restart) => PatchLoops(world, count, mode);
        [MethodImpl(MethodImplOptions.AggressiveInlining)]
        public Tween Delay(World world, float seconds) => PatchDelay(world, seconds);
        [MethodImpl(MethodImplOptions.AggressiveInlining)]
        public Tween Relative(World world) => PatchFlag(world, Tweens.FlagRelative);
        [MethodImpl(MethodImplOptions.AggressiveInlining)]
        public Tween From(World world) => PatchFlag(world, Tweens.FlagFrom);
        [MethodImpl(MethodImplOptions.AggressiveInlining)]
        public Tween BySpeed(World world) => PatchFlag(world, Tweens.FlagBySpeed);
        [MethodImpl(MethodImplOptions.AggressiveInlining)]
        public Tween Snap(World world) => PatchFlag(world, Tweens.FlagSnap);
        [MethodImpl(MethodImplOptions.AggressiveInlining)]
        public Tween TimeScale(World world, double scale) => PatchRate(world, scale);
        [MethodImpl(MethodImplOptions.AggressiveInlining)]
        public Tween Tag(World world, uint tag) => PatchTag(world, tag);
        [MethodImpl(MethodImplOptions.AggressiveInlining)]
        public Tween Group(World world, ushort group) => PatchGroup(world, group);
        public Tween Owner(World world, IBehaviour owner)
        {
            if (_serial != 0 && owner != null) Tweens.RegisterOwner(world, this, owner);
            return this;
        }
        public Tween Frame(World world) => MoveOrPatchPoint(world, TweenPoint.Frame);
        public Tween Late(World world) => MoveOrPatchPoint(world, TweenPoint.Late);
        public Tween Unscaled(World world) => PatchUnscaled(world);

        [MethodImpl(MethodImplOptions.AggressiveInlining)]
        private JageTweenRecord* QueuedSimRecord(World world)
        {
            if (_serial == 0) return null;
            if (!Tweens.TryResolvePending(world, this, out JageTweenRecord* rec, out bool wrongWorld))
            {
                if (!wrongWorld) WarnPostDrain();
                return null;
            }
            return rec;
        }

        [MethodImpl(MethodImplOptions.AggressiveInlining)]
        private JageTweenStageRecord* QueuedStageRecord(World world)
        {
            if (_serial == 0) return null;
            if (!Tweens.TryResolvePendingStage(world, this, out JageTweenStageRecord* rec, out bool wrongWorld))
            {
                if (!wrongWorld) WarnPostDrain();
                return null;
            }
            return rec;
        }

        [MethodImpl(MethodImplOptions.NoInlining)]
        private static void WarnPostDrain() => Log.Warning("tween", "fluent modifier called after the start queue drained; ignored");

        internal bool IsPendingIn(World world)
        {
            if (_serial == 0) return false;
            if (IsStage) return Tweens.TryResolvePendingStage(world, this, out _, out _);
            if (Tweens.TryResolvePending(world, this, out _, out bool wrong)) return true;
            return !wrong && _lane == Tweens.LaneField && Tweens.TryResolvePendingStage(world, this, out _, out _);
        }

        private bool ResolvePendingEither(World world, out JageTweenRecord* simRec, out JageTweenStageRecord* stageRec)
        {
            simRec = null;
            stageRec = null;
            if (_serial == 0) return false;
            if (IsStage)
            {
                stageRec = QueuedStageRecord(world);
                return stageRec != null;
            }
            if (Tweens.TryResolvePending(world, this, out simRec, out bool wrong)) return true;
            if (wrong) return false;
            if (_lane == Tweens.LaneField && Tweens.TryResolvePendingStage(world, this, out stageRec, out _)) return true;
            WarnPostDrain();
            return false;
        }

        [MethodImpl(MethodImplOptions.AggressiveInlining)]
        private Tween PatchEase(World w, Ease ease)
        {
            if (ResolvePendingEither(w, out var sr, out var tr))
            {
                if (tr != null) tr->ease = (ushort)ease;
                else sr->ease = (ushort)ease;
            }
            return this;
        }
        [MethodImpl(MethodImplOptions.AggressiveInlining)]
        private Tween PatchLoops(World w, int count, Loop mode)
        {
            if (ResolvePendingEither(w, out var sr, out var tr))
            {
                if (tr != null) { tr->loops = count; tr->loop = (byte)mode; }
                else { sr->loops = count; sr->loop = (byte)mode; }
            }
            return this;
        }
        [MethodImpl(MethodImplOptions.AggressiveInlining)]
        private Tween PatchDelay(World w, float seconds)
        {
            if (ResolvePendingEither(w, out var sr, out var tr))
            {
                if (tr != null) tr->delay = seconds;
                else sr->delay = seconds;
            }
            return this;
        }
        [MethodImpl(MethodImplOptions.AggressiveInlining)]
        private Tween PatchFlag(World w, byte flag)
        {
            if (ResolvePendingEither(w, out var sr, out var tr))
            {
                if (tr != null) tr->flags |= flag;
                else sr->flags |= flag;
            }
            return this;
        }
        [MethodImpl(MethodImplOptions.AggressiveInlining)]
        private Tween PatchRate(World w, double scale)
        {
            if (ResolvePendingEither(w, out var sr, out var tr))
            {
                if (tr != null) tr->rate = scale;
                else sr->rate = scale;
            }
            return this;
        }
        [MethodImpl(MethodImplOptions.AggressiveInlining)]
        private Tween PatchTag(World w, uint tag)
        {
            if (ResolvePendingEither(w, out var sr, out var tr))
            {
                if (tr != null) tr->tag = tag;
                else sr->tag = tag;
            }
            return this;
        }
        [MethodImpl(MethodImplOptions.AggressiveInlining)]
        private Tween PatchGroup(World w, ushort group)
        {
            if (ResolvePendingEither(w, out var sr, out var tr))
            {
                if (tr != null) tr->group = group;
                else sr->group = group;
            }
            return this;
        }

        private Tween PatchUnscaled(World world)
        {
            if (IsStage)
            {
                var r = QueuedStageRecord(world);
                if (r != null) r->flags |= Tweens.FlagUnscaled;
                return this;
            }
            if (_lane == Tweens.LaneField && Tweens.TryResolvePendingStage(world, this, out var tr, out _))
            {
                tr->flags |= Tweens.FlagUnscaled;
                return this;
            }
            Log.Warning("tween", "Unscaled applies to presentation stage tweens only (call Frame or Late first for a component field)");
            return this;
        }

        private Tween MoveOrPatchPoint(World world, TweenPoint point)
        {
            if (Tweens.RefuseIfChunkSystem()) return this;
            if (IsStage)
            {
                var r = QueuedStageRecord(world);
                if (r != null) r->point = (byte)point;
                return this;
            }
            if (_lane != Tweens.LaneField)
            {
                Log.Warning("tween", "Frame and Late points on simulation targets apply to Field tweens only (decision D2)");
                return this;
            }
            if (Tweens.TryResolvePendingStage(world, this, out var existing, out bool wrongStage))
            {
                existing->point = (byte)point;
                return this;
            }
            if (wrongStage) return this;
            var simRec = QueuedSimRecord(world);
            if (simRec == null) return this;
            JageTweenRecord copy = *simRec;
            simRec->op = Tweens.OpCancelled;
            Tweens.PromoteFieldToStage(world, in copy, point);
            return this;
        }

        /// <summary>Control on World.Default or an explicit World.</summary>
        public bool Pause() => Control(World.Default, Tweens.CtrlPause, 0);
        public bool Resume() => Control(World.Default, Tweens.CtrlResume, 0);
        public bool Rewind() => Control(World.Default, Tweens.CtrlRewind, 0);
        public bool Restart() => Control(World.Default, Tweens.CtrlRestart, 0);
        public bool Complete() => Control(World.Default, Tweens.CtrlComplete, 0);
        public bool Kill() => Control(World.Default, Tweens.CtrlKill, 0);
        public bool Seek(double seconds) => Control(World.Default, Tweens.CtrlSeek, seconds);
        public bool SetTimeScale(double scale) => Control(World.Default, Tweens.CtrlRate, scale);

        public bool Pause(World world) => Control(world, Tweens.CtrlPause, 0);
        public bool Resume(World world) => Control(world, Tweens.CtrlResume, 0);
        public bool Rewind(World world) => Control(world, Tweens.CtrlRewind, 0);
        public bool Restart(World world) => Control(world, Tweens.CtrlRestart, 0);
        public bool Complete(World world) => Control(world, Tweens.CtrlComplete, 0);
        public bool Kill(World world) => Control(world, Tweens.CtrlKill, 0);
        public bool Seek(World world, double seconds) => Control(world, Tweens.CtrlSeek, seconds);
        public bool SetTimeScale(World world, double scale) => Control(world, Tweens.CtrlRate, scale);

        private bool Control(World world, uint op, double arg)
        {
            if (_serial == 0) return false;
            if (!Tweens.CheckWorld(world, this)) return false;
            var h = ToNative();
            return IsStage
                ? Engine.Api->tween_stage_control(world.Checked, &h, op, arg) != 0
                : Engine.Api->tween_control(world.Checked, &h, op, arg) != 0;
        }

        /// <summary>Allocation-free callbacks taking an explicit state object and static delegate.</summary>
        public Tween OnStart<TState>(TState state, [CalledPerEvent] Action<TState> callback) where TState : class => OnStart(World.Default, state, callback);
        public Tween OnLoop<TState>(TState state, [CalledPerEvent] Action<TState, int> callback) where TState : class => OnLoop(World.Default, state, callback);
        public Tween OnComplete<TState>(TState state, [CalledPerEvent] Action<TState> callback) where TState : class => OnComplete(World.Default, state, callback);
        public Tween OnKill<TState>(TState state, [CalledPerEvent] Action<TState> callback) where TState : class => OnKill(World.Default, state, callback);
        public Tween OnRewind<TState>(TState state, [CalledPerEvent] Action<TState> callback) where TState : class => OnRewind(World.Default, state, callback);
        public Tween OnUpdate<TState>(TState state, [CalledPerFrame] Action<TState> callback) where TState : class => OnUpdate(World.Default, state, callback);
        public Tween OnPause<TState>(TState state, [CalledPerEvent] Action<TState> callback) where TState : class => OnPause(World.Default, state, callback);
        public Tween OnResume<TState>(TState state, [CalledPerEvent] Action<TState> callback) where TState : class => OnResume(World.Default, state, callback);

        public Tween OnStart<TState>(World world, TState state, [CalledPerEvent] Action<TState> callback) where TState : class
        {
            if (_serial != 0 && callback != null) Tweens.RegisterStart(world, this, state, callback);
            return this;
        }

        public Tween OnLoop<TState>(World world, TState state, [CalledPerEvent] Action<TState, int> callback) where TState : class
        {
            if (_serial != 0 && callback != null) Tweens.RegisterLoop(world, this, state, callback);
            return this;
        }

        public Tween OnComplete<TState>(World world, TState state, [CalledPerEvent] Action<TState> callback) where TState : class
        {
            if (_serial != 0 && callback != null) Tweens.RegisterComplete(world, this, state, callback);
            return this;
        }

        public Tween OnKill<TState>(World world, TState state, [CalledPerEvent] Action<TState> callback) where TState : class
        {
            if (_serial != 0 && callback != null) Tweens.RegisterKill(world, this, state, callback);
            return this;
        }

        public Tween OnRewind<TState>(World world, TState state, [CalledPerEvent] Action<TState> callback) where TState : class
        {
            if (_serial != 0 && callback != null) Tweens.RegisterRewind(world, this, state, callback);
            return this;
        }

        public Tween OnUpdate<TState>(World world, TState state, [CalledPerFrame] Action<TState> callback) where TState : class
        {
            if (_serial != 0 && callback != null) Tweens.RegisterUpdate(world, this, state, callback);
            return this;
        }

        public Tween OnPause<TState>(World world, TState state, [CalledPerEvent] Action<TState> callback) where TState : class
        {
            if (_serial != 0 && callback != null) Tweens.RegisterPause(world, this, state, callback);
            return this;
        }

        public Tween OnResume<TState>(World world, TState state, [CalledPerEvent] Action<TState> callback) where TState : class
        {
            if (_serial != 0 && callback != null) Tweens.RegisterResume(world, this, state, callback);
            return this;
        }

        /// <summary>Convenience callbacks without an explicit state parameter.</summary>
        public Tween OnStart([CalledPerEvent] Action callback) => OnStart(World.Default, callback);
        public Tween OnLoop([CalledPerEvent] Action<int> callback) => OnLoop(World.Default, callback);
        public Tween OnComplete([CalledPerEvent] Action callback) => OnComplete(World.Default, callback);
        public Tween OnKill([CalledPerEvent] Action callback) => OnKill(World.Default, callback);
        public Tween OnRewind([CalledPerEvent] Action callback) => OnRewind(World.Default, callback);
        public Tween OnUpdate([CalledPerFrame] Action callback) => OnUpdate(World.Default, callback);
        public Tween OnPause([CalledPerEvent] Action callback) => OnPause(World.Default, callback);
        public Tween OnResume([CalledPerEvent] Action callback) => OnResume(World.Default, callback);

        public Tween OnStart(World world, [CalledPerEvent] Action callback) { if (_serial != 0 && callback != null) Tweens.RegisterStartPlain(world, this, callback); return this; }
        public Tween OnLoop(World world, [CalledPerEvent] Action<int> callback) { if (_serial != 0 && callback != null) Tweens.RegisterLoopPlain(world, this, callback); return this; }
        public Tween OnComplete(World world, [CalledPerEvent] Action callback) { if (_serial != 0 && callback != null) Tweens.RegisterCompletePlain(world, this, callback); return this; }
        public Tween OnKill(World world, [CalledPerEvent] Action callback) { if (_serial != 0 && callback != null) Tweens.RegisterKillPlain(world, this, callback); return this; }
        public Tween OnRewind(World world, [CalledPerEvent] Action callback) { if (_serial != 0 && callback != null) Tweens.RegisterRewindPlain(world, this, callback); return this; }
        public Tween OnUpdate(World world, [CalledPerFrame] Action callback) { if (_serial != 0 && callback != null) Tweens.RegisterUpdatePlain(world, this, callback); return this; }
        public Tween OnPause(World world, [CalledPerEvent] Action callback) { if (_serial != 0 && callback != null) Tweens.RegisterPausePlain(world, this, callback); return this; }
        public Tween OnResume(World world, [CalledPerEvent] Action callback) { if (_serial != 0 && callback != null) Tweens.RegisterResumePlain(world, this, callback); return this; }

        public TweenAwaiter GetAwaiter() => new(this, World.Default, CancellationToken.None);
        public TweenAwaiter GetAwaiter(World world) => new(this, world, CancellationToken.None);
        public TweenAwaiter GetAwaiter(CancellationToken cancellation) => new(this, World.Default, cancellation);
        public TweenAwaitable WithCancellation(CancellationToken cancellation) => new(this, World.Default, cancellation);
        public TweenAwaitable WithCancellation(World world, CancellationToken cancellation) => new(this, world, cancellation);

        public TweenWaitAwaitable WaitLoops(int loops, CancellationToken cancellation = default) => new(this, World.Default, Tweens.WaitKindLoops, loops, 0.0, cancellation);
        public TweenWaitAwaitable WaitLoops(World world, int loops, CancellationToken cancellation = default) => new(this, world, Tweens.WaitKindLoops, loops, 0.0, cancellation);
        public TweenWaitAwaitable WaitTime(double seconds, CancellationToken cancellation = default) => new(this, World.Default, Tweens.WaitKindTime, 0, seconds, cancellation);
        public TweenWaitAwaitable WaitTime(World world, double seconds, CancellationToken cancellation = default) => new(this, world, Tweens.WaitKindTime, 0, seconds, cancellation);

        public bool Equals(Tween o) => _owner == o._owner && _serial == o._serial && _lane == o._lane && _worldEpoch == o._worldEpoch && _worldSlot == o._worldSlot;
        public override bool Equals(object? o) => o is Tween t && Equals(t);
        public override int GetHashCode() => HashCode.Combine(_owner, _serial, _lane, _worldEpoch, _worldSlot);
        public static bool operator ==(Tween a, Tween b) => a.Equals(b);
        public static bool operator !=(Tween a, Tween b) => !a.Equals(b);
    }

    public readonly struct TweenAwaitable
    {
        private readonly Tween _tween;
        private readonly World _world;
        private readonly CancellationToken _cancellation;

        internal TweenAwaitable(Tween tween, World world, CancellationToken cancellation)
        {
            _tween = tween;
            _world = world;
            _cancellation = cancellation;
        }

        public TweenAwaiter GetAwaiter() => new(_tween, _world, _cancellation);
    }

    /// <summary>Awaiter for `await tween`, returning TweenEnd.Completed or TweenEnd.Killed with zero per-await allocations.</summary>
    public readonly struct TweenAwaiter : ICriticalNotifyCompletion
    {
        private readonly Tween _tween;
        private readonly World _world;
        private readonly CancellationToken _cancellation;

        internal TweenAwaiter(Tween tween, World world, CancellationToken cancellation)
        {
            _tween = tween;
            _world = world;
            _cancellation = cancellation;
        }

        public bool IsCompleted
        {
            get
            {
                if (_cancellation.IsCancellationRequested) return true;
                if (!_tween.IsValid) return true;
                if (_tween.IsPendingIn(_world)) return false;
                int state = Tweens.QueryState(_world, _tween, out _, out _, out _, out _, out _);
                return state != Tweens.StateRunning && state != Tweens.StatePaused;
            }
        }

        public void OnCompleted([CalledPerEvent] Action continuation) => Tweens.RegisterAwait(_world, _tween, Tweens.WaitKindEnd, 0, 0.0, _cancellation, continuation);
        public void UnsafeOnCompleted([CalledPerEvent] Action continuation) => Tweens.RegisterAwait(_world, _tween, Tweens.WaitKindEnd, 0, 0.0, _cancellation, continuation);

        public TweenEnd GetResult()
        {
            _cancellation.ThrowIfCancellationRequested();
            if (!_tween.IsValid) return TweenEnd.Killed;
            return Tweens.ResolveAwaitEnd(_world, _tween);
        }
    }

    public readonly struct TweenWaitAwaitable
    {
        private readonly Tween _tween;
        private readonly World _world;
        private readonly byte _kind;
        private readonly int _targetLoops;
        private readonly double _targetSeconds;
        private readonly CancellationToken _cancellation;

        internal TweenWaitAwaitable(Tween tween, World world, byte kind, int targetLoops, double targetSeconds, CancellationToken cancellation)
        {
            _tween = tween;
            _world = world;
            _kind = kind;
            _targetLoops = targetLoops;
            _targetSeconds = targetSeconds;
            _cancellation = cancellation;
        }

        public TweenWaitAwaiter GetAwaiter() => new(_tween, _world, _kind, _targetLoops, _targetSeconds, _cancellation);
    }

    public readonly struct TweenWaitAwaiter : ICriticalNotifyCompletion
    {
        private readonly Tween _tween;
        private readonly World _world;
        private readonly byte _kind;
        private readonly int _targetLoops;
        private readonly double _targetSeconds;
        private readonly CancellationToken _cancellation;

        internal TweenWaitAwaiter(Tween tween, World world, byte kind, int targetLoops, double targetSeconds, CancellationToken cancellation)
        {
            _tween = tween;
            _world = world;
            _kind = kind;
            _targetLoops = targetLoops;
            _targetSeconds = targetSeconds;
            _cancellation = cancellation;
        }

        public bool IsCompleted
        {
            get
            {
                if (_cancellation.IsCancellationRequested) return true;
                if (!_tween.IsValid) return true;
                if (_kind == Tweens.WaitKindLoops && _targetLoops <= 0) return true;
                if (_kind == Tweens.WaitKindTime && _targetSeconds <= 0.0) return true;
                if (_tween.IsPendingIn(_world)) return false;
                int state = Tweens.QueryState(_world, _tween, out long loops, out _, out _, out _, out double elapsed);
                if (state != Tweens.StateRunning && state != Tweens.StatePaused) return true;
                if (_kind == Tweens.WaitKindLoops && loops >= _targetLoops) return true;
                if (_kind == Tweens.WaitKindTime && elapsed >= _targetSeconds - 1e-9) return true;
                return false;
            }
        }

        public void OnCompleted([CalledPerEvent] Action continuation) => Tweens.RegisterAwait(_world, _tween, _kind, _targetLoops, _targetSeconds, _cancellation, continuation);
        public void UnsafeOnCompleted([CalledPerEvent] Action continuation) => Tweens.RegisterAwait(_world, _tween, _kind, _targetLoops, _targetSeconds, _cancellation, continuation);

        public TweenEnd GetResult()
        {
            _cancellation.ThrowIfCancellationRequested();
            if (!_tween.IsValid) return TweenEnd.Killed;
            return Tweens.ResolveWaitEnd(_world, _tween);
        }
    }

    /// <summary>World-level tween operations, filters, stage points, settings and batched callback dispatch (manual chapter 43).</summary>
    public static unsafe class Tweens
    {
        internal const byte OpMove = 0;
        internal const byte OpScale = 1;
        internal const byte OpRotate = 2;
        internal const byte OpRotateEuler = 3;
        internal const byte OpField = 4;
        internal const byte OpDelay = 7;
        internal const byte OpCancelled = 255;

        internal const byte LanePosition = 0;
        internal const byte LaneRotation = 1;
        internal const byte LaneScale = 2;
        internal const byte LaneField = 3;
        internal const byte LaneDelay = 4;
        internal const byte LaneStage = 0x80;
        internal const byte SlotBySerial = 255;

        internal const byte FlagRelative = 1;
        internal const byte FlagFrom = 2;
        internal const byte FlagBySpeed = 4;
        internal const byte FlagSnap = 8;
        internal const byte FlagWatched = 16;
        internal const byte FlagUnscaled = 16;

        internal const byte WriterNone = 0;
        internal const byte WriterEntityField = 1;
        internal const byte WriterPropertyBlock = 2;
        internal const byte WriterRuntimeMaterial = 3;
        internal const byte WriterAudioBus = 4;
        internal const byte WriterAudioParameter = 5;
        internal const byte WriterManagedSetter = 6;

        internal const byte PropFloat = 0;
        internal const byte PropColor = 1;
        internal const byte PropVector = 2;

        internal const uint CtrlPause = 0;
        internal const uint CtrlResume = 1;
        internal const uint CtrlRewind = 2;
        internal const uint CtrlRestart = 3;
        internal const uint CtrlComplete = 4;
        internal const uint CtrlKill = 5;
        internal const uint CtrlSeek = 6;
        internal const uint CtrlRate = 7;

        internal const uint FilterEntity = 0;
        internal const uint FilterTag = 1;
        internal const uint FilterGroup = 2;
        internal const uint FilterAll = 3;
        internal const uint FilterMaterial = 4;
        internal const uint FilterAudioBus = 5;
        internal const uint FilterAudioParameter = 6;
        internal const uint FilterAnyTarget = 7;

        internal const int StateGone = 0;
        internal const int StateRunning = 1;
        internal const int StatePaused = 2;
        internal const int StateCompleted = 3;
        internal const int StateKilled = 4;

        internal const byte WaitKindEnd = 0;
        internal const byte WaitKindLoops = 1;
        internal const byte WaitKindTime = 2;

        private const byte EventStarted = 0;
        private const byte EventLoopDone = 1;
        private const byte EventCompleted = 2;
        private const byte EventKilled = 3;
        private const byte EventRewound = 4;
        private const byte EventDestroyed = 5;
        private const byte EventPaused = 6;
        private const byte EventResumed = 7;

        private const int DefaultWatcherCapacity = 256;
        private const int DefaultAwaitCapacity = 128;
        private const int RecentEndCapacity = 256;

        private struct RecentEnd
        {
            public ulong Owner;
            public uint Serial;
            public byte Lane;
            public TweenEnd End;
        }

        private struct AwaitNode
        {
            public int Next;
            public int WatcherSlot;
            public uint Version;
            public byte Kind;
            public int TargetLoops;
            public double TargetSeconds;
            public Action? Continuation;
            public Behaviours.AwaitContext? Context;
            public Unit? OwnerUnit;
            public CancellationToken Token;
            public CancellationTokenRegistration Registration;
            public bool Active;
        }

        private struct Watcher
        {
            public ulong Entity;
            public uint Serial;
            public byte Lane;
            public byte CallbackMask;
            public bool IsStage;
            public bool Paused;
            public bool HasUpdate;
            public int HashNext;
            public int EntityNext;
            public int AwaitHead;
            public IBehaviour? OwnerBehaviour;
            public Unit? OwnerUnit;

            public object? StartFn;
            public object? StartState;
            public delegate*<object, object?, void> StartInvoke;

            public object? LoopFn;
            public object? LoopState;
            public delegate*<object, object?, int, void> LoopInvoke;

            public object? CompleteFn;
            public object? CompleteState;
            public delegate*<object, object?, void> CompleteInvoke;

            public object? KillFn;
            public object? KillState;
            public delegate*<object, object?, void> KillInvoke;

            public object? RewindFn;
            public object? RewindState;
            public delegate*<object, object?, void> RewindInvoke;

            public object? UpdateFn;
            public object? UpdateState;
            public delegate*<object, object?, void> UpdateInvoke;

            public object? PauseFn;
            public object? PauseState;
            public delegate*<object, object?, void> PauseInvoke;

            public object? ResumeFn;
            public object? ResumeState;
            public delegate*<object, object?, void> ResumeInvoke;

            public object? SetterFn;
            public object? SetterState;
            public delegate*<object, object?, double, double, double, double, void> SetterInvoke;
        }

        private sealed class CancelBox
        {
            private readonly WorldState _ws;
            private readonly int _nodeIndex;
            private readonly uint _version;

            internal CancelBox(WorldState ws, int nodeIndex, uint version)
            {
                _ws = ws;
                _nodeIndex = nodeIndex;
                _version = version;
            }

            internal void Cancel() => Tweens.CancelAwaitNode(_ws, _nodeIndex, _version);
        }

        private sealed class WorldState
        {
            public World World;
            public JageWorld* WorldPtr;
            public JageTweenQueue* Queue;
            public JageTweenStageQueue* StageQueue;
            public ushort WorldSlot;
            public byte WorldEpoch;
            public Watcher[] Slots;
            public int[] Buckets;
            public int[] EntityBuckets;
            public int FreeHead = -1;
            public int UsedCount;
            public int ActiveCount;
            public int StageActiveCount;
            public int UpdateCount;
            public int TimeWaitCount;

            public AwaitNode[] AwaitNodes;
            public int AwaitFreeHead = -1;
            public int AwaitUsedCount;
            public uint AwaitVersion = 1;

            public readonly RecentEnd[] RecentEnds = new RecentEnd[RecentEndCapacity];
            public uint RecentEndHead;
            public ulong LastEndOwner;
            public uint LastEndSerial;
            public byte LastEndLane;
            public TweenEnd LastEndResult;

            public readonly List<int> ScratchIndices = new();

            public WorldState(World world, JageWorld* worldPtr, JageTweenQueue* queue, int watcherCap)
            {
                World = world;
                WorldPtr = worldPtr;
                Queue = queue;
                WorldSlot = queue != null ? queue->world_slot : (ushort)0;
                WorldEpoch = queue != null ? queue->world_epoch : (byte)0;
                int cap = Math.Max(watcherCap, 16);
                int bcap = NextPowerOfTwo(cap * 2);
                Slots = new Watcher[cap];
                Buckets = new int[bcap];
                EntityBuckets = new int[bcap];
                Array.Fill(Buckets, -1);
                Array.Fill(EntityBuckets, -1);
                AwaitNodes = new AwaitNode[DefaultAwaitCapacity];
            }

            public void SyncUpdateWatched()
            {
                if (Queue != null) Queue->update_watched = (uint)(UpdateCount + TimeWaitCount);
            }
        }

        private static class SetterTrampoline<TState> where TState : class
        {
            public static void InvokeFloat(object fn, object? state, double v0, double v1, double v2, double v3)
                => Unsafe.As<Action<TState, float>>(fn)(Unsafe.As<TState>(state!), (float)v0);
            public static void InvokeDouble(object fn, object? state, double v0, double v1, double v2, double v3)
                => Unsafe.As<Action<TState, double>>(fn)(Unsafe.As<TState>(state!), v0);
            public static void InvokeVec2(object fn, object? state, double v0, double v1, double v2, double v3)
                => Unsafe.As<Action<TState, Vec2>>(fn)(Unsafe.As<TState>(state!), new Vec2((float)v0, (float)v1));
            public static void InvokeVec3(object fn, object? state, double v0, double v1, double v2, double v3)
                => Unsafe.As<Action<TState, Vec3>>(fn)(Unsafe.As<TState>(state!), new Vec3((float)v0, (float)v1, (float)v2));
            public static void InvokeVec4(object fn, object? state, double v0, double v1, double v2, double v3)
                => Unsafe.As<Action<TState, Vec4>>(fn)(Unsafe.As<TState>(state!), new Vec4((float)v0, (float)v1, (float)v2, (float)v3));
            public static void InvokeColor(object fn, object? state, double v0, double v1, double v2, double v3)
                => Unsafe.As<Action<TState, Color>>(fn)(Unsafe.As<TState>(state!), new Color((float)v0, (float)v1, (float)v2, (float)v3));
        }

        private static readonly List<WorldState> Worlds = new();
        private static WorldState? _lastWorld;
        private static bool _dispatchRegistered;

        private static int NextPowerOfTwo(int v)
        {
            int p = 16;
            while (p < v && p < (1 << 29)) p <<= 1;
            return p;
        }

        private static void EnsureDispatchRegistered()
        {
            if (_dispatchRegistered) return;
            _dispatchRegistered = true;
            Engine.Api->tween_set_dispatch(&DispatchEvents);
            Engine.Api->tween_stage_set_dispatch(&DispatchStageEvents, &DispatchManagedValues);
        }

        private static WorldState? FindWorldState(JageWorld* sw)
        {
            var last = _lastWorld;
            if (last != null && last.WorldPtr == sw) return last;
            for (int i = 0; i < Worlds.Count; ++i)
            {
                if (Worlds[i].WorldPtr == sw)
                {
                    _lastWorld = Worlds[i];
                    return Worlds[i];
                }
            }
            return null;
        }

        [MethodImpl(MethodImplOptions.AggressiveInlining)]
        private static WorldState EnsureWorldState(World world)
        {
            JageWorld* sw = world.Checked;
            var last = _lastWorld;
            if (sw != null && last != null && last.WorldPtr == sw) return last;
            return EnsureWorldStateSlow(world);
        }

        [MethodImpl(MethodImplOptions.NoInlining)]
        private static WorldState EnsureWorldStateSlow(World world)
        {
            JageWorld* sw = world.Checked;
            var existing = FindWorldState(sw);
            if (existing != null) return existing;
            EnsureDispatchRegistered();
            JageTweenQueue* q = Engine.Api->tween_queue(world.Checked);
            var ws = new WorldState(world, sw, q, DefaultWatcherCapacity);
            Worlds.Add(ws);
            _lastWorld = ws;
            return ws;
        }

        private static JageTweenStageQueue* EnsureStageQueue(WorldState ws, World world)
        {
            if (ws.StageQueue == null) ws.StageQueue = Engine.Api->tween_stage_queue(world.Checked);
            return ws.StageQueue;
        }

        internal static JageTweenQueue* Queue(World world) => EnsureWorldState(world).Queue;
        internal static JageTweenStageQueue* StageQueue(World world) => EnsureStageQueue(EnsureWorldState(world), world);

        [MethodImpl(MethodImplOptions.AggressiveInlining)]
        private static bool MatchesWorld(WorldState ws, Tween h) =>
            h.WorldSlot == 0 || (h.WorldSlot == ws.WorldSlot && h.WorldEpoch == ws.WorldEpoch);

        [MethodImpl(MethodImplOptions.NoInlining)]
        private static void ReportWrongWorld() => Log.Error("tween", "a tween handle belongs to another world");

        internal static bool CheckWorld(World world, Tween h)
        {
            if (h.Serial == 0) return false;
            var ws = EnsureWorldState(world);
            if (!MatchesWorld(ws, h))
            {
                ReportWrongWorld();
                return false;
            }
            return true;
        }

        [MethodImpl(MethodImplOptions.AggressiveInlining)]
        internal static bool TryResolvePending(World world, Tween h, out JageTweenRecord* record, out bool wrongWorld)
        {
            record = null;
            wrongWorld = false;
            if (h.Serial == 0) return false;
            var ws = EnsureWorldState(world);
            if (!MatchesWorld(ws, h))
            {
                wrongWorld = true;
                ReportWrongWorld();
                return false;
            }
            var q = ws.Queue;
            if (q == null || q->count == 0 || q->first_serial == 0) return false;
            uint idx = unchecked(h.Serial - q->first_serial);
            if (idx < q->count && q->records[idx].serial == h.Serial && q->records[idx].op != OpCancelled)
            {
                record = &q->records[idx];
                return true;
            }
            return false;
        }

        [MethodImpl(MethodImplOptions.AggressiveInlining)]
        internal static bool TryResolvePendingStage(World world, Tween h, out JageTweenStageRecord* record, out bool wrongWorld)
        {
            record = null;
            wrongWorld = false;
            if (h.Serial == 0) return false;
            var ws = EnsureWorldState(world);
            if (!MatchesWorld(ws, h))
            {
                wrongWorld = true;
                ReportWrongWorld();
                return false;
            }
            var q = ws.StageQueue;
            if (q == null || q->count == 0) return false;
            if (q->first_serial != 0)
            {
                uint idx = unchecked(h.Serial - q->first_serial);
                if (idx < q->count && q->records[idx].serial == h.Serial)
                {
                    record = &q->records[idx];
                    return true;
                }
            }
            for (int i = (int)q->count - 1; i >= 0; --i)
            {
                if (q->records[i].serial == h.Serial)
                {
                    record = &q->records[i];
                    return true;
                }
            }
            return false;
        }

        internal static int QueryState(World world, Tween h, out long loops, out ulong frac, out int totalLoops, out uint flags, out double elapsed)
        {
            loops = 0; frac = 0; totalLoops = 0; flags = 0; elapsed = 0.0;
            if (h.Serial == 0) return StateGone;
            if (!CheckWorld(world, h)) return StateGone;
            var nh = h.ToNative();
            long l = 0; ulong f = 0; int tl = 0; uint fl = 0; double el = 0.0;
            if (h.IsStage)
            {
                int ok = Engine.Api->tween_stage_state(world.Checked, &nh, &l, &f);
                loops = l; frac = f;
                return ok != 0 ? StateRunning : StateGone;
            }
            int st = Engine.Api->tween_state(world.Checked, &nh, &l, &f, &tl, &fl, &el);
            loops = l; frac = f; totalLoops = tl; flags = fl; elapsed = el;
            return st;
        }

        [MethodImpl(MethodImplOptions.AggressiveInlining)]
        private static void RecordRecentEnd(WorldState ws, ulong owner, uint serial, byte lane, TweenEnd end)
        {
            ws.LastEndOwner = owner;
            ws.LastEndSerial = serial;
            ws.LastEndLane = lane;
            ws.LastEndResult = end;
            uint idx = ws.RecentEndHead & (RecentEndCapacity - 1);
            ws.RecentEnds[idx] = new RecentEnd { Owner = owner, Serial = serial, Lane = lane, End = end };
            ws.RecentEndHead++;
        }

        private static bool LanesMatch(byte storedLane, byte queryLane) =>
            storedLane == queryLane || (queryLane == LaneField && storedLane == LaneStage);

        private static bool TryLookupRecentEnd(WorldState ws, ulong owner, uint serial, byte lane, out TweenEnd end)
        {
            if (ws.LastEndSerial == serial && ws.LastEndOwner == owner && LanesMatch(ws.LastEndLane, lane))
            {
                end = ws.LastEndResult;
                return true;
            }
            uint n = Math.Min(ws.RecentEndHead, (uint)RecentEndCapacity);
            for (uint i = 0; i < n; ++i)
            {
                uint idx = (ws.RecentEndHead - 1u - i) & (RecentEndCapacity - 1);
                ref readonly var r = ref ws.RecentEnds[idx];
                if (r.Serial == serial && r.Owner == owner && LanesMatch(r.Lane, lane))
                {
                    end = r.End;
                    return true;
                }
            }
            end = TweenEnd.Killed;
            return false;
        }

        [MethodImpl(MethodImplOptions.AggressiveInlining)]
        internal static TweenEnd ResolveAwaitEnd(World world, Tween h)
        {
            var ws = EnsureWorldState(world);
            if (ws.LastEndSerial == h.Serial && ws.LastEndOwner == h.OwnerId && LanesMatch(ws.LastEndLane, h.Lane) && MatchesWorld(ws, h))
                return ws.LastEndResult;
            return ResolveAwaitEndSlow(ws, world, h);
        }

        [MethodImpl(MethodImplOptions.NoInlining)]
        private static TweenEnd ResolveAwaitEndSlow(WorldState ws, World world, Tween h)
        {
            if (!MatchesWorld(ws, h))
            {
                ReportWrongWorld();
                return TweenEnd.Killed;
            }
            if (TryLookupRecentEnd(ws, h.OwnerId, h.Serial, h.Lane, out TweenEnd cached)) return cached;
            var nh = h.ToNative();
            int st = Engine.Api->tween_state(world.Checked, &nh, null, null, null, null, null);
            return st == StateCompleted ? TweenEnd.Completed : TweenEnd.Killed;
        }

        internal static TweenEnd ResolveWaitEnd(World world, Tween h)
        {
            var ws = EnsureWorldState(world);
            if (!MatchesWorld(ws, h))
            {
                ReportWrongWorld();
                return TweenEnd.Killed;
            }
            if (TryLookupRecentEnd(ws, h.OwnerId, h.Serial, h.Lane, out TweenEnd cached)) return cached;
            var nh = h.ToNative();
            int st = Engine.Api->tween_state(world.Checked, &nh, null, null, null, null, null);
            return st == StateKilled || st == StateGone ? TweenEnd.Killed : TweenEnd.Completed;
        }

        internal static void Attach() => EnsureDispatchRegistered();

        internal static void ForgetWorld(World world) => ForgetWorld(world.Handle);

        internal static void ForgetWorld(JageWorld* sw)
        {
            for (int i = 0; i < Worlds.Count; ++i)
            {
                if (Worlds[i].WorldPtr != sw) continue;
                var ws = Worlds[i];
                for (int n = 0; n < ws.AwaitUsedCount; ++n)
                {
                    if (ws.AwaitNodes[n].Active) ws.AwaitNodes[n].Registration.Dispose();
                }
                if (_lastWorld == ws) _lastWorld = null;
                Worlds.RemoveAt(i);
                return;
            }
        }

        internal static void ResetAll()
        {
            for (int i = 0; i < Worlds.Count; ++i)
            {
                var ws = Worlds[i];
                for (int n = 0; n < ws.AwaitUsedCount; ++n)
                    if (ws.AwaitNodes[n].Active) ws.AwaitNodes[n].Registration.Dispose();
            }
            Worlds.Clear();
            _lastWorld = null;
            _dispatchRegistered = false;
        }

        [MethodImpl(MethodImplOptions.AggressiveInlining)]
        internal static bool RefuseIfChunkSystem()
        {
            if (!Dispatch.InChunkSystem) return false;
            RefuseChunkSystemSlow();
            return true;
        }

        [MethodImpl(MethodImplOptions.NoInlining)]
        private static void RefuseChunkSystemSlow() =>
            Log.Error("tween", "main-thread tween queue and callbacks cannot be called from an IChunkSystem; use the SystemContext or Commands overload");

        /// <summary>Starts on an explicit World (zero ABI crossings: appends into the pinned native queue).</summary>
        [MethodImpl(MethodImplOptions.AggressiveInlining)]
        public static Tween Move(World world, Entity entity, Vec3 to, float duration)
            => EnqueueTransform(world, entity.Id, OpMove, LanePosition, to.x, to.y, to.z, 0, duration);

        [MethodImpl(MethodImplOptions.AggressiveInlining)]
        public static Tween Scale(World world, Entity entity, Vec3 to, float duration)
            => EnqueueTransform(world, entity.Id, OpScale, LaneScale, to.x, to.y, to.z, 0, duration);

        [MethodImpl(MethodImplOptions.AggressiveInlining)]
        public static Tween Rotate(World world, Entity entity, Quat to, float duration)
            => EnqueueTransform(world, entity.Id, OpRotate, LaneRotation, to.x, to.y, to.z, to.w, duration);

        [MethodImpl(MethodImplOptions.AggressiveInlining)]
        public static Tween RotateEuler(World world, Entity entity, Vec3 degrees, float duration)
            => EnqueueTransform(world, entity.Id, OpRotateEuler, LaneRotation, degrees.x, degrees.y, degrees.z, 0, duration);

        public static Tween Field<T>(World world, Entity entity, FieldRef<T> field, T to, float duration) where T : unmanaged
        {
            if (!PackFieldValue(field, in to, out double v0, out double v1, out double v2, out double v3))
                return default;
            return Enqueue(world, entity.Id, OpField, LaneField, v0, v1, v2, v3, duration,
                field.Type, field.Offset, (byte)field.Kind, field.Components);
        }

        /// <summary>Standalone delayed call (stored in world TweenDelays on the settings entity; hashed, snapshotted and rolled back).</summary>
        public static Tween Delay(float seconds) => Delay(World.Default, seconds);
        public static Tween Delay(World world, float seconds)
            => Enqueue(world, 0, OpDelay, LaneDelay, 0, 0, 0, 0, seconds, 0, 0, 0, 0);

        public static Tween Delay(float seconds, [CalledPerEvent] Action onComplete) => Delay(World.Default, seconds).OnComplete(World.Default, onComplete);
        public static Tween Delay(World world, float seconds, [CalledPerEvent] Action onComplete) => Delay(world, seconds).OnComplete(world, onComplete);
        public static Tween Delay<TState>(float seconds, TState state, [CalledPerEvent] Action<TState> onComplete) where TState : class
            => Delay(World.Default, seconds).OnComplete(World.Default, state, onComplete);
        public static Tween Delay<TState>(World world, float seconds, TState state, [CalledPerEvent] Action<TState> onComplete) where TState : class
            => Delay(world, seconds).OnComplete(world, state, onComplete);

        /// <summary>Command-scope starts for IChunkSystem workers.</summary>
        public static Tween Move(Commands cmd, World world, Entity entity, Vec3 to, float duration, Ease ease = Ease.OutQuad,
            float delay = 0f, int loops = 1, Loop loop = Loop.Restart, bool relative = false, bool from = false,
            bool bySpeed = false, bool snap = false, double timeScale = 1.0, uint tag = 0, ushort group = 0)
            => EnqueueCommands(cmd, world, entity.Id, OpMove, to.x, to.y, to.z, 0, duration, ease, delay, loops, loop, relative, from, bySpeed, snap, timeScale, tag, group, 0, 0, 0, 0);

        public static Tween Scale(Commands cmd, World world, Entity entity, Vec3 to, float duration, Ease ease = Ease.OutQuad,
            float delay = 0f, int loops = 1, Loop loop = Loop.Restart, bool relative = false, bool from = false,
            bool bySpeed = false, bool snap = false, double timeScale = 1.0, uint tag = 0, ushort group = 0)
            => EnqueueCommands(cmd, world, entity.Id, OpScale, to.x, to.y, to.z, 0, duration, ease, delay, loops, loop, relative, from, bySpeed, snap, timeScale, tag, group, 0, 0, 0, 0);

        public static Tween Rotate(Commands cmd, World world, Entity entity, Quat to, float duration, Ease ease = Ease.OutQuad,
            float delay = 0f, int loops = 1, Loop loop = Loop.Restart, bool relative = false, bool from = false,
            bool bySpeed = false, bool snap = false, double timeScale = 1.0, uint tag = 0, ushort group = 0)
            => EnqueueCommands(cmd, world, entity.Id, OpRotate, to.x, to.y, to.z, to.w, duration, ease, delay, loops, loop, relative, from, bySpeed, snap, timeScale, tag, group, 0, 0, 0, 0);

        public static Tween RotateEuler(Commands cmd, World world, Entity entity, Vec3 degrees, float duration, Ease ease = Ease.OutQuad,
            float delay = 0f, int loops = 1, Loop loop = Loop.Restart, bool relative = false, bool from = false,
            bool bySpeed = false, bool snap = false, double timeScale = 1.0, uint tag = 0, ushort group = 0)
            => EnqueueCommands(cmd, world, entity.Id, OpRotateEuler, degrees.x, degrees.y, degrees.z, 0, duration, ease, delay, loops, loop, relative, from, bySpeed, snap, timeScale, tag, group, 0, 0, 0, 0);

        public static Tween Field<T>(Commands cmd, World world, Entity entity, FieldRef<T> field, T to, float duration, Ease ease = Ease.OutQuad,
            float delay = 0f, int loops = 1, Loop loop = Loop.Restart, bool relative = false, bool from = false,
            bool bySpeed = false, bool snap = false, double timeScale = 1.0, uint tag = 0, ushort group = 0) where T : unmanaged
        {
            if (!PackFieldValue(field, in to, out double v0, out double v1, out double v2, out double v3))
                return default;
            return EnqueueCommands(cmd, world, entity.Id, OpField, v0, v1, v2, v3, duration, ease, delay, loops, loop, relative, from, bySpeed, snap, timeScale, tag, group,
                field.Type, field.Offset, (byte)field.Kind, field.Components);
        }

        private static Tween EnqueueCommands(Commands cmd, World world, ulong entity, byte op,
            double v0, double v1, double v2, double v3, float duration, Ease ease, float delay, int loops, Loop loop,
            bool relative, bool from, bool bySpeed, bool snap, double timeScale, uint tag, ushort group,
            ulong fieldType, uint fieldOffset, byte fieldKind, byte fieldComponents)
        {
            byte flags = (byte)((relative ? FlagRelative : 0) | (from ? FlagFrom : 0) | (bySpeed ? FlagBySpeed : 0) | (snap ? FlagSnap : 0));
            var rec = new JageTweenRecord
            {
                entity = entity,
                field_type = fieldType,
                to0 = v0,
                to1 = v1,
                to2 = v2,
                to3 = v3,
                duration = duration,
                delay = delay,
                rate = timeScale,
                serial = 0,
                tag = tag,
                field_offset = fieldOffset,
                loops = loops,
                ease = (ushort)ease,
                group = group,
                op = op,
                loop = (byte)loop,
                flags = flags,
                field_kind = fieldKind,
                field_components = fieldComponents,
            };
            JageTweenHandle h = default;
            if (Engine.Api->tween_start_commands(cmd.Handle, world.Checked, &rec, &h) == 0) return default;
            return new Tween(h.owner, h.serial, h.lane, h.world_epoch, h.world_slot);
        }

        /// <summary>Command-scope controls safe from IChunkSystem workers.</summary>
        public static void Pause(Commands cmd, Tween handle) => ControlCommands(cmd, handle, CtrlPause, 0);
        public static void Resume(Commands cmd, Tween handle) => ControlCommands(cmd, handle, CtrlResume, 0);
        public static void Rewind(Commands cmd, Tween handle) => ControlCommands(cmd, handle, CtrlRewind, 0);
        public static void Restart(Commands cmd, Tween handle) => ControlCommands(cmd, handle, CtrlRestart, 0);
        public static void Complete(Commands cmd, Tween handle) => ControlCommands(cmd, handle, CtrlComplete, 0);
        public static void Kill(Commands cmd, Tween handle) => ControlCommands(cmd, handle, CtrlKill, 0);
        public static void Seek(Commands cmd, Tween handle, double seconds) => ControlCommands(cmd, handle, CtrlSeek, seconds);
        public static void SetTimeScale(Commands cmd, Tween handle, double scale) => ControlCommands(cmd, handle, CtrlRate, scale);

        public static void Pause(Commands cmd, Entity entity) => Engine.Api->tween_control_all_commands(cmd.Handle, FilterEntity, entity.Id, CtrlPause, 0);
        public static void Resume(Commands cmd, Entity entity) => Engine.Api->tween_control_all_commands(cmd.Handle, FilterEntity, entity.Id, CtrlResume, 0);
        public static void Complete(Commands cmd, Entity entity) => Engine.Api->tween_control_all_commands(cmd.Handle, FilterEntity, entity.Id, CtrlComplete, 0);
        public static void Kill(Commands cmd, Entity entity) => Engine.Api->tween_control_all_commands(cmd.Handle, FilterEntity, entity.Id, CtrlKill, 0);

        public static void PauseTag(Commands cmd, uint tag) => Engine.Api->tween_control_all_commands(cmd.Handle, FilterTag, tag, CtrlPause, 0);
        public static void ResumeTag(Commands cmd, uint tag) => Engine.Api->tween_control_all_commands(cmd.Handle, FilterTag, tag, CtrlResume, 0);
        public static void CompleteTag(Commands cmd, uint tag) => Engine.Api->tween_control_all_commands(cmd.Handle, FilterTag, tag, CtrlComplete, 0);
        public static void KillTag(Commands cmd, uint tag) => Engine.Api->tween_control_all_commands(cmd.Handle, FilterTag, tag, CtrlKill, 0);

        public static void PauseGroup(Commands cmd, ushort group) => Engine.Api->tween_control_all_commands(cmd.Handle, FilterGroup, group, CtrlPause, 0);
        public static void ResumeGroup(Commands cmd, ushort group) => Engine.Api->tween_control_all_commands(cmd.Handle, FilterGroup, group, CtrlResume, 0);
        public static void CompleteGroup(Commands cmd, ushort group) => Engine.Api->tween_control_all_commands(cmd.Handle, FilterGroup, group, CtrlComplete, 0);
        public static void KillGroup(Commands cmd, ushort group) => Engine.Api->tween_control_all_commands(cmd.Handle, FilterGroup, group, CtrlKill, 0);

        public static void PauseAll(Commands cmd) => Engine.Api->tween_control_all_commands(cmd.Handle, FilterAll, 0, CtrlPause, 0);
        public static void ResumeAll(Commands cmd) => Engine.Api->tween_control_all_commands(cmd.Handle, FilterAll, 0, CtrlResume, 0);
        public static void CompleteAll(Commands cmd) => Engine.Api->tween_control_all_commands(cmd.Handle, FilterAll, 0, CtrlComplete, 0);
        public static void KillAll(Commands cmd) => Engine.Api->tween_control_all_commands(cmd.Handle, FilterAll, 0, CtrlKill, 0);

        private static void ControlCommands(Commands cmd, Tween handle, uint op, double arg)
        {
            if (handle.Serial == 0) return;
            var h = handle.ToNative();
            Engine.Api->tween_control_commands(cmd.Handle, &h, op, arg);
        }

        [MethodImpl(MethodImplOptions.NoInlining)]
        private static void DrainOnFull(World world, JageTweenQueue* q)
        {
            Engine.Api->tween_drain(world.Checked);
            if (q->next_serial == 0xFFFFFFFFu || q->next_serial == 0) q->next_serial = 0x80000000u;
        }

        [MethodImpl(MethodImplOptions.AggressiveInlining)]
        private static Tween EnqueueTransform(World world, ulong entity, byte op, byte lane,
            double v0, double v1, double v2, double v3, float duration)
        {
            if (RefuseIfChunkSystem()) return default;
            var ws = EnsureWorldState(world);
            JageTweenQueue* q = ws.Queue;
            if (q == null) return default;
            uint idx = q->count;
            uint serial = q->next_serial;
            if (idx >= q->capacity || serial == 0xFFFFFFFFu)
            {
                DrainOnFull(world, q);
                idx = q->count;
                serial = q->next_serial;
            }
            q->next_serial = serial + 1u;
            q->count = idx + 1u;
            if (idx == 0) q->first_serial = serial;
            JageTweenRecord* r = &q->records[idx];
            r->entity = entity;
            r->to0 = v0;
            r->to1 = v1;
            r->to2 = v2;
            r->to3 = v3;
            r->duration = duration;
            r->delay = 0;
            r->rate = 1.0;
            r->serial = serial;
            r->tag = 0;
            r->loops = 1;
            r->ease = (ushort)Ease.OutQuad;
            r->group = 0;
            r->op = op;
            r->loop = (byte)Loop.Restart;
            r->flags = 0;
            return new Tween(entity, serial, lane, ws.WorldEpoch, ws.WorldSlot);
        }

        [MethodImpl(MethodImplOptions.AggressiveInlining)]
        private static Tween Enqueue(World world, ulong entity, byte op, byte lane,
            double v0, double v1, double v2, double v3, float duration,
            ulong fieldType, uint fieldOffset, byte fieldKind, byte fieldComponents)
        {
            if (RefuseIfChunkSystem()) return default;
            var ws = EnsureWorldState(world);
            JageTweenQueue* q = ws.Queue;
            if (q == null) return default;
            if (q->count >= q->capacity || q->next_serial == 0xBFFFFFFFu)
                DrainOnFull(world, q);
            uint serial = q->next_serial++;
            uint idx = q->count++;
            if (idx == 0) q->first_serial = serial;
            JageTweenRecord* r = &q->records[idx];
            r->entity = entity;
            r->field_type = fieldType;
            r->to0 = v0;
            r->to1 = v1;
            r->to2 = v2;
            r->to3 = v3;
            r->duration = duration;
            r->delay = 0;
            r->rate = 1.0;
            r->serial = serial;
            r->tag = 0;
            r->field_offset = fieldOffset;
            r->loops = 1;
            r->ease = (ushort)Ease.OutQuad;
            r->group = 0;
            r->op = op;
            r->loop = (byte)Loop.Restart;
            r->flags = 0;
            r->field_kind = fieldKind;
            r->field_components = fieldComponents;
            r->pad0 = 0;
            r->pad1 = 0;
            r->pad2 = 0;
            return new Tween(entity, serial, lane, ws.WorldEpoch, ws.WorldSlot);
        }

        private static ulong HashUtf8Fnv1a64(string? text)
        {
            if (string.IsNullOrEmpty(text)) return 0;
            const ulong offsetBasis = 14695981039346656037UL;
            const ulong prime = 1099511628211UL;
            int byteCount = Encoding.UTF8.GetByteCount(text);
            if (byteCount <= 256)
            {
                Span<byte> buf = stackalloc byte[byteCount];
                Encoding.UTF8.GetBytes(text, buf);
                ulong h = offsetBasis;
                for (int i = 0; i < buf.Length; ++i)
                {
                    h ^= buf[i];
                    h *= prime;
                }
                return h;
            }
            byte[] heap = Encoding.UTF8.GetBytes(text);
            ulong hh = offsetBasis;
            for (int i = 0; i < heap.Length; ++i)
            {
                hh ^= heap[i];
                hh *= prime;
            }
            return hh;
        }

        private static JageTweenStageRecord* AllocStageRecord(World world, ulong target, byte writer, float duration, string? propName, out uint serial, out WorldState ws, uint preferredSerial = 0)
        {
            if (RefuseIfChunkSystem())
            {
                serial = 0;
                ws = null!;
                return null;
            }
            ws = EnsureWorldState(world);
            var q = EnsureStageQueue(ws, world);
            int nameBytes = string.IsNullOrEmpty(propName) ? 0 : Encoding.UTF8.GetByteCount(propName);
            if (q->count >= q->capacity || q->name_bytes + (uint)nameBytes > q->name_capacity || q->next_serial == 0xFFFFFFFFu)
            {
                Engine.Api->tween_stage_drain(world.Checked);
                if (q->next_serial < 0xC0000000u || q->next_serial == 0xFFFFFFFFu) q->next_serial = 0xC0000000u;
            }
            uint i = q->count;
            uint s = preferredSerial != 0 ? preferredSerial : q->next_serial++;
            if (preferredSerial == 0 && q->next_serial < 0xC0000000u) q->next_serial = 0xC0000000u;
            if (i == 0) q->first_serial = s;
            var r = q->records + i;
            r->target = target;
            r->field_type = 0;
            r->from0 = 0; r->from1 = 0; r->from2 = 0; r->from3 = 0;
            r->to0 = 0; r->to1 = 0; r->to2 = 0; r->to3 = 0;
            r->duration = duration;
            r->delay = 0;
            r->rate = 1.0;
            r->serial = s;
            r->tag = 0;
            r->field_offset = 0;
            r->loops = 1;
            r->prop_offset = 0;
            r->ease = (ushort)Ease.OutQuad;
            r->group = 0;
            r->prop_len = 0;
            r->writer = writer;
            r->point = (byte)TweenPoint.Frame;
            r->loop = (byte)Loop.Restart;
            r->flags = 0;
            r->field_kind = (byte)Kind.F32;
            r->field_components = 1;
            r->prop_kind = PropFloat;
            r->has_from = 0;
            r->pad0 = 0; r->pad1 = 0;
            if (nameBytes > 0 && nameBytes <= ushort.MaxValue && q->name_bytes + (uint)nameBytes <= q->name_capacity)
            {
                r->prop_offset = q->name_bytes;
                int written = Encoding.UTF8.GetBytes(propName!, new Span<byte>(q->names + q->name_bytes, nameBytes));
                r->prop_len = (ushort)written;
                q->name_bytes += (uint)written;
            }
            q->count = i + 1;
            serial = s;
            return r;
        }

        internal static void PromoteFieldToStage(World world, in JageTweenRecord sim, TweenPoint point)
        {
            var r = AllocStageRecord(world, sim.entity, WriterEntityField, (float)sim.duration, null, out _, out var ws, sim.serial);
            if (r == null) return;
            r->field_type = sim.field_type;
            r->field_offset = sim.field_offset;
            r->field_kind = sim.field_kind;
            r->field_components = sim.field_components;
            r->to0 = sim.to0; r->to1 = sim.to1; r->to2 = sim.to2; r->to3 = sim.to3;
            r->duration = sim.duration;
            r->delay = sim.delay;
            r->rate = sim.rate;
            r->tag = sim.tag;
            r->loops = sim.loops;
            r->ease = sim.ease;
            r->group = sim.group;
            r->loop = sim.loop;
            r->flags = (byte)(sim.flags & ~FlagWatched);
            r->point = (byte)point;
            int wSlot = FindWatcher(ws, sim.entity, sim.serial, out _, out _);
            if (wSlot >= 0 && !ws.Slots[wSlot].IsStage)
            {
                ws.Slots[wSlot].IsStage = true;
                ws.ActiveCount--;
                ws.StageActiveCount++;
                if (ws.Queue != null) ws.Queue->watched = (uint)ws.ActiveCount;
                EnsureStageQueue(ws, world)->watched = (uint)ws.StageActiveCount;
            }
        }

        /// <summary>Presentation-tier managed setter starts.</summary>
        public static Tween Value<TState>(World world, TState state, [CalledPerFrame] Action<TState, float> setter, float from, float to, float duration) where TState : class
        {
            var r = AllocStageRecord(world, 0, WriterManagedSetter, duration, null, out uint serial, out var ws);
            if (r == null) return default;
            r->field_kind = (byte)Kind.F32; r->field_components = 1;
            r->from0 = from; r->to0 = to; r->has_from = 1;
            var h = new Tween(0, serial, LaneStage, ws.WorldEpoch, ws.WorldSlot);
            RegisterSetter(world, h, state, setter, &SetterTrampoline<TState>.InvokeFloat);
            return h;
        }

        public static Tween Value<TState>(World world, TState state, [CalledPerFrame] Action<TState, double> setter, double from, double to, float duration) where TState : class
        {
            var r = AllocStageRecord(world, 0, WriterManagedSetter, duration, null, out uint serial, out var ws);
            if (r == null) return default;
            r->field_kind = (byte)Kind.F64; r->field_components = 1;
            r->from0 = from; r->to0 = to; r->has_from = 1;
            var h = new Tween(0, serial, LaneStage, ws.WorldEpoch, ws.WorldSlot);
            RegisterSetter(world, h, state, setter, &SetterTrampoline<TState>.InvokeDouble);
            return h;
        }

        public static Tween Value<TState>(World world, TState state, [CalledPerFrame] Action<TState, Vec2> setter, Vec2 from, Vec2 to, float duration) where TState : class
        {
            var r = AllocStageRecord(world, 0, WriterManagedSetter, duration, null, out uint serial, out var ws);
            if (r == null) return default;
            r->field_kind = (byte)Kind.Vec2; r->field_components = 2;
            r->from0 = from.x; r->from1 = from.y; r->to0 = to.x; r->to1 = to.y; r->has_from = 1;
            var h = new Tween(0, serial, LaneStage, ws.WorldEpoch, ws.WorldSlot);
            RegisterSetter(world, h, state, setter, &SetterTrampoline<TState>.InvokeVec2);
            return h;
        }

        public static Tween Value<TState>(World world, TState state, [CalledPerFrame] Action<TState, Vec3> setter, Vec3 from, Vec3 to, float duration) where TState : class
        {
            var r = AllocStageRecord(world, 0, WriterManagedSetter, duration, null, out uint serial, out var ws);
            if (r == null) return default;
            r->field_kind = (byte)Kind.Vec3; r->field_components = 3;
            r->from0 = from.x; r->from1 = from.y; r->from2 = from.z; r->to0 = to.x; r->to1 = to.y; r->to2 = to.z; r->has_from = 1;
            var h = new Tween(0, serial, LaneStage, ws.WorldEpoch, ws.WorldSlot);
            RegisterSetter(world, h, state, setter, &SetterTrampoline<TState>.InvokeVec3);
            return h;
        }

        public static Tween Value<TState>(World world, TState state, [CalledPerFrame] Action<TState, Vec4> setter, Vec4 from, Vec4 to, float duration) where TState : class
        {
            var r = AllocStageRecord(world, 0, WriterManagedSetter, duration, null, out uint serial, out var ws);
            if (r == null) return default;
            r->field_kind = (byte)Kind.Vec4; r->field_components = 4;
            r->from0 = from.x; r->from1 = from.y; r->from2 = from.z; r->from3 = from.w;
            r->to0 = to.x; r->to1 = to.y; r->to2 = to.z; r->to3 = to.w; r->has_from = 1;
            var h = new Tween(0, serial, LaneStage, ws.WorldEpoch, ws.WorldSlot);
            RegisterSetter(world, h, state, setter, &SetterTrampoline<TState>.InvokeVec4);
            return h;
        }

        public static Tween Value<TState>(World world, TState state, [CalledPerFrame] Action<TState, Color> setter, Color from, Color to, float duration) where TState : class
        {
            var r = AllocStageRecord(world, 0, WriterManagedSetter, duration, null, out uint serial, out var ws);
            if (r == null) return default;
            r->field_kind = (byte)Kind.Color; r->field_components = 4;
            r->from0 = from.r; r->from1 = from.g; r->from2 = from.b; r->from3 = from.a;
            r->to0 = to.r; r->to1 = to.g; r->to2 = to.b; r->to3 = to.a; r->has_from = 1;
            var h = new Tween(0, serial, LaneStage, ws.WorldEpoch, ws.WorldSlot);
            RegisterSetter(world, h, state, setter, &SetterTrampoline<TState>.InvokeColor);
            return h;
        }

        /// <summary>Presentation-tier PropertyBlock, RuntimeMaterial and Audio starts.</summary>
        public static Tween PropertyBlockFloat(World world, Entity entity, string property, float to, float duration)
        {
            var r = AllocStageRecord(world, entity.Id, WriterPropertyBlock, duration, property, out uint serial, out var ws);
            if (r == null) return default;
            r->prop_kind = PropFloat; r->to0 = to;
            return new Tween(entity.Id, serial, LaneStage, ws.WorldEpoch, ws.WorldSlot);
        }

        public static Tween PropertyBlockFloat(World world, Entity entity, string property, float from, float to, float duration)
        {
            var r = AllocStageRecord(world, entity.Id, WriterPropertyBlock, duration, property, out uint serial, out var ws);
            if (r == null) return default;
            r->prop_kind = PropFloat; r->from0 = from; r->to0 = to; r->has_from = 1;
            return new Tween(entity.Id, serial, LaneStage, ws.WorldEpoch, ws.WorldSlot);
        }

        public static Tween PropertyBlockColor(World world, Entity entity, string property, Color to, float duration)
        {
            var r = AllocStageRecord(world, entity.Id, WriterPropertyBlock, duration, property, out uint serial, out var ws);
            if (r == null) return default;
            r->prop_kind = PropColor; r->field_kind = (byte)Kind.Color; r->field_components = 4;
            r->to0 = to.r; r->to1 = to.g; r->to2 = to.b; r->to3 = to.a;
            return new Tween(entity.Id, serial, LaneStage, ws.WorldEpoch, ws.WorldSlot);
        }

        public static Tween PropertyBlockColor(World world, Entity entity, string property, Color from, Color to, float duration)
        {
            var r = AllocStageRecord(world, entity.Id, WriterPropertyBlock, duration, property, out uint serial, out var ws);
            if (r == null) return default;
            r->prop_kind = PropColor; r->field_kind = (byte)Kind.Color; r->field_components = 4;
            r->from0 = from.r; r->from1 = from.g; r->from2 = from.b; r->from3 = from.a;
            r->to0 = to.r; r->to1 = to.g; r->to2 = to.b; r->to3 = to.a; r->has_from = 1;
            return new Tween(entity.Id, serial, LaneStage, ws.WorldEpoch, ws.WorldSlot);
        }

        public static Tween PropertyBlockVector(World world, Entity entity, string property, Vec4 to, float duration)
        {
            var r = AllocStageRecord(world, entity.Id, WriterPropertyBlock, duration, property, out uint serial, out var ws);
            if (r == null) return default;
            r->prop_kind = PropVector; r->field_kind = (byte)Kind.Vec4; r->field_components = 4;
            r->to0 = to.x; r->to1 = to.y; r->to2 = to.z; r->to3 = to.w;
            return new Tween(entity.Id, serial, LaneStage, ws.WorldEpoch, ws.WorldSlot);
        }

        public static Tween PropertyBlockVector(World world, Entity entity, string property, Vec4 from, Vec4 to, float duration)
        {
            var r = AllocStageRecord(world, entity.Id, WriterPropertyBlock, duration, property, out uint serial, out var ws);
            if (r == null) return default;
            r->prop_kind = PropVector; r->field_kind = (byte)Kind.Vec4; r->field_components = 4;
            r->from0 = from.x; r->from1 = from.y; r->from2 = from.z; r->from3 = from.w;
            r->to0 = to.x; r->to1 = to.y; r->to2 = to.z; r->to3 = to.w; r->has_from = 1;
            return new Tween(entity.Id, serial, LaneStage, ws.WorldEpoch, ws.WorldSlot);
        }

        public static Tween MaterialFloat(World world, ulong materialId, string property, float to, float duration)
        {
            var r = AllocStageRecord(world, materialId, WriterRuntimeMaterial, duration, property, out uint serial, out var ws);
            if (r == null) return default;
            r->prop_kind = PropFloat; r->to0 = to;
            return new Tween(materialId, serial, LaneStage, ws.WorldEpoch, ws.WorldSlot);
        }

        public static Tween MaterialFloat(World world, ulong materialId, string property, float from, float to, float duration)
        {
            var r = AllocStageRecord(world, materialId, WriterRuntimeMaterial, duration, property, out uint serial, out var ws);
            if (r == null) return default;
            r->prop_kind = PropFloat; r->from0 = from; r->to0 = to; r->has_from = 1;
            return new Tween(materialId, serial, LaneStage, ws.WorldEpoch, ws.WorldSlot);
        }

        public static Tween MaterialColor(World world, ulong materialId, string property, Color to, float duration)
        {
            var r = AllocStageRecord(world, materialId, WriterRuntimeMaterial, duration, property, out uint serial, out var ws);
            if (r == null) return default;
            r->prop_kind = PropColor; r->field_kind = (byte)Kind.Color; r->field_components = 4;
            r->to0 = to.r; r->to1 = to.g; r->to2 = to.b; r->to3 = to.a;
            return new Tween(materialId, serial, LaneStage, ws.WorldEpoch, ws.WorldSlot);
        }

        public static Tween MaterialColor(World world, ulong materialId, string property, Color from, Color to, float duration)
        {
            var r = AllocStageRecord(world, materialId, WriterRuntimeMaterial, duration, property, out uint serial, out var ws);
            if (r == null) return default;
            r->prop_kind = PropColor; r->field_kind = (byte)Kind.Color; r->field_components = 4;
            r->from0 = from.r; r->from1 = from.g; r->from2 = from.b; r->from3 = from.a;
            r->to0 = to.r; r->to1 = to.g; r->to2 = to.b; r->to3 = to.a; r->has_from = 1;
            return new Tween(materialId, serial, LaneStage, ws.WorldEpoch, ws.WorldSlot);
        }

        public static Tween MaterialVector(World world, ulong materialId, string property, Vec4 to, float duration)
        {
            var r = AllocStageRecord(world, materialId, WriterRuntimeMaterial, duration, property, out uint serial, out var ws);
            if (r == null) return default;
            r->prop_kind = PropVector; r->field_kind = (byte)Kind.Vec4; r->field_components = 4;
            r->to0 = to.x; r->to1 = to.y; r->to2 = to.z; r->to3 = to.w;
            return new Tween(materialId, serial, LaneStage, ws.WorldEpoch, ws.WorldSlot);
        }

        public static Tween MaterialVector(World world, ulong materialId, string property, Vec4 from, Vec4 to, float duration)
        {
            var r = AllocStageRecord(world, materialId, WriterRuntimeMaterial, duration, property, out uint serial, out var ws);
            if (r == null) return default;
            r->prop_kind = PropVector; r->field_kind = (byte)Kind.Vec4; r->field_components = 4;
            r->from0 = from.x; r->from1 = from.y; r->from2 = from.z; r->from3 = from.w;
            r->to0 = to.x; r->to1 = to.y; r->to2 = to.z; r->to3 = to.w; r->has_from = 1;
            return new Tween(materialId, serial, LaneStage, ws.WorldEpoch, ws.WorldSlot);
        }

        public static Tween BusVolume(World world, uint busId, float to, float duration)
        {
            var r = AllocStageRecord(world, busId, WriterAudioBus, duration, null, out uint serial, out var ws);
            if (r == null) return default;
            r->to0 = to;
            return new Tween(busId, serial, LaneStage, ws.WorldEpoch, ws.WorldSlot);
        }

        public static Tween BusVolume(World world, uint busId, float from, float to, float duration)
        {
            var r = AllocStageRecord(world, busId, WriterAudioBus, duration, null, out uint serial, out var ws);
            if (r == null) return default;
            r->from0 = from; r->to0 = to; r->has_from = 1;
            return new Tween(busId, serial, LaneStage, ws.WorldEpoch, ws.WorldSlot);
        }

        public static Tween AudioParameter(World world, string name, float to, float duration)
        {
            ulong target = HashUtf8Fnv1a64(name);
            var r = AllocStageRecord(world, target, WriterAudioParameter, duration, name, out uint serial, out var ws);
            if (r == null) return default;
            r->to0 = to;
            return new Tween(target, serial, LaneStage, ws.WorldEpoch, ws.WorldSlot);
        }

        public static Tween AudioParameter(World world, string name, float from, float to, float duration)
        {
            ulong target = HashUtf8Fnv1a64(name);
            var r = AllocStageRecord(world, target, WriterAudioParameter, duration, name, out uint serial, out var ws);
            if (r == null) return default;
            r->from0 = from; r->to0 = to; r->has_from = 1;
            return new Tween(target, serial, LaneStage, ws.WorldEpoch, ws.WorldSlot);
        }

        private static int ExpectedFieldSize(Kind kind) => kind switch
        {
            Kind.Bool or Kind.I8 or Kind.U8 => 1,
            Kind.I16 or Kind.U16 => 2,
            Kind.I32 or Kind.U32 or Kind.F32 => 4,
            Kind.F64 or Kind.Vec2 => 8,
            Kind.Vec3 => 12,
            Kind.Vec4 or Kind.Quat or Kind.Color => 16,
            _ => 0,
        };

        private static bool PackFieldValue<T>(FieldRef<T> field, in T value, out double v0, out double v1, out double v2, out double v3) where T : unmanaged
        {
            v0 = v1 = v2 = v3 = 0;
            int expected = ExpectedFieldSize(field.Kind);
            int actual = Unsafe.SizeOf<T>();
            if (expected == 0 || actual != expected)
            {
                Log.Error("tween", $"FieldRef<{typeof(T).Name}> size ({actual} B) does not match field kind {field.Kind} ({expected} B)");
                return false;
            }
            ref byte b = ref Unsafe.As<T, byte>(ref Unsafe.AsRef(in value));
            switch (field.Kind)
            {
                case Kind.Bool: v0 = Unsafe.ReadUnaligned<bool>(ref b) ? 1.0 : 0.0; return true;
                case Kind.I8: v0 = Unsafe.ReadUnaligned<sbyte>(ref b); return true;
                case Kind.I16: v0 = Unsafe.ReadUnaligned<short>(ref b); return true;
                case Kind.I32: v0 = Unsafe.ReadUnaligned<int>(ref b); return true;
                case Kind.U8: v0 = Unsafe.ReadUnaligned<byte>(ref b); return true;
                case Kind.U16: v0 = Unsafe.ReadUnaligned<ushort>(ref b); return true;
                case Kind.U32: v0 = Unsafe.ReadUnaligned<uint>(ref b); return true;
                case Kind.F32: v0 = Unsafe.ReadUnaligned<float>(ref b); return true;
                case Kind.F64: v0 = Unsafe.ReadUnaligned<double>(ref b); return true;
                case Kind.Vec2:
                    {
                        var v = Unsafe.ReadUnaligned<Vec2>(ref b);
                        v0 = v.x; v1 = v.y;
                        return true;
                    }
                case Kind.Vec3:
                    {
                        var v = Unsafe.ReadUnaligned<Vec3>(ref b);
                        v0 = v.x; v1 = v.y; v2 = v.z;
                        return true;
                    }
                case Kind.Vec4:
                    {
                        var v = Unsafe.ReadUnaligned<Vec4>(ref b);
                        v0 = v.x; v1 = v.y; v2 = v.z; v3 = v.w;
                        return true;
                    }
                case Kind.Quat:
                    {
                        var v = Unsafe.ReadUnaligned<Quat>(ref b);
                        v0 = v.x; v1 = v.y; v2 = v.z; v3 = v.w;
                        return true;
                    }
                case Kind.Color:
                    {
                        var v = Unsafe.ReadUnaligned<Color>(ref b);
                        v0 = v.r; v1 = v.g; v2 = v.b; v3 = v.a;
                        return true;
                    }
                default:
                    Log.Error("tween", $"field kind {field.Kind} cannot be tweened");
                    return false;
            }
        }

        /// <summary>Manually steps a presentation stage point with scaled and unscaled seconds.</summary>
        public static uint StepStage(TweenPoint point, double scaledSeconds, double unscaledSeconds)
            => StepStage(World.Default, point, scaledSeconds, unscaledSeconds);

        public static uint StepStage(World world, TweenPoint point, double scaledSeconds, double unscaledSeconds)
            => Engine.Api->tween_stage_point(world.Checked, (uint)point, (long)Math.Round(scaledSeconds * 1e9), (long)Math.Round(unscaledSeconds * 1e9));

        internal static void StepFrameFromBehaviours(World world, in SystemContext ctx)
        {
            var ws = FindWorldState(world.Handle);
            if (ws == null || ws.StageQueue == null) return;
            if (ws.StageQueue->count == 0 && ws.StageQueue->active_count == 0) return;
            long realNs = ctx.DeltaTimeNs;
            if (realNs < 0) realNs = 0;
            Engine.Api->tween_stage_frame(world.Checked, ctx.Cycle, realNs);
        }

        public static ulong FrameWrites => FrameWritesIn(World.Default);
        public static ulong FrameWritesIn(World world) => Engine.Api->tween_stage_frame_writes(world.Checked);

        /// <summary>Batch control by entity, tag, group or all tracks (across simulation and stage).</summary>
        public static uint Pause(Entity entity) => ControlAll(World.Default, FilterEntity, entity.Id, CtrlPause);
        public static uint Resume(Entity entity) => ControlAll(World.Default, FilterEntity, entity.Id, CtrlResume);
        public static uint Rewind(Entity entity) => ControlAll(World.Default, FilterEntity, entity.Id, CtrlRewind);
        public static uint Restart(Entity entity) => ControlAll(World.Default, FilterEntity, entity.Id, CtrlRestart);
        public static uint Complete(Entity entity) => ControlAll(World.Default, FilterEntity, entity.Id, CtrlComplete);
        public static uint Kill(Entity entity) => ControlAll(World.Default, FilterEntity, entity.Id, CtrlKill);
        public static uint KillTarget(ulong target) => KillTarget(World.Default, target);
        public static uint KillTarget(World world, ulong target) => Engine.Api->tween_stage_control_all(world.Checked, FilterAnyTarget, target, CtrlKill, 0);
        public static uint KillAudioParameter(string name) => KillAudioParameter(World.Default, name);
        public static uint KillAudioParameter(World world, string name) =>
            string.IsNullOrEmpty(name) ? 0u : Engine.Api->tween_stage_control_all(world.Checked, FilterAudioParameter, HashUtf8Fnv1a64(name), CtrlKill, 0);

        public static uint Pause(World world, Entity entity) => ControlAll(world, FilterEntity, entity.Id, CtrlPause);
        public static uint Resume(World world, Entity entity) => ControlAll(world, FilterEntity, entity.Id, CtrlResume);
        public static uint Rewind(World world, Entity entity) => ControlAll(world, FilterEntity, entity.Id, CtrlRewind);
        public static uint Restart(World world, Entity entity) => ControlAll(world, FilterEntity, entity.Id, CtrlRestart);
        public static uint Complete(World world, Entity entity) => ControlAll(world, FilterEntity, entity.Id, CtrlComplete);
        public static uint Kill(World world, Entity entity) => ControlAll(world, FilterEntity, entity.Id, CtrlKill);

        public static uint PauseTag(uint tag) => ControlAll(World.Default, FilterTag, tag, CtrlPause);
        public static uint ResumeTag(uint tag) => ControlAll(World.Default, FilterTag, tag, CtrlResume);
        public static uint CompleteTag(uint tag) => ControlAll(World.Default, FilterTag, tag, CtrlComplete);
        public static uint KillTag(uint tag) => ControlAll(World.Default, FilterTag, tag, CtrlKill);
        public static uint PauseTag(World world, uint tag) => ControlAll(world, FilterTag, tag, CtrlPause);
        public static uint ResumeTag(World world, uint tag) => ControlAll(world, FilterTag, tag, CtrlResume);
        public static uint CompleteTag(World world, uint tag) => ControlAll(world, FilterTag, tag, CtrlComplete);
        public static uint KillTag(World world, uint tag) => ControlAll(world, FilterTag, tag, CtrlKill);

        public static uint PauseGroup(ushort group) => ControlAll(World.Default, FilterGroup, group, CtrlPause);
        public static uint ResumeGroup(ushort group) => ControlAll(World.Default, FilterGroup, group, CtrlResume);
        public static uint CompleteGroup(ushort group) => ControlAll(World.Default, FilterGroup, group, CtrlComplete);
        public static uint KillGroup(ushort group) => ControlAll(World.Default, FilterGroup, group, CtrlKill);
        public static uint PauseGroup(World world, ushort group) => ControlAll(world, FilterGroup, group, CtrlPause);
        public static uint ResumeGroup(World world, ushort group) => ControlAll(world, FilterGroup, group, CtrlResume);
        public static uint CompleteGroup(World world, ushort group) => ControlAll(world, FilterGroup, group, CtrlComplete);
        public static uint KillGroup(World world, ushort group) => ControlAll(world, FilterGroup, group, CtrlKill);

        public static uint PauseAll() => ControlAll(World.Default, FilterAll, 0, CtrlPause);
        public static uint ResumeAll() => ControlAll(World.Default, FilterAll, 0, CtrlResume);
        public static uint CompleteAll() => ControlAll(World.Default, FilterAll, 0, CtrlComplete);
        public static uint KillAll() => ControlAll(World.Default, FilterAll, 0, CtrlKill);
        public static uint PauseAll(World world) => ControlAll(world, FilterAll, 0, CtrlPause);
        public static uint ResumeAll(World world) => ControlAll(world, FilterAll, 0, CtrlResume);
        public static uint CompleteAll(World world) => ControlAll(world, FilterAll, 0, CtrlComplete);
        public static uint KillAll(World world) => ControlAll(world, FilterAll, 0, CtrlKill);

        private static uint ControlAll(World world, uint filter, ulong value, uint ctrl, double arg = 0)
        {
            uint n = Engine.Api->tween_control_all(world.Checked, filter, value, ctrl, arg);
            var ws = FindWorldState(world.Handle);
            if (ws != null && ws.StageQueue != null && (ws.StageQueue->count != 0 || ws.StageQueue->active_count != 0))
                n += Engine.Api->tween_stage_control_all(world.Checked, filter, value, ctrl, arg);
            return n;
        }

        /// <summary>Queries, flush and settings.</summary>
        public static bool IsTweening(Entity entity) => IsTweening(World.Default, entity);
        public static bool IsTweening(World world, Entity entity) => Engine.Api->tween_is_tweening(world.Checked, entity.Id) != 0;

        public static uint Flush() => Flush(World.Default);
        public static uint Flush(World world)
        {
            uint n = Engine.Api->tween_drain(world.Checked);
            var ws = FindWorldState(world.Handle);
            if (ws != null && ws.StageQueue != null && ws.StageQueue->count != 0)
                n += Engine.Api->tween_stage_drain(world.Checked);
            return n;
        }

        public static double TimeScale
        {
            get => GetTimeScale(World.Default);
            set => SetTimeScale(World.Default, value);
        }

        public static bool SetTimeScale(double scale) => SetTimeScale(World.Default, scale);
        public static bool SetTimeScale(World world, double scale) => Engine.Api->tween_set_world_rate(world.Checked, scale) != 0;
        public static double GetTimeScale(World world) => Engine.Api->tween_world_rate(world.Checked);

        public static bool SetGroupTimeScale(ushort group, double scale) => SetGroupTimeScale(World.Default, group, scale);
        public static bool SetGroupTimeScale(World world, ushort group, double scale) => Engine.Api->tween_set_group_rate(world.Checked, group, scale) != 0;
        public static double GroupTimeScale(ushort group) => GroupTimeScale(World.Default, group);
        public static double GroupTimeScale(World world, ushort group) => Engine.Api->tween_group_rate(world.Checked, group);

        public static bool SetKeepSteps(uint steps) => SetKeepSteps(World.Default, steps);
        public static bool SetKeepSteps(World world, uint steps) => Engine.Api->tween_set_keep_steps(world.Checked, steps) != 0;
        public static uint KeepSteps() => KeepSteps(World.Default);
        public static uint KeepSteps(World world) => Engine.Api->tween_keep_steps(world.Checked);

        public static uint QueueCapacity => GetQueueCapacity(World.Default);
        public static uint GetQueueCapacity(World world)
        {
            var q = Queue(world);
            return q != null ? q->capacity : 0;
        }
        public static uint SetQueueCapacity(uint capacity) => SetQueueCapacity(World.Default, capacity);
        public static uint SetQueueCapacity(World world, uint capacity) => Engine.Api->tween_set_queue_capacity(world.Checked, capacity);

        public static int CallbackCapacity => GetCallbackCapacity(World.Default);
        public static int GetCallbackCapacity(World world) => EnsureWorldState(world).Slots.Length;
        public static int SetCallbackCapacity(int capacity) => SetCallbackCapacity(World.Default, capacity);
        public static int SetCallbackCapacity(World world, int capacity)
        {
            var ws = EnsureWorldState(world);
            int target = Math.Max(Math.Max(capacity, ws.UsedCount), 16);
            if (target > ws.Slots.Length) GrowWatchers(ws, target);
            return ws.Slots.Length;
        }

        internal static int StageActiveWatcherCount(World world) => EnsureWorldState(world).StageActiveCount;

        public static float SampleEase(Ease ease, double t) => Engine.Api->tween_ease_sample((uint)ease, t);

        public static TweenAwaitable Await(World world, Tween handle, CancellationToken cancellation = default) => new(handle, world, cancellation);

        internal static void KillOwnedBy(World world, IBehaviour owner)
        {
            var ws = FindWorldState(world.Handle);
            if (ws == null || (ws.ActiveCount == 0 && ws.StageActiveCount == 0)) return;
            ws.ScratchIndices.Clear();
            int limit = ws.UsedCount;
            for (int i = 0; i < limit; ++i)
            {
                if (ws.Slots[i].Serial != 0 && ReferenceEquals(ws.Slots[i].OwnerBehaviour, owner))
                    ws.ScratchIndices.Add(i);
            }
            for (int k = 0; k < ws.ScratchIndices.Count; ++k)
            {
                int slot = ws.ScratchIndices[k];
                if (ws.Slots[slot].Serial == 0) continue;
                bool isStage = ws.Slots[slot].IsStage;
                var h = new JageTweenHandle
                {
                    owner = ws.Slots[slot].Entity,
                    serial = ws.Slots[slot].Serial,
                    lane = ws.Slots[slot].Lane,
                    world_epoch = ws.WorldEpoch,
                    world_slot = ws.WorldSlot,
                };
                if (isStage) Engine.Api->tween_stage_control(ws.World.Checked, &h, CtrlKill, 0);
                else Engine.Api->tween_control(ws.World.Checked, &h, CtrlKill, 0);
            }
            ws.ScratchIndices.Clear();
        }

        // Static generic trampolines: zero-allocation dispatch without per-callback closure boxing.
        private static class Trampoline<TState> where TState : class
        {
            public static void InvokeAction(object fn, object? state) => ((Action<TState>)fn)((TState)state!);
            public static void InvokeLoop(object fn, object? state, int loop) => ((Action<TState, int>)fn)((TState)state!, loop);
        }

        private static void InvokePlain(object fn, object? _) => ((Action)fn)();
        private static void InvokePlainLoop(object fn, object? _, int loop) => ((Action<int>)fn)(loop);

        private static int HashKey(ulong entity, uint serial, int mask)
        {
            ulong h = (entity ^ (ulong)serial * 0x9E3779B97F4A7C15UL) * 0xBF58476D1CE4E5B9UL;
            return (int)((h ^ (h >> 32)) & (ulong)mask);
        }

        private static int HashEntity(ulong entity, int mask)
        {
            ulong h = entity * 0x9E3779B97F4A7C15UL;
            return (int)((h ^ (h >> 32)) & (ulong)mask);
        }

        private static int FindWatcher(WorldState ws, ulong entity, uint serial, out int bucket, out int prev)
        {
            bucket = HashKey(entity, serial, ws.Buckets.Length - 1);
            prev = -1;
            int idx = ws.Buckets[bucket];
            while (idx >= 0)
            {
                if (ws.Slots[idx].Serial == serial && ws.Slots[idx].Entity == entity) return idx;
                prev = idx;
                idx = ws.Slots[idx].HashNext;
            }
            return -1;
        }

        private static void GrowWatchers(WorldState ws, int minCapacity)
        {
            int newCap = Math.Max(ws.Slots.Length * 2, minCapacity);
            Array.Resize(ref ws.Slots, newCap);
            int newBucketCount = NextPowerOfTwo(newCap * 2);
            if (newBucketCount > ws.Buckets.Length)
            {
                ws.Buckets = new int[newBucketCount];
                ws.EntityBuckets = new int[newBucketCount];
                Array.Fill(ws.Buckets, -1);
                Array.Fill(ws.EntityBuckets, -1);
                int mask = newBucketCount - 1;
                for (int i = 0; i < ws.UsedCount; ++i)
                {
                    if (ws.Slots[i].Serial == 0) continue;
                    int b = HashKey(ws.Slots[i].Entity, ws.Slots[i].Serial, mask);
                    ws.Slots[i].HashNext = ws.Buckets[b];
                    ws.Buckets[b] = i;
                    if (ws.Slots[i].Entity != 0)
                    {
                        int eb = HashEntity(ws.Slots[i].Entity, mask);
                        ws.Slots[i].EntityNext = ws.EntityBuckets[eb];
                        ws.EntityBuckets[eb] = i;
                    }
                }
            }
        }

        private static int GetOrCreateWatcher(WorldState ws, Tween h, bool isStage)
        {
            int found = FindWatcher(ws, h.OwnerId, h.Serial, out int bucket, out _);
            if (found >= 0) return found;
            int slot;
            if (ws.FreeHead >= 0)
            {
                slot = ws.FreeHead;
                ws.FreeHead = ws.Slots[slot].HashNext;
            }
            else
            {
                if (ws.UsedCount == ws.Slots.Length)
                {
                    GrowWatchers(ws, ws.Slots.Length * 2);
                    bucket = HashKey(h.OwnerId, h.Serial, ws.Buckets.Length - 1);
                }
                slot = ws.UsedCount++;
            }
            ref var s = ref ws.Slots[slot];
            s.Entity = h.OwnerId;
            s.Serial = h.Serial;
            s.Lane = h.Lane;
            s.IsStage = isStage;
            s.AwaitHead = -1;
            s.OwnerUnit = Unit.Creating;
            s.HashNext = ws.Buckets[bucket];
            ws.Buckets[bucket] = slot;
            if (h.OwnerId != 0)
            {
                int eb = HashEntity(h.OwnerId, ws.EntityBuckets.Length - 1);
                s.EntityNext = ws.EntityBuckets[eb];
                ws.EntityBuckets[eb] = slot;
            }
            else
            {
                s.EntityNext = -1;
            }
            if (s.IsStage)
            {
                ws.StageActiveCount++;
                EnsureStageQueue(ws, ws.World)->watched = (uint)ws.StageActiveCount;
            }
            else
            {
                ws.ActiveCount++;
                if (ws.Queue != null) ws.Queue->watched = (uint)ws.ActiveCount;
            }
            return slot;
        }

        private static void UnlinkEntityWatcher(WorldState ws, ulong entity, int slot)
        {
            if (entity == 0) return;
            int eb = HashEntity(entity, ws.EntityBuckets.Length - 1);
            int prev = -1;
            int cur = ws.EntityBuckets[eb];
            var slots = ws.Slots;
            while (cur >= 0)
            {
                if (cur == slot)
                {
                    if (prev < 0) ws.EntityBuckets[eb] = slots[cur].EntityNext;
                    else slots[prev].EntityNext = slots[cur].EntityNext;
                    return;
                }
                prev = cur;
                cur = slots[cur].EntityNext;
            }
        }

        private static void PopWatcher(WorldState ws, int slot, int bucket, int prev, bool syncWatched = true)
        {
            ref var s = ref ws.Slots[slot];
            if (prev < 0) ws.Buckets[bucket] = s.HashNext;
            else ws.Slots[prev].HashNext = s.HashNext;
            UnlinkEntityWatcher(ws, s.Entity, slot);
            if (s.HasUpdate)
            {
                ws.UpdateCount--;
                ws.SyncUpdateWatched();
                s.HasUpdate = false;
            }
            bool wasStage = s.IsStage;
            s.Entity = 0;
            s.Serial = 0;
            s.Lane = 0;
            s.IsStage = false;
            s.Paused = false;
            s.EntityNext = -1;
            s.AwaitHead = -1;
            if (s.OwnerBehaviour != null) s.OwnerBehaviour = null;
            if (s.OwnerUnit != null) s.OwnerUnit = null;
            if (s.SetterFn != null) { s.SetterFn = null; s.SetterState = null; s.SetterInvoke = null; }
            byte mask = s.CallbackMask;
            if (mask != 0)
            {
                s.CallbackMask = 0;
                if ((mask & 1) != 0) { s.StartFn = null; s.StartState = null; s.StartInvoke = null; }
                if ((mask & 2) != 0) { s.LoopFn = null; s.LoopState = null; s.LoopInvoke = null; }
                if ((mask & 4) != 0) { s.CompleteFn = null; s.CompleteState = null; s.CompleteInvoke = null; }
                if ((mask & 8) != 0) { s.KillFn = null; s.KillState = null; s.KillInvoke = null; }
                if ((mask & 16) != 0) { s.RewindFn = null; s.RewindState = null; s.RewindInvoke = null; }
                if ((mask & 32) != 0) { s.UpdateFn = null; s.UpdateState = null; s.UpdateInvoke = null; }
                if ((mask & 64) != 0) { s.PauseFn = null; s.PauseState = null; s.PauseInvoke = null; }
                if ((mask & 128) != 0) { s.ResumeFn = null; s.ResumeState = null; s.ResumeInvoke = null; }
            }
            s.HashNext = ws.FreeHead;
            ws.FreeHead = slot;
            if (wasStage)
            {
                ws.StageActiveCount--;
                if (syncWatched && ws.StageQueue != null) ws.StageQueue->watched = (uint)ws.StageActiveCount;
            }
            else
            {
                ws.ActiveCount--;
                if (syncWatched && ws.Queue != null) ws.Queue->watched = (uint)ws.ActiveCount;
            }
        }

        private static bool WatcherHasAnyWork(in Watcher w) =>
            w.AwaitHead >= 0 || w.OwnerBehaviour != null || w.CallbackMask != 0 || w.SetterFn != null;

        private static void FreeWatcherIfEmpty(WorldState ws, int slot)
        {
            if (slot < 0 || ws.Slots[slot].Serial == 0) return;
            if (WatcherHasAnyWork(in ws.Slots[slot])) return;
            int found = FindWatcher(ws, ws.Slots[slot].Entity, ws.Slots[slot].Serial, out int bucket, out int prev);
            if (found >= 0) PopWatcher(ws, found, bucket, prev);
        }

        private static int AllocAwaitNode(WorldState ws)
        {
            int idx;
            if (ws.AwaitFreeHead >= 0)
            {
                idx = ws.AwaitFreeHead;
                ws.AwaitFreeHead = ws.AwaitNodes[idx].Next;
            }
            else
            {
                if (ws.AwaitUsedCount == ws.AwaitNodes.Length)
                    Array.Resize(ref ws.AwaitNodes, ws.AwaitNodes.Length * 2);
                idx = ws.AwaitUsedCount++;
            }
            ws.AwaitNodes[idx] = default;
            ws.AwaitNodes[idx].Next = -1;
            ws.AwaitNodes[idx].WatcherSlot = -1;
            ws.AwaitNodes[idx].Version = ++ws.AwaitVersion;
            ws.AwaitNodes[idx].Active = true;
            return idx;
        }

        [MethodImpl(MethodImplOptions.AggressiveInlining)]
        private static void FreeAwaitNode(WorldState ws, int idx)
        {
            ref var node = ref ws.AwaitNodes[idx];
            if (node.Kind == WaitKindTime && ws.TimeWaitCount > 0)
            {
                ws.TimeWaitCount--;
                ws.SyncUpdateWatched();
            }
            if (node.Token.CanBeCanceled)
            {
                node.Registration.Unregister();
                node.Registration = default;
                node.Token = default;
            }
            node.Continuation = null;
            if (node.Context != null) node.Context = null;
            if (node.OwnerUnit != null) node.OwnerUnit = null;
            node.Active = false;
            node.Kind = 0;
            node.Next = ws.AwaitFreeHead;
            node.WatcherSlot = -1;
            ws.AwaitFreeHead = idx;
        }

        [MethodImpl(MethodImplOptions.NoInlining)]
        private static bool WatchLive(World world, Tween h)
        {
            var nh = h.ToNative();
            return Engine.Api->tween_watch(world.Checked, &nh) != 0;
        }

        [MethodImpl(MethodImplOptions.AggressiveInlining)]
        private static bool TryAcquireWatcher(World world, Tween h, out WorldState ws, out int slot)
        {
            ws = null!;
            slot = -1;
            if (RefuseIfChunkSystem()) return false;
            ws = EnsureWorldState(world);
            if (!MatchesWorld(ws, h))
            {
                ReportWrongWorld();
                return false;
            }
            if (h.IsStage)
            {
                EnsureStageQueue(ws, world);
                slot = GetOrCreateWatcher(ws, h, isStage: true);
                return true;
            }
            var q = ws.Queue;
            if (q != null && q->count != 0 && q->first_serial != 0)
            {
                uint idx = unchecked(h.Serial - q->first_serial);
                if (idx < q->count && q->records[idx].serial == h.Serial && q->records[idx].op != OpCancelled)
                {
                    q->records[idx].flags |= FlagWatched;
                    slot = GetOrCreateWatcher(ws, h, isStage: false);
                    return true;
                }
            }
            if (h.Lane == LaneField && TryResolvePendingStage(world, h, out _, out _))
            {
                EnsureStageQueue(ws, world);
                slot = GetOrCreateWatcher(ws, h, isStage: true);
                return true;
            }
            bool watchedSim = WatchLive(world, h);
            bool isStage = false;
            if (!watchedSim && h.Lane == LaneField)
            {
                var nh = h.ToNative();
                if (Engine.Api->tween_stage_state(world.Checked, &nh, null, null) != 0)
                {
                    EnsureStageQueue(ws, world);
                    isStage = true;
                }
            }
            slot = GetOrCreateWatcher(ws, h, isStage);
            return true;
        }

        private static void RegisterSetter(World world, Tween h, object state, object fn, delegate*<object, object?, double, double, double, double, void> inv)
        {
            if (!TryAcquireWatcher(world, h, out var ws, out int slot)) return;
            ref var s = ref ws.Slots[slot];
            s.SetterState = state;
            s.SetterFn = fn;
            s.SetterInvoke = inv;
        }

        internal static void RegisterOwner(World world, Tween h, IBehaviour owner)
        {
            if (!TryAcquireWatcher(world, h, out var ws, out int slot)) return;
            ws.Slots[slot].OwnerBehaviour = owner;
        }

        internal static void RegisterStart<TState>(World world, Tween h, TState state, Action<TState> fn) where TState : class
        {
            if (!TryAcquireWatcher(world, h, out var ws, out int slot)) return;
            ref var s = ref ws.Slots[slot];
            s.CallbackMask |= 1; s.StartFn = fn; s.StartState = state; s.StartInvoke = &Trampoline<TState>.InvokeAction;
        }
        internal static void RegisterLoop<TState>(World world, Tween h, TState state, Action<TState, int> fn) where TState : class
        {
            if (!TryAcquireWatcher(world, h, out var ws, out int slot)) return;
            ref var s = ref ws.Slots[slot];
            s.CallbackMask |= 2; s.LoopFn = fn; s.LoopState = state; s.LoopInvoke = &Trampoline<TState>.InvokeLoop;
        }
        internal static void RegisterComplete<TState>(World world, Tween h, TState state, Action<TState> fn) where TState : class
        {
            if (!TryAcquireWatcher(world, h, out var ws, out int slot)) return;
            ref var s = ref ws.Slots[slot];
            s.CallbackMask |= 4; s.CompleteFn = fn; s.CompleteState = state; s.CompleteInvoke = &Trampoline<TState>.InvokeAction;
        }
        internal static void RegisterKill<TState>(World world, Tween h, TState state, Action<TState> fn) where TState : class
        {
            if (!TryAcquireWatcher(world, h, out var ws, out int slot)) return;
            ref var s = ref ws.Slots[slot];
            s.CallbackMask |= 8; s.KillFn = fn; s.KillState = state; s.KillInvoke = &Trampoline<TState>.InvokeAction;
        }
        internal static void RegisterRewind<TState>(World world, Tween h, TState state, Action<TState> fn) where TState : class
        {
            if (!TryAcquireWatcher(world, h, out var ws, out int slot)) return;
            ref var s = ref ws.Slots[slot];
            s.CallbackMask |= 16; s.RewindFn = fn; s.RewindState = state; s.RewindInvoke = &Trampoline<TState>.InvokeAction;
        }
        internal static void RegisterUpdate<TState>(World world, Tween h, TState state, Action<TState> fn) where TState : class
        {
            if (!TryAcquireWatcher(world, h, out var ws, out int slot)) return;
            ref var s = ref ws.Slots[slot];
            if (!s.HasUpdate) { s.HasUpdate = true; ws.UpdateCount++; ws.SyncUpdateWatched(); }
            s.CallbackMask |= 32; s.UpdateFn = fn; s.UpdateState = state; s.UpdateInvoke = &Trampoline<TState>.InvokeAction;
        }
        internal static void RegisterPause<TState>(World world, Tween h, TState state, Action<TState> fn) where TState : class
        {
            if (!TryAcquireWatcher(world, h, out var ws, out int slot)) return;
            ref var s = ref ws.Slots[slot];
            s.CallbackMask |= 64; s.PauseFn = fn; s.PauseState = state; s.PauseInvoke = &Trampoline<TState>.InvokeAction;
        }
        internal static void RegisterResume<TState>(World world, Tween h, TState state, Action<TState> fn) where TState : class
        {
            if (!TryAcquireWatcher(world, h, out var ws, out int slot)) return;
            ref var s = ref ws.Slots[slot];
            s.CallbackMask |= 128; s.ResumeFn = fn; s.ResumeState = state; s.ResumeInvoke = &Trampoline<TState>.InvokeAction;
        }

        internal static void RegisterStartPlain(World world, Tween h, Action fn)
        {
            if (!TryAcquireWatcher(world, h, out var ws, out int slot)) return;
            ref var s = ref ws.Slots[slot];
            s.CallbackMask |= 1; s.StartFn = fn; s.StartState = null; s.StartInvoke = &InvokePlain;
        }
        internal static void RegisterLoopPlain(World world, Tween h, Action<int> fn)
        {
            if (!TryAcquireWatcher(world, h, out var ws, out int slot)) return;
            ref var s = ref ws.Slots[slot];
            s.CallbackMask |= 2; s.LoopFn = fn; s.LoopState = null; s.LoopInvoke = &InvokePlainLoop;
        }
        internal static void RegisterCompletePlain(World world, Tween h, Action fn)
        {
            if (!TryAcquireWatcher(world, h, out var ws, out int slot)) return;
            ref var s = ref ws.Slots[slot];
            s.CallbackMask |= 4; s.CompleteFn = fn; s.CompleteState = null; s.CompleteInvoke = &InvokePlain;
        }
        internal static void RegisterKillPlain(World world, Tween h, Action fn)
        {
            if (!TryAcquireWatcher(world, h, out var ws, out int slot)) return;
            ref var s = ref ws.Slots[slot];
            s.CallbackMask |= 8; s.KillFn = fn; s.KillState = null; s.KillInvoke = &InvokePlain;
        }
        internal static void RegisterRewindPlain(World world, Tween h, Action fn)
        {
            if (!TryAcquireWatcher(world, h, out var ws, out int slot)) return;
            ref var s = ref ws.Slots[slot];
            s.CallbackMask |= 16; s.RewindFn = fn; s.RewindState = null; s.RewindInvoke = &InvokePlain;
        }
        internal static void RegisterUpdatePlain(World world, Tween h, Action fn)
        {
            if (!TryAcquireWatcher(world, h, out var ws, out int slot)) return;
            ref var s = ref ws.Slots[slot];
            if (!s.HasUpdate) { s.HasUpdate = true; ws.UpdateCount++; ws.SyncUpdateWatched(); }
            s.CallbackMask |= 32; s.UpdateFn = fn; s.UpdateState = null; s.UpdateInvoke = &InvokePlain;
        }
        internal static void RegisterPausePlain(World world, Tween h, Action fn)
        {
            if (!TryAcquireWatcher(world, h, out var ws, out int slot)) return;
            ref var s = ref ws.Slots[slot];
            s.CallbackMask |= 64; s.PauseFn = fn; s.PauseState = null; s.PauseInvoke = &InvokePlain;
        }
        internal static void RegisterResumePlain(World world, Tween h, Action fn)
        {
            if (!TryAcquireWatcher(world, h, out var ws, out int slot)) return;
            ref var s = ref ws.Slots[slot];
            s.CallbackMask |= 128; s.ResumeFn = fn; s.ResumeState = null; s.ResumeInvoke = &InvokePlain;
        }

        internal static void RegisterAwait(World world, Tween h, byte kind, int targetLoops, double targetSeconds, CancellationToken token, Action continuation)
        {
            var owner = Unit.Creating;
            var ctx = Behaviours.AwaitContextOf(owner);
            if (token.IsCancellationRequested || !h.IsValid)
            {
                DispatchContinuation(ctx, owner, continuation);
                return;
            }
            if (!TryAcquireWatcher(world, h, out var ws, out int slot))
            {
                DispatchContinuation(ctx, owner, continuation);
                return;
            }
            int nodeIdx = AllocAwaitNode(ws);
            ref var node = ref ws.AwaitNodes[nodeIdx];
            node.WatcherSlot = slot;
            node.Kind = kind;
            node.TargetLoops = targetLoops;
            node.TargetSeconds = targetSeconds;
            node.Continuation = continuation;
            node.Context = ctx;
            node.OwnerUnit = owner;
            node.Token = token;
            node.Next = ws.Slots[slot].AwaitHead;
            ws.Slots[slot].AwaitHead = nodeIdx;
            if (kind == WaitKindTime)
            {
                ws.TimeWaitCount++;
                ws.SyncUpdateWatched();
            }
            if (token.CanBeCanceled)
            {
                uint ver = node.Version;
                node.Registration = token.UnsafeRegister(static s => ((CancelBox)s!).Cancel(), new CancelBox(ws, nodeIdx, ver));
            }
        }

        private static void CancelAwaitNode(WorldState ws, int nodeIdx, uint version)
        {
            if (nodeIdx < 0 || nodeIdx >= ws.AwaitUsedCount) return;
            if (!ws.AwaitNodes[nodeIdx].Active || ws.AwaitNodes[nodeIdx].Version != version) return;
            int wSlot = ws.AwaitNodes[nodeIdx].WatcherSlot;
            if (wSlot >= 0 && ws.Slots[wSlot].Serial != 0)
            {
                int prev = -1;
                int cur = ws.Slots[wSlot].AwaitHead;
                while (cur >= 0)
                {
                    if (cur == nodeIdx)
                    {
                        if (prev < 0) ws.Slots[wSlot].AwaitHead = ws.AwaitNodes[cur].Next;
                        else ws.AwaitNodes[prev].Next = ws.AwaitNodes[cur].Next;
                        break;
                    }
                    prev = cur;
                    cur = ws.AwaitNodes[cur].Next;
                }
            }
            Action? cont = ws.AwaitNodes[nodeIdx].Continuation;
            Behaviours.AwaitContext? ctx = ws.AwaitNodes[nodeIdx].Context;
            Unit? owner = ws.AwaitNodes[nodeIdx].OwnerUnit;
            FreeAwaitNode(ws, nodeIdx);
            if (wSlot >= 0) FreeWatcherIfEmpty(ws, wSlot);
            if (cont != null) DispatchContinuation(ctx, owner, cont);
        }

        private static void DispatchContinuation(Behaviours.AwaitContext? ctx, Unit? owner, Action cont)
        {
            if (ctx != null)
            {
                Behaviours.PostTweenContinuation(ctx, cont);
                return;
            }
            try
            {
                using var _ = GameHandlers.Scope(cont, owner);
                cont();
            }
            catch (Exception e) { Fault.Report("tween", "a tween await continuation threw", e); }
        }

        private static void ResumeAwaitChain(WorldState ws, int head)
        {
            int cur = head;
            while (cur >= 0)
            {
                int next = ws.AwaitNodes[cur].Next;
                Action? cont = ws.AwaitNodes[cur].Continuation;
                Behaviours.AwaitContext? ctx = ws.AwaitNodes[cur].Context;
                Unit? owner = ws.AwaitNodes[cur].OwnerUnit;
                FreeAwaitNode(ws, cur);
                if (cont != null) DispatchContinuation(ctx, owner, cont);
                cur = next;
            }
        }

        private static void ResumeLoopWaiters(WorldState ws, int slot, int loopReached)
        {
            int prev = -1;
            int cur = ws.Slots[slot].AwaitHead;
            while (cur >= 0)
            {
                int next = ws.AwaitNodes[cur].Next;
                if (ws.AwaitNodes[cur].Kind == WaitKindLoops && loopReached >= ws.AwaitNodes[cur].TargetLoops)
                {
                    if (prev < 0) ws.Slots[slot].AwaitHead = next;
                    else ws.AwaitNodes[prev].Next = next;
                    Action? cont = ws.AwaitNodes[cur].Continuation;
                    Behaviours.AwaitContext? ctx = ws.AwaitNodes[cur].Context;
                    Unit? owner = ws.AwaitNodes[cur].OwnerUnit;
                    FreeAwaitNode(ws, cur);
                    if (cont != null) DispatchContinuation(ctx, owner, cont);
                }
                else
                {
                    prev = cur;
                }
                cur = next;
            }
        }

        private static void FinishWatcher(WorldState ws, int slot, int bucket, int prev, TweenEnd end, bool syncWatched = false)
        {
            ref var s = ref ws.Slots[slot];
            ulong entity = s.Entity;
            uint serial = s.Serial;
            byte lane = s.Lane;
            int awaitHead = s.AwaitHead;
            Unit? owner = s.OwnerUnit;
            object? fn;
            object? state;
            delegate*<object, object?, void> invoke;
            if (end == TweenEnd.Completed)
            {
                fn = s.CompleteFn;
                state = s.CompleteState;
                invoke = s.CompleteInvoke;
            }
            else
            {
                fn = s.KillFn;
                state = s.KillState;
                invoke = s.KillInvoke;
            }
            PopWatcher(ws, slot, bucket, prev, syncWatched);
            RecordRecentEnd(ws, entity, serial, lane, end);
            if (fn != null)
            {
                try
                {
                    using var _ = GameHandlers.Scope(fn, owner);
                    invoke(fn, state);
                }
                catch (Exception e) { Fault.Report("tween", end == TweenEnd.Completed ? "an OnComplete callback threw" : "an OnKill callback threw", e); }
            }
            if (awaitHead >= 0) ResumeAwaitChain(ws, awaitHead);
        }

        private static void DispatchBatch(WorldState ws, JageTweenEvent* events, uint count)
        {
            for (uint i = 0; i < count; ++i)
            {
                ref readonly JageTweenEvent ev = ref events[i];
                if (ev.kind == EventDestroyed)
                {
                    if (ev.owner == 0 || ws.ActiveCount == 0) continue;
                    int eb = HashEntity(ev.owner, ws.EntityBuckets.Length - 1);
                    ws.ScratchIndices.Clear();
                    int cur = ws.EntityBuckets[eb];
                    while (cur >= 0)
                    {
                        if (ws.Slots[cur].Entity == ev.owner && !ws.Slots[cur].IsStage) ws.ScratchIndices.Add(cur);
                        cur = ws.Slots[cur].EntityNext;
                    }
                    for (int k = 0; k < ws.ScratchIndices.Count; ++k)
                    {
                        int s = ws.ScratchIndices[k];
                        if (ws.Slots[s].Serial == 0) continue;
                        int f = FindWatcher(ws, ws.Slots[s].Entity, ws.Slots[s].Serial, out int bk, out int pr);
                        if (f >= 0) FinishWatcher(ws, f, bk, pr, TweenEnd.Killed);
                    }
                    ws.ScratchIndices.Clear();
                    continue;
                }

                int idx = FindWatcher(ws, ev.owner, ev.serial, out int bucket, out int prev);
                if (idx < 0)
                {
                    if (ev.kind == EventCompleted) RecordRecentEnd(ws, ev.owner, ev.serial, ev.lane, TweenEnd.Completed);
                    else if (ev.kind == EventKilled) RecordRecentEnd(ws, ev.owner, ev.serial, ev.lane, TweenEnd.Killed);
                    continue;
                }

                switch (ev.kind)
                {
                    case EventStarted:
                        {
                            var owner = ws.Slots[idx].OwnerUnit;
                            var fn = ws.Slots[idx].StartFn;
                            var st = ws.Slots[idx].StartState;
                            var inv = ws.Slots[idx].StartInvoke;
                            if (fn != null)
                            {
                                try
                                {
                                    using var _ = GameHandlers.Scope(fn, owner);
                                    inv(fn, st);
                                }
                                catch (Exception e) { Fault.Report("tween", "an OnStart callback threw", e); }
                            }
                            break;
                        }
                    case EventLoopDone:
                        {
                            var owner = ws.Slots[idx].OwnerUnit;
                            var fn = ws.Slots[idx].LoopFn;
                            var st = ws.Slots[idx].LoopState;
                            var inv = ws.Slots[idx].LoopInvoke;
                            if (fn != null)
                            {
                                try
                                {
                                    using var _ = GameHandlers.Scope(fn, owner);
                                    inv(fn, st, ev.loop);
                                }
                                catch (Exception e) { Fault.Report("tween", "an OnLoop callback threw", e); }
                            }
                            if (ws.Slots[idx].Serial != 0 && ws.Slots[idx].AwaitHead >= 0)
                                ResumeLoopWaiters(ws, idx, ev.loop);
                            break;
                        }
                    case EventRewound:
                        {
                            ws.Slots[idx].Paused = true;
                            var owner = ws.Slots[idx].OwnerUnit;
                            var fn = ws.Slots[idx].RewindFn;
                            var st = ws.Slots[idx].RewindState;
                            var inv = ws.Slots[idx].RewindInvoke;
                            if (fn != null)
                            {
                                try
                                {
                                    using var _ = GameHandlers.Scope(fn, owner);
                                    inv(fn, st);
                                }
                                catch (Exception e) { Fault.Report("tween", "an OnRewind callback threw", e); }
                            }
                            break;
                        }
                    case EventPaused:
                        {
                            ws.Slots[idx].Paused = true;
                            var owner = ws.Slots[idx].OwnerUnit;
                            var fn = ws.Slots[idx].PauseFn;
                            var st = ws.Slots[idx].PauseState;
                            var inv = ws.Slots[idx].PauseInvoke;
                            if (fn != null)
                            {
                                try
                                {
                                    using var _ = GameHandlers.Scope(fn, owner);
                                    inv(fn, st);
                                }
                                catch (Exception e) { Fault.Report("tween", "an OnPause callback threw", e); }
                            }
                            break;
                        }
                    case EventResumed:
                        {
                            ws.Slots[idx].Paused = false;
                            var owner = ws.Slots[idx].OwnerUnit;
                            var fn = ws.Slots[idx].ResumeFn;
                            var st = ws.Slots[idx].ResumeState;
                            var inv = ws.Slots[idx].ResumeInvoke;
                            if (fn != null)
                            {
                                try
                                {
                                    using var _ = GameHandlers.Scope(fn, owner);
                                    inv(fn, st);
                                }
                                catch (Exception e) { Fault.Report("tween", "an OnResume callback threw", e); }
                            }
                            break;
                        }
                    case EventCompleted:
                        FinishWatcher(ws, idx, bucket, prev, TweenEnd.Completed, syncWatched: false);
                        break;
                    case EventKilled:
                        FinishWatcher(ws, idx, bucket, prev, TweenEnd.Killed, syncWatched: false);
                        break;
                }
            }
        }

        [UnmanagedCallersOnly]
        private static void DispatchEvents(JageWorld* sw, JageTweenEvent* events, uint count)
        {
            try
            {
                var ws = FindWorldState(sw);
                if (ws == null) return;
                DispatchBatch(ws, events, count);
                if (ws.Queue != null) ws.Queue->watched = (uint)ws.ActiveCount;

                if (ws.UpdateCount > 0 || ws.TimeWaitCount > 0)
                {
                    int limit = ws.UsedCount;
                    for (int i = 0; i < limit; ++i)
                    {
                        if (ws.Slots[i].Serial == 0 || ws.Slots[i].Paused || ws.Slots[i].IsStage) continue;
                        if (ws.Slots[i].HasUpdate && ws.Slots[i].UpdateFn is { } ufn)
                        {
                            var owner = ws.Slots[i].OwnerUnit;
                            var st = ws.Slots[i].UpdateState;
                            var inv = ws.Slots[i].UpdateInvoke;
                            try
                            {
                                using var _ = GameHandlers.Scope(ufn, owner);
                                inv(ufn, st);
                            }
                            catch (Exception e) { Fault.Report("tween", "an OnUpdate callback threw", e); }
                        }
                        if (ws.TimeWaitCount > 0 && ws.Slots[i].Serial != 0 && ws.Slots[i].AwaitHead >= 0)
                        {
                            var nh = new JageTweenHandle
                            {
                                owner = ws.Slots[i].Entity,
                                serial = ws.Slots[i].Serial,
                                lane = ws.Slots[i].Lane,
                                world_epoch = ws.WorldEpoch,
                                world_slot = ws.WorldSlot,
                            };
                            double elapsed = 0.0;
                            int st = Engine.Api->tween_state(ws.World.Checked, &nh, null, null, null, null, &elapsed);
                            if (st == StateRunning || st == StatePaused)
                            {
                                int prevNode = -1;
                                int curNode = ws.Slots[i].AwaitHead;
                                while (curNode >= 0)
                                {
                                    int nextNode = ws.AwaitNodes[curNode].Next;
                                    if (ws.AwaitNodes[curNode].Kind == WaitKindTime && elapsed >= ws.AwaitNodes[curNode].TargetSeconds - 1e-9)
                                    {
                                        if (prevNode < 0) ws.Slots[i].AwaitHead = nextNode;
                                        else ws.AwaitNodes[prevNode].Next = nextNode;
                                        Action? cont = ws.AwaitNodes[curNode].Continuation;
                                        Behaviours.AwaitContext? ctx = ws.AwaitNodes[curNode].Context;
                                        Unit? owner = ws.AwaitNodes[curNode].OwnerUnit;
                                        FreeAwaitNode(ws, curNode);
                                        if (cont != null) DispatchContinuation(ctx, owner, cont);
                                    }
                                    else
                                    {
                                        prevNode = curNode;
                                    }
                                    curNode = nextNode;
                                }
                                FreeWatcherIfEmpty(ws, i);
                            }
                        }
                    }
                }
            }
            catch (Exception e)
            {
                Fault.Report("tween", "tween event dispatch failed", e);
            }
        }

        [UnmanagedCallersOnly]
        private static void DispatchStageEvents(JageWorld* sw, JageTweenEvent* events, uint count)
        {
            try
            {
                var ws = FindWorldState(sw);
                if (ws == null) return;
                DispatchBatch(ws, events, count);
                if (ws.StageQueue != null) ws.StageQueue->watched = (uint)ws.StageActiveCount;
            }
            catch (Exception e)
            {
                Fault.Report("tween", "stage tween event dispatch failed", e);
            }
        }

        [UnmanagedCallersOnly]
        private static void DispatchManagedValues(JageWorld* sw, JageTweenManagedValue* values, uint count)
        {
            try
            {
                var ws = FindWorldState(sw);
                if (ws == null || ws.StageActiveCount == 0) return;
                for (uint i = 0; i < count; ++i)
                {
                    JageTweenManagedValue mv = values[i];
                    int idx = FindWatcher(ws, mv.owner, mv.serial, out _, out _);
                    if (idx < 0) continue;
                    var owner = ws.Slots[idx].OwnerUnit;
                    var fn = ws.Slots[idx].SetterFn;
                    var st = ws.Slots[idx].SetterState;
                    var inv = ws.Slots[idx].SetterInvoke;
                    if (fn != null)
                    {
                        try
                        {
                            using var _ = GameHandlers.Scope(fn, owner);
                            inv(fn, st, mv.v0, mv.v1, mv.v2, mv.v3);
                        }
                        catch (Exception e) { Fault.Report("tween", "a managed tween setter threw", e); }
                    }
                }
            }
            catch (Exception e)
            {
                Fault.Report("tween", "stage managed value dispatch failed", e);
            }
        }
    }
}
