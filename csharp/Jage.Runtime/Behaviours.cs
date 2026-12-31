// source: own, manual 22 "Behaviours"
using System;
using System.Collections;
using System.Collections.Generic;
using System.Runtime.CompilerServices;
using System.Runtime.Loader;

namespace Jage
{
    /// <summary>The lifecycle messages Behaviours sends a behaviour, in the order they run (manual chapter 22, "Lifecycle").</summary>
    public enum BehaviourMessage
    {
        Awake,
        OnEnable,
        Start,
        OnDisable,
        OnDestroy,
        FixedUpdate,
        Update,
        LateUpdate,
    }

    /// <summary>A system object that runs on one entity (manual chapter 22): Attach puts it on an entity.</summary>
    public interface IBehaviour : ISystem
    {
        // binds the behaviour to its world and entity; Behaviours runs the lifecycle
        void Attach(World world, Entity host);
        Entity HostEntity { get; }
        // the behaviour's own switch
        bool Enabled => true;
        // a message; ctx is the step's (FixedUpdate) or the frame's (Update, LateUpdate), default for the lifecycle
        void Run(BehaviourMessage message, in SystemContext ctx) { }
    }

    /// <summary>A routine a behaviour runs over frames: Behaviours resumes it once per update after the behaviours' updates.</summary>
    public sealed class Coroutine : IFrameWait
    {
        internal readonly Stack<IEnumerator> Stack = new();
        internal readonly IBehaviour Owner;
        internal readonly World World;
        internal IFrameWait? Waiting;
        internal readonly Behaviours.Attached Record;
        internal Coroutine(Behaviours.Attached record, IEnumerator routine) { Record = record; Owner = record.Behaviour; World = record.World; Stack.Push(routine); }
        public bool IsDone { get; internal set; }
    }

    /// <summary>Behaviours on entities, their lifecycle and their coroutines (manual 22).</summary>
    public static partial class Behaviours
    {
        internal sealed class Attached
        {
            public World World;
            public Entity Host;
            public IBehaviour Behaviour = null!;
            public bool Awoken, On, Started, Failed;
            public volatile bool Gone;  // also set by the thread that destroys the world
            internal AwaitContext? Async;
            internal Unit? Unit;
        }

        private sealed class Attachments
        {
            internal readonly List<Attached> Items = new(1);
            private int _walks, _removed;
            internal int Count => Items.Count - _removed;

            // Each walk ends at its original count. Sync skips removals until the last walk can compact the list.
            internal void Refresh(World world)
            {
                int count = Items.Count;
                ++_walks;
                try
                {
                    for (int i = 0; i < count; ++i)
                    {
                        var a = Items[i];
                        if (a.World == world) Sync(a);
                    }
                }
                finally
                {
                    if (--_walks == 0 && _removed != 0)
                        lock (LiveLock) Sweep();
                }
            }

            internal void Sweep()
            {
                _removed = 0;
                if (_walks == 0) Items.RemoveAll(RemoveGone);
                else foreach (var a in Items) if (a.Gone) ++_removed;
            }

            private static bool RemoveGone(Attached a)
            {
                if (!a.Gone) return false;
                // A worker can mark this entry before the script thread processes the world's end.
                if (ByBehaviour.TryGetValue(a.Behaviour, out var current) && current == a) ByBehaviour.Remove(a.Behaviour);
                return true;
            }
        }

        private static readonly Attachments All = new();
        private static List<Attached> Live => All.Items;
        private static readonly Dictionary<(World, Entity), Attachments> ByHost = new();
        private static readonly object LiveLock = new();  // Live's changes, and the marks of a world destroyed on another thread
        private static readonly List<World> EndedElsewhere = new();
        private static readonly Dictionary<IBehaviour, Attached> ByBehaviour = new(ReferenceEqualityComparer.Instance);
        private static readonly ConditionalWeakTable<GameSetup, object> Installed = new();
        private static readonly List<Coroutine> Routines = new();

        /// <summary>runs once the boot scenes' behaviours woke, before the first Start</summary>
        public static void AfterSceneLoad([CalledPerEvent] Action initializer) => AfterLoad.Add((Unit.Creating, initializer));
        private static readonly List<(Unit? Unit, Action Callback)> AfterLoad = new();
        internal static void DropGameHandlers(AssemblyLoadContext? owner) => AfterLoad.RemoveAll(a => owner == null || GameHandlers.Owns(owner, a.Callback));
        private static void RunAfterLoad()
        {
            if (AfterLoad.Count == 0) return;
            var pending = AfterLoad.ToArray();
            AfterLoad.Clear();
            foreach (var a in pending)
            {
                if (a.Unit is { Closing: true }) continue;
                using var scope = new Dispatch.OwnerScope(a.Unit ?? Hosting.Host.OwnerOf(a.Callback));  // whose code gave it
                a.Callback();
            }
        }

        public static T[] FindAll<T>(bool includeInactive = false) where T : class, IBehaviour
        {
            var found = new List<T>();
            foreach (var a in Live)
                if (!a.Gone && a.Behaviour is T t && (includeInactive || a.On)) found.Add(t);
            return found.ToArray();
        }

        /// <summary>adds the host systems once per game setup: FixedUpdate per step, Update and LateUpdate per frame</summary>
        public static void Install(GameSetup game)
        {
            if (Installed.TryGetValue(game, out _)) return;
            Installed.Add(game, new object());
            var runner = Runner(game.World);
            runner.Simulation = game.Simulation;
            var step = new StepHost(runner, game.Unit);
            runner.Hosts.Add(step);
            game.Add(step);
            game.Add(new FrameHost(runner, step));
        }

        public static T Attach<T>(World world, Entity host, T behaviour) where T : IBehaviour
        {
            ForgetEndedElsewhere();
            behaviour.Attach(world, host);
            var a = new Attached { World = world, Host = host, Behaviour = behaviour,
                Unit = Dispatch.CurrentUnit ?? Hosting.GameRunner.Current ?? Runner(world).Owner };
            lock (LiveLock)
            {
                Live.Add(a);
                if (!ByHost.TryGetValue((world, host), out var group)) ByHost.Add((world, host), group = new());
                group.Items.Add(a);
            }
            ByBehaviour[behaviour] = a;
            Context(a); // a disabled host must not allocate its context on first enable
            Sync(a);
            return behaviour;
        }

        private static Attachments? OnHost(World world, Entity host)
        {
            lock (LiveLock) return ByHost.TryGetValue((world, host), out var group) ? group : null;
        }

        /// <summary>the first attached behaviour of a type on an entity, null when none is</summary>
        public static T? Get<T>(World world, Entity host) where T : class, IBehaviour
        {
            var group = OnHost(world, host);
            if (group == null) return null;
            foreach (var a in group.Items)
                if (!a.Gone && a.Behaviour is T t) return t;
            return null;
        }

        /// <summary>after a behaviour's Enabled changed</summary>
        public static void Refresh(IBehaviour behaviour)
        {
            if (ByBehaviour.TryGetValue(behaviour, out var a)) Sync(a);
        }

        internal static void Refresh(World world) => All.Refresh(world);

        /// <summary>after an entity was enabled or disabled</summary>
        public static void Refresh(World world, Entity host) => OnHost(world, host)?.Refresh(world);

        /// <summary>true while the behaviour should update; runs Start before its first update</summary>
        public static bool Ready(IBehaviour behaviour)
        {
            if (!ByBehaviour.TryGetValue(behaviour, out var a)) return true;
            if (a.Gone) return false;
            Sync(a);
            if (a.On && !a.Started)
            {
                a.Started = true;
                Send(a, BehaviourMessage.Start, default);
            }
            return a.On && !a.Gone && !a.Failed;
        }

        /// <summary>the end of a behaviour: OnDisable when it was enabled, OnDestroy when it woke</summary>
        public static void Release(IBehaviour behaviour) => Finish(behaviour, false);
        private static void Finish(IBehaviour behaviour, bool destroy)
        {
            if (!ByBehaviour.TryGetValue(behaviour, out var a) || a.Gone) return;
            a.Async?.Stop();
            ByBehaviour.Remove(behaviour);
            lock (LiveLock)
            {
                a.Gone = true;
                var key = (a.World, a.Host);
                if (ByHost.TryGetValue(key, out var group))
                {
                    group.Sweep();
                    if (group.Count == 0) ByHost.Remove(key);
                }
            }
            StopAllCoroutines(behaviour);
            Jage.Tweens.Tweens.KillOwnedBy(a.World, behaviour);
            if (a.On) { a.On = false; Send(a, BehaviourMessage.OnDisable, default); }
            if (a.Awoken)
            {
                if (destroy) Destroy(a);
                Send(a, BehaviourMessage.OnDestroy, default);
            }
        }

        public static void Detach(IBehaviour? behaviour)
        {
            if (behaviour == null || !ByBehaviour.ContainsKey(behaviour)) return;
            Finish(behaviour, true);
            SweepLive();
        }

        /// <summary>the first attached behaviour of a type on an entity, as TryGetComponent answers</summary>
        public static bool TryGet<T>(World world, Entity host, out T? behaviour) where T : class, IBehaviour => (behaviour = Get<T>(world, host)) != null;

        /// <summary>false once the behaviour was released or its entity destroyed</summary>
        public static bool IsAlive(object? o) => o is IBehaviour b ? ByBehaviour.TryGetValue(b, out var a) && !a.Gone && a.World.Exists(b.HostEntity) : o != null;

        /// <summary>runs the routine up to its first yield at once; null and an error when the behaviour is not active</summary>
        public static Coroutine? StartCoroutine(IBehaviour owner, IEnumerator routine)
        {
            if (!ByBehaviour.TryGetValue(owner, out var a) || a.Gone || !a.World.IsEnabled(owner.HostEntity))
            {
                Log.Error("script", "a coroutine of " + owner.GetType().FullName + " could not start: its entity is not active");
                return null;
            }
            var c = new Coroutine(a, routine);
            Resume(c);
            if (!c.IsDone) Routines.Add(c);
            return c;
        }

        public static void StopCoroutine(IBehaviour owner, Coroutine? routine) { if (routine != null && routine.Owner == owner) routine.IsDone = true; }

        public static void StopAllCoroutines(IBehaviour owner)
        {
            foreach (var c in Routines) if (c.Owner == owner) c.IsDone = true;
        }

        // to the next yield: null waits a frame, an IEnumerator runs nested, a coroutine or a scene load is waited for
        private static void Resume(Coroutine c)
        {
            var attached = c.Record;
            if (attached.Gone || attached.Failed) { c.IsDone = true; return; }
            var context = Context(attached);
            using var scope = new AwaitScope(context);
            using var running = new RunsFor(attached.Behaviour);
            try { ResumeCore(c); }
            catch (Exception e) { c.IsDone = true; context.Fail(e); }
        }

        private static void ResumeCore(Coroutine c)
        {
            if (c.Waiting != null)
            {
                if (!c.Waiting.IsDone) return;
                c.Waiting = null;
            }
            while (!c.IsDone && c.Stack.Count > 0)
            {
                var top = c.Stack.Peek();
                if (!top.MoveNext())
                {
                    c.Stack.Pop();
                    (top as IDisposable)?.Dispose();
                    continue;
                }
                switch (top.Current)
                {
                    case IEnumerator nested: c.Stack.Push(nested); continue;
                    case IFrameWait wait when !wait.IsDone: c.Waiting = wait; return;
                    case IFrameWait: continue;
                    default: return;
                }
            }
            c.IsDone = true;
        }

        public static int Count => All.Count;

        internal static void Clear(World world)
        {
            for (int i = AwaitRunners.Count - 1; i >= 0; --i)
                if (AwaitRunners[i].World == world) AwaitRunners[i].Stop();
            foreach (var c in Routines) if (c.World == world) c.IsDone = true;
            Routines.RemoveAll(c => c.IsDone);
            foreach (var a in Live.ToArray())
                if (!a.Gone && a.World == world) { Finish(a.Behaviour, true); }
            SweepLive();
            AwaitRunners.RemoveAll(r => r.World == world);
        }

        private static void SweepLive() { lock (LiveLock) All.Sweep(); }

        // a world's destructor, on whichever thread destroys it: another thread marks its behaviours gone, the script thread forgets the rest
        internal static void ForgetWorld(World world)
        {
            lock (LiveLock)
            {
                foreach (var a in Live)
                    if (a.World == world) { a.Gone = true; ByHost.Remove((world, a.Host)); }
                if (ScriptThread != 0 && Environment.CurrentManagedThreadId != ScriptThread)
                {
                    EndedElsewhere.Add(world);
                    return;
                }
            }
            ForgetNow(world);
        }

        // on the script thread, before a world could reuse an ended one's address
        private static void ForgetEndedElsewhere()
        {
            World[] ended;
            lock (LiveLock)
            {
                if (EndedElsewhere.Count == 0) return;
                ended = EndedElsewhere.ToArray();
                EndedElsewhere.Clear();
            }
            foreach (var w in ended) ForgetNow(w);
        }

#pragma warning disable JAGE0018  // once for a world that ended
        private static void ForgetNow(World world)
#pragma warning restore JAGE0018
        {
            foreach (var runner in AwaitRunners) if (runner.World == world) runner.Stop();
            AwaitRunners.RemoveAll(r => r.World == world);
            foreach (var routine in Routines) if (routine.World == world) routine.IsDone = true;
            Routines.RemoveAll(r => r.IsDone);
            SweepLive();
        }

        internal static void ClearUnit(Unit unit, World? world = null)
        {
            if (!world.HasValue) AfterLoad.RemoveAll(x => x.Unit == unit);
            Scenes.DropContinuations(unit, world);
            var attached = Live.ToArray();
            foreach (var a in attached)
                if (a.Unit == unit && (!world.HasValue || a.World == world.Value)) a.Async?.Stop();
            foreach (var a in attached)
                if (!a.Gone && a.Unit == unit && (!world.HasValue || a.World == world.Value)) { Finish(a.Behaviour, true); }
            Routines.RemoveAll(c => c.IsDone && c.Record.Unit == unit);
            SweepLive();
        }

        private static void Send(Attached a, BehaviourMessage message, in SystemContext ctx)
        {
            if (a.Failed && message != BehaviourMessage.OnDisable && message != BehaviourMessage.OnDestroy) return;
            var context = Context(a);
            using var scope = new AwaitScope(context);
            using var running = new RunsFor(a.Behaviour);
            try { a.Behaviour.Run(message, ctx); }
            catch (Exception e)
            {
                if (context.Stopped) ScriptFault.Report(a.Behaviour.GetType().FullName ?? a.Behaviour.GetType().Name, e);
                else context.Fail(e);
            }
        }

        private static void Destroy(Attached a)
        {
            var context = Context(a);
            context.Stop();
            using var scope = new AwaitScope(context);
            using var running = new RunsFor(a.Behaviour);
            try { a.Behaviour.OnDestroy(); }
            catch (Exception e) { ScriptFault.Report(a.Behaviour.GetType().FullName ?? a.Behaviour.GetType().Name, e); }
        }

        private static void Sync(Attached a)
        {
            if (a.Gone || !a.World.Exists(a.Behaviour.HostEntity)) return;
            bool active = a.World.IsEnabled(a.Behaviour.HostEntity);
            // a deactivated entity ends its behaviours' coroutines (SetActive(false))
            if (!active && a.On) StopAllCoroutines(a.Behaviour);
            if (active && !a.Awoken)
            {
                a.Awoken = true;
                Send(a, BehaviourMessage.Awake, default);
                if (a.Gone) return;
                active = a.World.IsEnabled(a.Behaviour.HostEntity);
            }
            bool on = active && a.Behaviour.Enabled;
            if (on == a.On) return;
            a.On = on;
            Send(a, on ? BehaviourMessage.OnEnable : BehaviourMessage.OnDisable, default);
        }

        // the world's behaviours ready to update: a gone entity releases its behaviours, every pending Start runs first
        private static void Gather(List<Attached> into, World world)
        {
            into.Clear();
            foreach (var a in Live) if (a.World.Equals(world)) into.Add(a);
            foreach (var a in into)
            {
                if (a.Gone) continue;
                if (!world.Exists(a.Behaviour.HostEntity)) { Finish(a.Behaviour, true); continue; }
                Ready(a.Behaviour);
            }
        }

        internal sealed class StepHost : ISystem
        {
            private readonly List<Attached> _all = new();
            private readonly AwaitRunner _runner;
            internal readonly Unit Owner;
            internal StepHost(AwaitRunner runner, Unit owner) { _runner = runner; Owner = owner; }
            internal bool Active => _runner.Hosts.Count != 0 && _runner.Hosts[0] == this;
            public void Declare(SystemBuilder b) => b.Name("Jage.Behaviours.Fixed").Group(SystemGroup.Simulation).Order(int.MaxValue / 2);

            public void OnUpdate(ref SystemContext ctx)
            {
                if (!Active) return;
                ForgetEndedElsewhere();
                _runner.BeginStep();
                RunAfterLoad();
                Gather(_all, ctx.World);
                foreach (var a in _all)
                    if (!a.Gone && a.On) Send(a, BehaviourMessage.FixedUpdate, ctx);
                _all.Clear();
                _runner.EndStep();
                SweepLive();
            }

            public void OnDestroy()
            {
                _runner.Hosts.Remove(this);
                if (_runner.Hosts.Count != 0) return;
                _runner.Simulation = default;
                if (!Live.Exists(a => !a.Gone && a.World == _runner.World)) Clear(_runner.World);
            }
        }

        private sealed class FrameHost : ISystem
        {
            private readonly List<Attached> _all = new();
            private readonly AwaitRunner _runner;
            private readonly StepHost _step;
            internal FrameHost(AwaitRunner runner, StepHost step) { _runner = runner; _step = step; }
            public void Declare(SystemBuilder b) => b.Name("Jage.Behaviours.Frame").Group(SystemGroup.Presentation).Order(int.MinValue / 2);

            public void OnUpdate(ref SystemContext ctx)
            {
                if (!_step.Active) return;
                ForgetEndedElsewhere();
                _runner.BeginFrame();
                RunAfterLoad();
                Gather(_all, ctx.World);
#if JAGE_ENGINE_SERVICES
                Rendering.CameraEvents.Poll();
#endif
                // every Update of the frame, then the Frame tween point, then LateUpdate, then the coroutines
                foreach (var a in _all)
                    if (!a.Gone && a.On) Send(a, BehaviourMessage.Update, ctx);
                Jage.Tweens.Tweens.StepFrameFromBehaviours(ctx.World, ctx);
                foreach (var a in _all)
                    if (!a.Gone && a.On) Send(a, BehaviourMessage.LateUpdate, ctx);
                for (int i = 0; i < Routines.Count; ++i)
                    if (!Routines[i].IsDone && Routines[i].World.Equals(ctx.World)) Resume(Routines[i]);
                _all.Clear();
                _runner.Frame();
                Routines.RemoveAll(c => c.IsDone);
                SweepLive();
            }

            public void OnDestroy() { }
        }
    }
}
