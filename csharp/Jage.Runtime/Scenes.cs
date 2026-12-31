// source: own, manual 11 "Runtime scene flow"
using System;
using System.Collections;
using System.Collections.Generic;
using System.Runtime.CompilerServices;
using System.Runtime.Loader;
using System.Text;
using Jage.Native;

namespace Jage
{
    /// <summary>Something a frame-stepped caller waits for frame by frame (a scene load): Jage.Testing steps until IsDone.</summary>
    public interface IFrameWait
    {
        bool IsDone { get; }
    }

    /// <summary>Coarse needs a complete view, including fine nearby objects. Whole includes the remaining fine parts.</summary>
    public enum LoadDetail : uint { Coarse, Whole }

    internal sealed class DetailWait : SceneOperation
    {
        private readonly Func<bool> _test;
        internal DetailWait(World world, Func<bool> test) : base(world) { _test = test; }
        public override bool IsDone => Abandoned || _test();
        public override float Progress => IsDone ? 1f : 0f;
    }

    /// <summary>A loaded or loading scene of a world's scene flow (chapter 11, "Runtime scene flow"); 0 is none.</summary>
    public readonly unsafe struct Scene : IEquatable<Scene>
    {
        public readonly World World;
        public readonly uint Id;
        public Scene(World world, uint id) { World = world; Id = id; }
        public bool IsValid => Id != 0;
        /// <summary>also after the scene was unloaded</summary>
        public string Name => Engine.Attached && Id != 0 ? Scenes.Text(World, Id, Engine.Api->scene_name_snapshot) : "";
        public bool IsReady(LoadDetail detail) => !IsValid || !World.IsValid || !Engine.Attached ||
            Engine.Api->load_ready(World.Checked, 1, Id, 0, 0, (uint)detail) != 0;
        public SceneOperation WaitFor(LoadDetail detail)
        {
            Scene scene = this;
            return new DetailWait(World, () => scene.IsReady(detail));
        }
        public bool IsLoaded => Engine.Attached && Id != 0 && Engine.Api->scene_state(World.Checked, Id) == Abi.JAGE_SCENE_LOADED;
        public string Issues => Engine.Attached ? Scenes.Text(World, Id, Engine.Api->scene_issues_snapshot) : "";
        public bool Equals(Scene o) => Id == o.Id && World.Equals(o.World);
        public override bool Equals(object? o) => o is Scene s && Equals(s);
        public override int GetHashCode() => (int)Id;
        public static bool operator ==(Scene a, Scene b) => a.Equals(b);
        public static bool operator !=(Scene a, Scene b) => !a.Equals(b);
    }

    /// <summary>The streamed world a World belongs to (chapter 41, "The world a game stands in"): the one the setting streaming.client.world, --stream, the editor's open world or a hosted server's settings name. Invalid where none is streamed.</summary>
    public readonly unsafe struct StreamedWorld : IEquatable<StreamedWorld>
    {
        public readonly World World;
        private readonly string? _name, _folder;
        internal readonly uint Change;
        internal StreamedWorld(World world) { World = world; }
        internal StreamedWorld(World world, uint change, string name, string folder) { World = world; Change = change; _name = name; _folder = folder; }
        public bool IsValid => Name.Length != 0;
        /// <summary>the name of its document in project.json, as world.open and --stream take it; "" for none</summary>
        public string Name => _name ?? "";
        /// <summary>that document's folder in the project, also in a build, which ships the world as packages: "scenes/harbour"; "" for none</summary>
        public string Folder => _folder ?? "";
        /// <summary>whether the ground its first step waits for is in, asked now: around the sources of a client, the guest spawn's and the warm chunks of a server. False while the World streams it no more, and while a client's chunks stand in another World</summary>
        public bool GroundReady
        {
            get
            {
                if (!IsValid || !Engine.Attached || !World.IsValid) return false;
                uint* state = stackalloc uint[3];
                return Engine.Api->scene_streamed_world(World.Checked, state, null) != 0 && state[1] != 0 && Scenes.Streamed(World) == this;
            }
        }
        public bool IsReady(uint chunk, LoadDetail detail) => IsValid && World.IsValid && Engine.Attached && Scenes.Streamed(World) == this &&
            Engine.Api->load_ready(World.Checked, 2, chunk, 0, 0, (uint)detail) != 0;
        /// <summary>Use the current world position of the Transform, including any origin shift.</summary>
        public bool IsReady(double x, double z, LoadDetail detail) => IsValid && World.IsValid && Engine.Attached && Scenes.Streamed(World) == this &&
            Engine.Api->load_ready(World.Checked, 3, 0, x, z, (uint)detail) != 0;
        public SceneOperation WaitFor(uint chunk, LoadDetail detail)
        {
            StreamedWorld source = this;
            return new DetailWait(World, () => !source.World.IsValid || Scenes.Streamed(source.World) != source || source.IsReady(chunk, detail));
        }
        /// <summary>Use the current world position of the Transform, including any origin shift.</summary>
        public SceneOperation WaitFor(double x, double z, LoadDetail detail)
        {
            StreamedWorld source = this;
            return new DetailWait(World, () => !source.World.IsValid || Scenes.Streamed(source.World) != source || source.IsReady(x, z, detail));
        }
        public bool Equals(StreamedWorld o) => World == o.World && Name == o.Name && Folder == o.Folder;
        public override bool Equals(object? o) => o is StreamedWorld s && Equals(s);
        public override int GetHashCode() => HashCode.Combine(World, Name);
        public static bool operator ==(StreamedWorld a, StreamedWorld b) => a.Equals(b);
        public static bool operator !=(StreamedWorld a, StreamedWorld b) => !a.Equals(b);
    }

    /// <summary>A scene load or unload in flight: a coroutine yields it, async code awaits it (the continuation runs in the frame it ended).</summary>
    public abstract class SceneOperation : IFrameWait
    {
        private readonly List<Action<SceneOperation>> _handlers = new();
        internal SceneOperation(World world) { World = world; }
        /// <summary>the world whose steps and frames resume what waits for it</summary>
        public World World { get; }
        // its world was destroyed before it ended: done and failed
        internal bool Abandoned { get; private set; }
        internal virtual void Abandon() => Abandoned = true;
        public abstract bool IsDone { get; }
        public abstract float Progress { get; }
        /// <summary>When false, the load stops at Ready and later loads wait behind it in the same world. Unloads have no activation hold.</summary>
        public virtual bool AllowActivation { get => true; set { } }
        /// <summary>each handler once, in the world's first step or frame after the operation ended, also one added after that</summary>
        [CalledPerEvent] public event Action<SceneOperation>? Completed
        {
            add { if (value != null) { lock (_handlers) _handlers.Add(value); Scenes.Watch(this); } }
            remove { if (value != null) lock (_handlers) _handlers.Remove(value); }
        }
        internal void RaiseCompleted()
        {
            Action<SceneOperation>[] due;
            lock (_handlers) { due = _handlers.ToArray(); _handlers.Clear(); }
            foreach (var h in due)
            {
                using var _ = GameHandlers.Scope(h);
                h(this);
            }
        }
        public SceneAwaiter GetAwaiter() => new(this);
    }

    public readonly struct SceneAwaiter : INotifyCompletion
    {
        private readonly SceneOperation _op;
        internal SceneAwaiter(SceneOperation op) { _op = op; }
        public bool IsCompleted => _op.IsDone;
        public void OnCompleted([CalledPerEvent] Action continuation) => Scenes.Continue(_op, continuation);
        public void GetResult() { }
    }

    public readonly struct SceneLoadAwaiter : INotifyCompletion
    {
        private readonly SceneLoad _load;
        internal SceneLoadAwaiter(SceneLoad load) { _load = load; }
        public bool IsCompleted => _load.IsDone;
        public void OnCompleted([CalledPerEvent] Action continuation) => Scenes.Continue(_load, continuation);
        /// <summary>the scene once it is in; an invalid scene when the load failed or was unloaded before it came in (Issues says why)</summary>
        public Scene GetResult() => _load.Failed ? new Scene(_load.World, 0) : _load.Scene;
    }

    /// <summary>A scene load in flight: IsDone once the scene is in (or failed, with the reason in Issues). An async load completes only as frames run (await it or poll IsDone across frames; never block inside one frame). A load started with allowActivation false stops at IsReady (Progress 0.9) until AllowActivation is set; the scene then comes in at the next frame, in one go.</summary>
    public sealed unsafe class SceneLoad : SceneOperation
    {
        private bool _allow;
        public Scene Scene { get; }
        internal SceneLoad(Scene scene, bool allow) : base(scene.World) { Scene = scene; _allow = allow; }
        private uint State => !Abandoned && Scene.IsValid && Engine.Attached ? Engine.Api->scene_state(Scene.World.Checked, Scene.Id) : Abi.JAGE_SCENE_NONE;
        /// <summary>True once the scene is loaded or failed. A load completes only as frames run; in a development build polling the load's state (IsDone, IsReady, Failed) of the same in-flight load more than 64 times within one frame logs one warning.</summary>
        public override bool IsDone { get { uint s = State; return s != Abi.JAGE_SCENE_LOADING && s != Abi.JAGE_SCENE_READY; } }
        public bool IsReady => State == Abi.JAGE_SCENE_READY;
        public SceneOperation WaitFor(LoadDetail detail) => Scene.WaitFor(detail);
        /// <summary>Sorted distinct asset ids in the expanded scene, including prefabs. Read after Ready or completion. Empty before preparation, on failure or after unload. Each call returns a copy.</summary>
        public AssetRef[] Assets
        {
            get
            {
                if (Abandoned || !Scene.IsValid || !Engine.Attached) return Array.Empty<AssetRef>();
                void* data = null;
                uint count = Engine.Api->scene_load_assets_snapshot(Scene.World.Checked, Scene.Id, &data);
                return NativeData.Take<AssetRef>(data, count);
            }
        }
        /// <summary>also when it was unloaded before it came in, or its world went</summary>
        public bool Failed { get { if (Abandoned || !Scene.IsValid) return true; uint s = State; return s == Abi.JAGE_SCENE_FAILED || s == Abi.JAGE_SCENE_NONE; } }
        public override float Progress => Abandoned || !Scene.IsValid ? 1f : Engine.Attached ? Engine.Api->scene_progress(Scene.World.Checked, Scene.Id) : 0f;
        /// <summary>When false, this scene stops at Ready. Later loads wait behind it in the same world. Each warns once after five seconds, naming both scenes. Set this to true or unload the held scene to resume.</summary>
        public override bool AllowActivation
        {
            get => _allow;
            set { _allow = value; if (!Abandoned && Scene.IsValid && Engine.Attached) Engine.Api->scene_allow_activation(Scene.World.Checked, Scene.Id, value ? 1 : 0); }
        }
        /// <summary>done once the load is ready to activate or ended: await load.Ready, then set AllowActivation</summary>
        public SceneOperation Ready => new ReadyWait(this);
        public string Issues => Abandoned ? "its world was destroyed" : Scene.IsValid ? Scene.Issues : Engine.Attached ? Scenes.Text(Scene.World, 0, Engine.Api->scene_issues_snapshot) : "";
        public new SceneLoadAwaiter GetAwaiter() => new(this);

        private sealed class ReadyWait : SceneOperation
        {
            private readonly SceneLoad _load;
            internal ReadyWait(SceneLoad load) : base(load.World) { _load = load; }
            internal override void Abandon() { base.Abandon(); _load.Abandon(); }
            public override bool IsDone => Abandoned || _load.IsReady || _load.IsDone;
            public override float Progress => _load.Progress;
        }
    }

    /// <summary>A scene leaving: out of play at once, its entities destroyed over frames, done when the scene is gone.</summary>
    public sealed unsafe class SceneUnload : SceneOperation
    {
        public Scene Scene { get; }
        private readonly bool _refused;
        public bool Failed => _refused || Abandoned;
        internal SceneUnload(Scene scene, bool started) : base(scene.World) { Scene = scene; _refused = !started; }
        public override bool IsDone => Failed || !Engine.Attached || Engine.Api->scene_state(Scene.World.Checked, Scene.Id) == Abi.JAGE_SCENE_NONE;
        public override float Progress => Failed || !Engine.Attached ? 1f : Engine.Api->scene_progress(Scene.World.Checked, Scene.Id);
    }

    public enum SceneMode : byte { Additive, Single }

    /// <summary>The scene documents of the project (project.json) into a world: loads, unloads, the active scene, the persistent scope, events.</summary>
    public static unsafe class Scenes
    {
        /// <summary>the events of every world's flow, raised at the first step or frame after the change: loaded, unloaded, active changed</summary>
        [CalledPerEvent] public static event Action<Scene, SceneMode>? SceneLoaded;
        [CalledPerEvent] public static event Action<Scene>? SceneUnloaded;
        [CalledPerEvent] public static event Action<Scene, Scene>? ActiveSceneChanged;
        /// <summary>a World streams another world than before (previous, now), or none (now is invalid); raised with the events above, for the world a run starts in at its first step with an invalid previous</summary>
        [CalledPerEvent] public static event Action<StreamedWorld, StreamedWorld>? StreamedWorldChanged;

        internal static void DropGameHandlers(AssemblyLoadContext? owner)
        {
            SceneLoaded = GameHandlers.Drop(SceneLoaded, owner);
            SceneUnloaded = GameHandlers.Drop(SceneUnloaded, owner);
            ActiveSceneChanged = GameHandlers.Drop(ActiveSceneChanged, owner);
            StreamedWorldChanged = GameHandlers.Drop(StreamedWorldChanged, owner);
        }

        public static SceneLoad LoadAsync(World world, string name, SceneMode mode = SceneMode.Single) => LoadAsync(world, name, mode, false, true);
        /// <summary>loadingScreen: the project's loading screen (settings.splash) covers the frames until the load ends, then fades into them; Application.LoadingProgress and LoadingStatus feed its bar and status line. A run without the splash shows none.</summary>
        public static SceneLoad LoadAsync(World world, string name, SceneMode mode, bool loadingScreen) => LoadAsync(world, name, mode, loadingScreen, true);
        /// <summary>With allowActivation false the scene stops at IsReady. Later loads wait behind it in the same world. Each warns once after five seconds, naming both scenes. Set SceneLoad.AllowActivation to true or unload the held scene to resume in request order.</summary>
        public static SceneLoad LoadAsync(World world, string name, SceneMode mode, bool loadingScreen, bool allowActivation)
        {
            uint id = 0;
            if (allowActivation) id = Load(world, name, mode, true);
            else if (Engine.Attached)
            {
                using var n = new Utf8(name, stackalloc byte[128]);
                id = Engine.Api->scene_load_held(world.Checked, n.Ptr, n.Length, mode == SceneMode.Single ? 1 : 0);
                if (id == 0) Log.Error("scene", $"scene {name}: {Text(world, 0, Engine.Api->scene_issues_snapshot)}");
            }
            var scene = new Scene(world, id);
            if (loadingScreen && scene.IsValid) Engine.Api->scene_load_screen(world.Checked, scene.Id);
            return new SceneLoad(scene, allowActivation);
        }
        public static Scene Load(World world, string name, SceneMode mode = SceneMode.Single) => new(world, Load(world, name, mode, false));

        private static uint Load(World world, string name, SceneMode mode, bool async)
        {
            if (!Engine.Attached) return 0;
            using var n = new Utf8(name, stackalloc byte[128]);
            uint id = Engine.Api->scene_load(world.Checked, n.Ptr, n.Length, mode == SceneMode.Single ? 1 : 0, async ? 1 : 0);
            if (id == 0) Log.Error("scene", $"scene {name}: {Text(world, 0, Engine.Api->scene_issues_snapshot)}");
            return id;
        }

        public static Scene Active(World world) => new(world, Engine.Attached ? Engine.Api->scene_active(world.Checked) : 0);
        /// <summary>the streamed world a World belongs to, known before its first step; asking again allocates nothing while it stays. Its chunks are no scenes: Active and Loaded answer for the scene flow alone</summary>
        public static StreamedWorld Streamed(World world)
        {
            if (!Engine.Attached) return new StreamedWorld(world);
            uint* state = stackalloc uint[3];
            if (Engine.Api->scene_streamed_world(world.Checked, state, null) == 0) return new StreamedWorld(world);
            lock (Gate) if (StreamedWorlds.TryGetValue(world, out var known) && known.Now.Change == state[0]) return known.Now;
            return TakeStreamed(world);
        }
        [PerEvent("A World streams another world than before")]
        private static StreamedWorld TakeStreamed(World world)
        {
            uint* state = stackalloc uint[3];
            byte* data = null;
            uint n = Engine.Api->scene_streamed_world(world.Checked, state, &data);
            using var owned = new NativeSnapshot(data);
            if (data == null || n == uint.MaxValue) return new StreamedWorld(world);
            int name = checked((int)state[2]);
            var now = new StreamedWorld(world, state[0], Encoding.UTF8.GetString(data, name), Encoding.UTF8.GetString(data + name, checked((int)n) - name));
            lock (Gate)
            {
                // a World comes here for each streamed world it gets: the ended ones go then
                foreach (var ended in StreamedWorlds.Keys) if (!ended.IsValid) StreamedWorlds.Remove(ended);
                StreamedWorlds[world] = (now, StreamedWorlds.TryGetValue(world, out var before) ? before.Told : new StreamedWorld(world));
            }
            return now;
        }
        public static bool SetActive(Scene scene) => Engine.Attached && Engine.Api->scene_set_active(scene.World.Checked, scene.Id) != 0;
        public static bool Unload(Scene scene) => Engine.Attached && Engine.Api->scene_unload(scene.World.Checked, scene.Id) != 0;
        public static SceneUnload UnloadAsync(Scene scene) => new(scene, Engine.Attached && Engine.Api->scene_unload_async(scene.World.Checked, scene.Id) != 0);
        public static SceneUnload UnloadAsync(World world, Scene scene) => UnloadAsync(new Scene(world, scene.Id));
        public static SceneUnload UnloadAsync(World world, string name)
        {
            foreach (var s in Loaded(world))
                if (s.Name == name && Engine.Api->scene_state(world.Checked, s.Id) != Abi.JAGE_SCENE_UNLOADING && s.Id != 1) return UnloadAsync(s);
            Log.Error("scene", $"scene {name} is not loaded");
            return new SceneUnload(new Scene(world, 0), false);
        }
        public static Scene Persistent(World world) => new(world, 1);
        /// <summary>a runtime entity into a scene (it goes when the scene unloads) or into the persistent scope</summary>
        public static bool Adopt(World world, Entity entity, Scene scene) => Engine.Attached && Engine.Api->scene_adopt(world.Checked, entity.Id, scene.Id) != 0;
        /// <summary>the entity with its children into the persistent scope: no load or unload destroys them</summary>
        public static bool KeepAcrossLoads(World world, Entity entity) => Engine.Attached && Engine.Api->scene_keep_across_loads(world.Checked, entity.Id) != 0;
        /// <summary>Drops unused prefab templates, including those made from code. Live copies, scenes, prepared loads and sequences keep their assets. Returns the number of freed templates, documents and collider meshes. The renderer frees unused assets at its next frame.</summary>
        public static int ReleaseUnusedAssets(World world) => Engine.Attached ? (int)Engine.Api->scene_release_unused(world.Checked) : 0;

        public static IReadOnlyList<Scene> Loaded(World world)
        {
            var list = new List<Scene>();
            if (!Engine.Attached) return list;
            void* data = null;
            uint n = Engine.Api->scene_list_snapshot(world.Checked, &data);
            foreach (uint id in NativeData.Take<uint>(data, n)) list.Add(new Scene(world, id));
            return list;
        }

        internal static string Text(World world, uint id, delegate* unmanaged<JageWorld*, uint, byte**, uint> fn)
        {
            byte* data = null;
            uint n = fn(world.Checked, id, &data);
            return NativeText.Take(data, n);
        }

        // per world, in request order, behind a lock: a world may be pumped or destroyed off the main thread
        private static readonly object Gate = new();
        // what Streamed answered last, and the one the event told
        private static readonly Dictionary<World, (StreamedWorld Now, StreamedWorld Told)> StreamedWorlds = new();
        private static readonly List<(SceneOperation Op, Action Continue, Unit? Owner, Behaviours.AwaitContext? Context)> Continuations = new();
        private static readonly List<SceneOperation> Watched = new();
        internal static void Continue(SceneOperation op, Action continuation)
        {
            Unit? owner = Unit.Creating;
            lock (Gate) Continuations.Add((op, continuation, owner, Behaviours.AwaitContextOf(owner)));
        }
        internal static void DropContinuations(Unit owner, World? world)
        {
            lock (Gate) Continuations.RemoveAll(c => c.Owner == owner && (!world.HasValue || c.Op.World == world.Value));
        }
        internal static void Watch(SceneOperation op) { lock (Gate) if (!Watched.Contains(op)) Watched.Add(op); }

        /// <summary>the systems that raise the events and resume awaiting code: first in each step and first in each frame; idempotent per simulation</summary>
        public static void Install(GameSetup game)
        {
            game.AddRuntime(new PumpSystem(SystemGroup.Input, "Jage.Scenes.Step"));
            game.AddRuntime(new PumpSystem(SystemGroup.Presentation, "Jage.Scenes.Frame"));
        }

        private sealed class PumpSystem : ISystem
        {
            private readonly SystemGroup _group;
            private readonly string _name;
            internal PumpSystem(SystemGroup group, string name) { _group = group; _name = name; }
            public void Declare(SystemBuilder b) => b.Name(_name).Group(_group).Order(int.MinValue);
            public void OnUpdate(ref SystemContext ctx) => Pump(ctx.World);
        }

        /// <summary>the world's events in order, then its operations' Completed handlers and awaiting continuations that ended, in request order</summary>
        public static void Pump(World world)
        {
            if (!Engine.Attached) return;
            TellStreamed(world);
            if (Engine.Api->service_available(Abi.JAGE_SERVICE_SCENES) != 0)
            {
                uint* words = stackalloc uint[64];
                uint n;
                do
                {
                    n = Engine.Api->scene_events(world.Checked, words, 64);
                    for (uint i = 0; i < n; ++i)
                    {
                        uint* e = words + i * 4;
                        var scene = new Scene(world, e[1]);
                        if (e[0] == Abi.JAGE_SCENE_EVENT_LOADED) GameHandlers.Invoke(SceneLoaded, scene, e[3] != 0 ? SceneMode.Single : SceneMode.Additive);
                        else if (e[0] == Abi.JAGE_SCENE_EVENT_UNLOADED) GameHandlers.Invoke(SceneUnloaded, scene);
                        else if (e[0] == Abi.JAGE_SCENE_EVENT_ACTIVE_CHANGED) GameHandlers.Invoke(ActiveSceneChanged, new Scene(world, e[2]), scene);
                    }
                } while (n == 16);
            }
            Resume(world, false);
        }

        private static void TellStreamed(World world)
        {
            var now = Streamed(world);
            StreamedWorld before;
            lock (Gate)
            {
                if (!StreamedWorlds.TryGetValue(world, out var known) || known.Told == now) return;
                before = known.Told;
                StreamedWorlds[world] = (now, now);
            }
            GameHandlers.Invoke(StreamedWorldChanged, before, now);
        }

        // a destroyed world's operations end as failed and what waits for them resumes now
        internal static void Forget(World world)
        {
            lock (Gate) StreamedWorlds.Remove(world);
            Resume(world, true);
        }

        private static void Resume(World world, bool abandon)
        {
            // nothing waiting allocates nothing: the pump runs every step
            lock (Gate) if (Watched.Count == 0 && Continuations.Count == 0) return;
            // the thread's kept lists while an operation waits, every frame: a resume inside a callback takes lists of its own
#pragma warning disable JAGE0018  // the thread's lists once, and lists of its own only for a resume inside a callback
            var lists = _resuming ? new ResumeLists() : (_resumeLists ??= new ResumeLists());
#pragma warning restore JAGE0018
            bool outer = !_resuming;
            _resuming = true;
            try
            {
                lock (Gate)
                {
                    foreach (var op in Watched) if (op.World == world) lists.Watched.Add(op);
                    foreach (var c in Continuations) if (c.Op.World == world) lists.Waiting.Add(c);
                }
                // asked outside the lock: IsDone calls into the engine
                foreach (var op in lists.Watched) { if (abandon) op.Abandon(); if (op.IsDone) lists.Ended.Add(op); }
                foreach (var c in lists.Waiting) { if (abandon) c.Op.Abandon(); if (c.Op.IsDone) lists.Next.Add(c); }
                if (lists.Ended.Count == 0 && lists.Next.Count == 0) return;
                lock (Gate)
                {
                    foreach (var op in lists.Ended) Watched.Remove(op);
                    foreach (var c in lists.Next) Continuations.Remove(c);
                }
                foreach (var op in lists.Ended) op.RaiseCompleted();
                foreach (var c in lists.Next)
                {
                    if (c.Owner is { Closing: true }) continue;
                    if (c.Context is { } context)
                        context.ResumeScene(c.Continue);
                    else
                    {
                        using var scope = GameHandlers.Scope(c.Continue, c.Owner);
                        c.Continue();
                    }
                }
            }
            finally
            {
                lists.Clear();
                if (outer) _resuming = false;
            }
        }

        // a resume's lists; cleared after it, so they keep no operation alive
        private sealed class ResumeLists
        {
            public readonly List<SceneOperation> Watched = new(), Ended = new();
            public readonly List<(SceneOperation Op, Action Continue, Unit? Owner, Behaviours.AwaitContext? Context)> Waiting = new(), Next = new();
            public void Clear() { Watched.Clear(); Ended.Clear(); Waiting.Clear(); Next.Clear(); }
        }
        // per thread: a world may be pumped or destroyed off the main thread
        [ThreadStatic] private static ResumeLists? _resumeLists;
        [ThreadStatic] private static bool _resuming;
    }
}
