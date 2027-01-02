// Mirrors tests/testgame/cpp/testgame.cpp step for step (manual chapter 22, "Test games").
using System;
using System.Globalization;
using Jage;

[assembly: Game(typeof(TestGame.Game))]

namespace TestGame
{
    [SchemaEnum("TgTeam")]
    public enum TgTeam : byte { Red = 0, Blue = 1 }

    [Component("TgPosition")] public partial struct TgPosition { public Vec3 value; }
    [Component("TgVelocity")] public partial struct TgVelocity { public Vec3 value; }
    [Component("TgHealth")] public partial struct TgHealth { public float hp; public float decay; }
    [Component("TgTag")] public partial struct TgTag { public TgTeam team; public byte flags; public ushort wave; }
    [Component("TgTrail")] public partial struct TgTrail { public Buffer<Vec3> points; }
    [Component("TgSpawner")]
    public partial struct TgSpawner
    {
        public uint seed;
        public uint spawned;
        public uint waves;
        public uint reserved;
        public EntityRef red;
        public EntityRef blue;
    }
    [Component("TgFleet")] public partial struct TgFleet { public TgTeam team; }

    // Declarations the parity scene does not run: the schema carriers a C# game has (a replication hint, term keys, an event); engine/scripting/tests checks the registry.
    [Component("TgLabel")]
    public partial struct TgLabel
    {
        [Replicated, Quantized(12, -50, 50)] public Vec3 place;
        public LocalizedString title;
        [AssetType("texture")] public LocalizedAsset icon;
    }
    [Event("TgHit", 2, Route = EventRoute.ServerToClients)]
    public partial struct TgHit { public EntityRef target; public float damage; public LocalizedString cause; }

    internal static class Rules
    {
        public const float Box = 50.0f;
        public const uint PerWave = 8;
        public const int Trail = 8;

        public static uint Next(ref uint s)
        {
            s = s * 1664525u + 1013904223u;
            return s >> 8;
        }

        public static void Bounce(ref float p, ref float v)
        {
            if (p > Box) { p = Box; v = -v; }
            else if (p < -Box) { p = -Box; v = -v; }
        }
    }

#if JAGE_ENGINE_SERVICES
    // engine/player/tests: a UI frame counter and a StartingIn(500) item on one element, timed by the frames' dt
    internal static class UiSchedule
    {
        private static Jage.UI.Document? _document;

        internal static void StartSchedule()
        {
            _document = new Jage.UI.Document(100, 100);
            var chip = new Jage.UI.Label("x");
            _document.Root.Add(chip);
            int frames = 0;
            chip.Schedule.Execute(() => frames++).Every(1);
#pragma warning disable JAGE0001, JAGE0018
            chip.Schedule.Execute(() => Console.WriteLine("testgame ui schedule: StartingIn(500) ran at UI frame " + frames)).StartingIn(500);
#pragma warning restore JAGE0001, JAGE0018
        }
    }

    public sealed class CoverFrames : ISystem
    {
        private int _frame;
        public void Declare(SystemBuilder b) => b.Name("tg-cover-frames").Group(SystemGroup.Presentation);

        public void OnUpdate(ref SystemContext ctx)
        {
#pragma warning disable JAGE0001, JAGE0018
            Console.WriteLine("cover frame " + _frame++ + " hidden " + Application.IsHidden);
#pragma warning restore JAGE0001, JAGE0018
        }
    }

    // engine/player/tests: a window of text built on a held frame at step 11 and the hold released at step 12 (one update can hold both)
    public sealed class HeldWindow : ISystem
    {
        private Jage.UI.Document? _window;
        private bool _released;

        public void Declare(SystemBuilder b) => b.Name("tg-held-window").Group(SystemGroup.Presentation);

        public void OnUpdate(ref SystemContext ctx)
        {
#pragma warning disable JAGE0001, JAGE0018  // the window is built once
            if (_window == null && ctx.Step >= 11)
            {
                _window = new Jage.UI.Document();
                var box = new Jage.UI.Element { Name = "held-window" };
                for (int i = 0; i < 40; ++i)
                {
                    var line = new Jage.UI.Label("Harbour " + (i * 37 + 11).ToString(System.Globalization.CultureInfo.InvariantCulture) + " tons, price " + (i * 13 + 7).ToString(System.Globalization.CultureInfo.InvariantCulture) + (i % 4 == 0 ? " \u6E2F\u3067" : ""));
                    if (i % 4 == 0) line.SetAttribute("lang", "ja");
                    box.Add(line);
                }
                _window.Root.Add(box);
                Console.WriteLine("testgame window of 40 texts built at step " + ctx.Step.ToString(System.Globalization.CultureInfo.InvariantCulture) + " hidden " + Application.IsHidden);
            }
            if (_window != null && !_released && ctx.Step >= 12)
            {
                _released = true;
                Application.ReleaseSplash();
                Console.WriteLine("testgame hold released at step " + ctx.Step.ToString(System.Globalization.CultureInfo.InvariantCulture));
            }
#pragma warning restore JAGE0001, JAGE0018
        }
    }
#endif

    public sealed class Spawn : ISystem
    {
        internal static ulong ReleaseSplashAtStep = ulong.MaxValue;  // the hooks "splash-hold", "hidden-input", "splash-hold-long"
        internal static ulong HoldAgainAtStep = ulong.MaxValue, ReleaseAgainAtStep = ulong.MaxValue;  // "ui-image-rehold"
        internal static bool CoverProbe;
        internal static ulong SceneScreenAtStep = ulong.MaxValue;    // the hook "scene-screen"
        internal static bool SkyWhenLoaded;                          // "scene-screen-sky": the update that finds the load done changes the environment
        internal static bool AirFromLoad;                            // "scene-screen-air": a sky, and from the load's end on a new air every update
        internal static int SceneScreenAtShownUpdate;                // the hook "screen-in-fade": the load at this update that is not hidden
        internal static int ActivateAfterShownUpdates;               // JAGE_TESTGAME_HOLD_FADE_UPDATES: hold the fade loading screen this many shown updates
        internal static int BuildWhenLoaded;                         // the "screen-*" hooks: this Lit variant once the load is in
        internal static ulong ActivateAtStep = ulong.MaxValue;       // "screen-long": the load waits for its activation until this step
        internal static int BuildEveryUpdate;                        // "screen-in-fade-busy": variants 1 to n, one an update once the load is in
        internal static int BuildDelay;                              // "screen-long": updates between the load's end and the build
        internal static ulong SceneFlowAtStep = ulong.MaxValue;      // the hook "scene-flow"
        internal static bool TraceHidden;                            // the hooks "splash-hold" and "hidden-input"
        internal static bool SlowFrames;                             // the hook "slow-frames"
        internal static bool QuitAfterSplash;                        // "slow-frames" and "slow-boot": the run ends 10 play updates after play_started
        internal static bool QuitWhenShown;                          // "ui-image-rehold" and "ui-window-held", without the splash: the run ends QuitUpdates updates after IsHidden turned false
        internal const int QuitUpdates = 60;
        internal const int BackstopUpdates = 600;                    // without play_started: shown updates and seconds before the run ends anyway
        internal const double BackstopSeconds = 30.0;
        private static volatile bool _playStarted;                   // the player's startup line play_started was logged
        private static bool _watching;
        internal static ulong QuitAtStep = ulong.MaxValue;           // the hook "quit-code"
        internal static ulong TempJobAtStep = ulong.MaxValue;        // the hook "temp-job"

        private double _slowSince = -1, _slept;
        private int _slowFrames, _shownUpdates, _quitUpdates, _backstopUpdates, _busy, _busyFirst;
#if JAGE_ENGINE_SERVICES
        private Entity _air;
        private int _airChanges;
#endif
        private double _backstopSince = -1;
        private bool _backstopDone;
        private SceneLoad? _screenLoad;
        private bool _screenSeen, _hiddenWas, _keyWas;

        public void Declare(SystemBuilder b) => b.Name("tg-spawn").Order(0);

        // play_started is the player's startup mark, logged after the post-fade settle window
        internal static void QuitAfterTheSplash()
        {
            QuitAfterSplash = true;
            if (_watching) return;
            _watching = true;
            Application.LogReceived += (severity, subsystem, message) =>
            {
                if (subsystem == "startup" && message.StartsWith("play_started ", StringComparison.Ordinal)) _playStarted = true;
            };
        }

        public void OnDestroy() => Game.UnhookQuitProbe();

        public void OnUpdate(ref SystemContext ctx)
        {
            // the hooks of engine/player/tests print once what the loading screen's API answers
#pragma warning disable JAGE0001, JAGE0018
            if (ReleaseSplashAtStep != ulong.MaxValue && ctx.Step <= ReleaseSplashAtStep)
            {
                // the loading screen's bar and status line while the splash is held
                Application.LoadingProgress = ctx.Step / (float)ReleaseSplashAtStep;
                Application.LoadingStatus = "Building the world";
                if (ctx.Step == ReleaseSplashAtStep / 2)
                    Console.WriteLine("testgame loading: shown " + Application.LoadingScreenShown + " progress " + Application.LoadingProgress.ToString("0.00", System.Globalization.CultureInfo.InvariantCulture) + " status " + Application.LoadingStatus);
            }
            if (ctx.Step == ReleaseSplashAtStep) Application.ReleaseSplash();
            if (ctx.Step == HoldAgainAtStep) { Application.HoldSplash(600f); Console.WriteLine("testgame hold taken again at step " + ctx.Step.ToString(System.Globalization.CultureInfo.InvariantCulture)); }
            if (ctx.Step == ReleaseAgainAtStep) { Application.ReleaseSplash(); Console.WriteLine("testgame hold released again at step " + ctx.Step.ToString(System.Globalization.CultureInfo.InvariantCulture)); }
            if (SlowFrames)
            {
                // a quarter-second frame every half second under the held splash, released after 3.5 s of them
                double now = Application.RealtimeSinceStartup;
                if (_slowSince < 0) _slowSince = now;
                if (Application.IsHidden)
                {
                    if (now - _slept > 0.25) { System.Threading.Thread.Sleep(250); _slept = Application.RealtimeSinceStartup; ++_slowFrames; }
                    if (now - _slowSince > 3.5 && _slowFrames > 0)
                    {
                        Console.WriteLine("testgame slow frames: " + _slowFrames + " long frames under the splash");
                        _slowFrames = -1;
                        Application.ReleaseSplash();
                    }
                }
            }
            if ((QuitAfterSplash ? _playStarted : QuitWhenShown && !Application.IsHidden) && ++_quitUpdates == (QuitAfterSplash ? 10 : QuitUpdates)) Application.Quit();
            if (QuitAfterSplash && !_playStarted && !_backstopDone && !Application.IsHidden)
            {
                // a start that never reaches play fails its case: neither a slow nor a fast frame pace alone ends the run early
                double now = Application.RealtimeSinceStartup;
                if (_backstopSince < 0) _backstopSince = now;
                if (++_backstopUpdates >= BackstopUpdates && now - _backstopSince >= BackstopSeconds)
                {
                    _backstopDone = true;
                    Console.WriteLine("testgame: no play_started after " + _backstopUpdates + " shown updates and " + (now - _backstopSince).ToString("0.0", CultureInfo.InvariantCulture) + " s");
                    Application.Quit();
                }
            }
            if (TraceHidden)
            {
                // when the frames stop being hidden, and whether a key of the window system reached them
                bool hidden = Application.IsHidden;
                if (hidden != _hiddenWas) Console.WriteLine("testgame hidden " + hidden + " at step " + ctx.Step);
                _hiddenWas = hidden;
                bool key = Jage.Input.Keyboard.Current[Jage.Input.Key.W].IsPressed;
                if (key && !_keyWas) Console.WriteLine("testgame key W while hidden " + hidden + " at step " + ctx.Step + " screen " + Application.LoadingScreenShown);
                _keyWas = key;
            }
            if (CoverProbe)
            {
                if (ctx.Step == 200)
                {
                    Application.ShowLoadingScreen();
                    Application.LoadingProgress = 0.5f;
                    Application.LoadingStatus = "Binding";
                }
                if (ctx.Step == 225)
                {
                    Console.WriteLine("cover bar " + (Application.LoadingProgress == 0.5f) + " " + Application.LoadingStatus);
                    Application.BeginCover();
                    Application.HideLoadingScreen();
                }
                if (ctx.Step == 236) Application.ShowLoadingScreen();
                if (ctx.Step == 242) Application.HideLoadingScreen();
                if (ctx.Step == 270) Application.EndCover();
                if (ctx.Step == 280)
                {
                    Application.ShowLoadingScreen(0.25f);
                    Application.BeginCover(0.5f);
                }
                if (ctx.Step is 210 or 226 or 235 or 237 or 265 or 271 or 300 or 340 or 375 or 430 or 465)
                    Console.WriteLine("cover step " + ctx.Step + " hidden " + Application.IsHidden + " shown " + Application.LoadingScreenShown);
                if (ctx.Step == 265) Console.WriteLine("cover reset " + (Application.LoadingProgress < 0 && Application.LoadingStatus == ""));
            }
            if (ctx.Step == SceneFlowAtStep) SceneFlow.SwitchBehindTheScreen(ctx.World);
            if (ctx.Step == TempJobAtStep) RunTempJobBatch();
            if (ctx.Step == QuitAtStep) Application.Quit(5);
            if (SceneScreenAtShownUpdate > 0 && !Application.IsHidden && ++_shownUpdates == SceneScreenAtShownUpdate)
            {
                SceneScreenAtStep = ctx.Step;
                if (ActivateAfterShownUpdates > 0) ActivateAtStep = ctx.Step + (ulong)ActivateAfterShownUpdates;
            }
            if (ctx.Step == SceneScreenAtStep)
            {
                Application.LoadingProgress = 0.5f;
                Application.LoadingStatus = "Loading Main";
                _screenLoad = Scenes.LoadAsync(ctx.World, "Main", SceneMode.Additive, loadingScreen: true, allowActivation: ActivateAtStep == ulong.MaxValue);
            }
            if (_busy > 0)
            {
                if (BuildDelay > 0) --BuildDelay;
                else if (_busy <= BuildEveryUpdate)
                {
#if JAGE_ENGINE_SERVICES
                    Presentation.BuildVariant(ctx.World, _busyFirst != 0 ? _busyFirst : _busy);
#endif
                    ++_busy;
                }
            }
#if JAGE_ENGINE_SERVICES
            if (AirFromLoad && ctx.Step == 1)
            {
                ctx.World.Create<Jage.Components.Sky>();
                _air = ctx.World.Create<Jage.Components.Weather>();
                ctx.World.Get<Jage.Components.Weather>(_air).preset = Jage.Components.WeatherPreset.Custom;
            }
            if (AirFromLoad && _screenLoad != null && _screenLoad.IsDone)
                ctx.World.Get<Jage.Components.Weather>(_air).fog_layer_density = 0.0005f + ++_airChanges * 0.00001f;
#endif
            if (_screenLoad != null && ctx.Step == ActivateAtStep) _screenLoad.AllowActivation = true;
            if (_screenLoad != null && ctx.Step > SceneScreenAtStep)
            {
#if JAGE_ENGINE_SERVICES
                if (SkyWhenLoaded && _screenLoad.IsDone)
                {
                    // as a level's start does: the ambient light of the scene that came in
                    SkyWhenLoaded = false;
                    var environment = Jage.Rendering.Environments.Of(ctx.World);
                    environment.AmbientMode = Jage.Components.AmbientMode.Flat;
                    environment.AmbientSkyColor = new Color(1f, 0.2f, 0.2f, 1f);
                    Console.WriteLine("testgame scene screen: environment changed at step " + ctx.Step + ", screen " + Application.LoadingScreenShown);
                }
#endif
                if ((BuildWhenLoaded > 0 || BuildEveryUpdate > 0) && _busy == 0 && _screenLoad.IsDone)
                {
                    Console.WriteLine("testgame scene screen: loaded at step " + ctx.Step + ", hidden " + Application.IsHidden);
                    // the next update builds, as a level's start that follows its load does
                    _busy = 1;
                    if (BuildEveryUpdate == 0) { BuildEveryUpdate = 1; _busyFirst = BuildWhenLoaded; }
                    BuildWhenLoaded = 0;
                }
                bool shown = Application.LoadingScreenShown;
                if (shown && !_screenSeen) Console.WriteLine("testgame scene screen: shown " + shown);
                if (!shown && _screenSeen && _screenLoad.IsDone)
                {
                    Console.WriteLine("testgame scene screen: gone, progress " + Application.LoadingProgress.ToString("0.00", System.Globalization.CultureInfo.InvariantCulture));
                    _screenLoad = null;
                }
                _screenSeen = _screenSeen || shown;
            }
#pragma warning restore JAGE0001, JAGE0018
            if (ctx.Step % 10 != 1) return;
            World w = ctx.World;
            Entity spawner = w.GetSingletonEntity<TgSpawner>();
            for (uint i = 0; i < Rules.PerWave; ++i)
            {
                Entity e = w.Create<TgPosition, TgVelocity, TgHealth, TgTag, TgTrail>();
                ref TgSpawner s = ref w.Get<TgSpawner>(spawner);
                uint a = Rules.Next(ref s.seed), b = Rules.Next(ref s.seed), c = Rules.Next(ref s.seed), d = Rules.Next(ref s.seed);
                w.Get<TgPosition>(e).value = new Vec3((a % 2000) * 0.05f - Rules.Box, (b % 2000) * 0.05f - Rules.Box, (c % 2000) * 0.05f - Rules.Box);
                w.Get<TgVelocity>(e).value = new Vec3((b % 400) * 0.05f - 10.0f, (c % 400) * 0.05f - 10.0f, (d % 400) * 0.05f - 10.0f);
                ref TgHealth h = ref w.Get<TgHealth>(e);
                h.hp = 5.0f + (d % 100) * 0.1f;
                h.decay = 1.0f + (a % 7) * 0.5f;
                ref TgTag t = ref w.Get<TgTag>(e);
                t.team = (a & 1u) != 0 ? TgTeam.Blue : TgTeam.Red;
                t.wave = (ushort)s.waves;
                ++s.spawned;
                Entity fleet = t.team == TgTeam.Red ? s.red : s.blue;
                w.SetParent(e, fleet);
            }
            ++w.Get<TgSpawner>(spawner).waves;
        }

        private unsafe struct TempJobBatch : IJobParallelFor
        {
            public long* Stats;

            public void Execute(int index)
            {
                uint worker = Engine.Api->jobs_current_worker();
                if (worker == uint.MaxValue)
                {
                    if (Jobs.WorkerCount > 1)
                    {
                        int spins = 0;
                        while (System.Threading.Volatile.Read(ref Stats[1]) == 0)
                        {
                            if (spins < 64) { ++spins; System.Threading.Thread.Yield(); }
                            else System.Threading.Thread.Sleep(1);
                        }
                    }
                    return;
                }
                var before = ThreadAllocations.Start();
                using var scratch = new Jage.Collections.NativeArray<int>(1, Jage.Collections.Allocator.Temp);
                scratch[0] = index;
                bool read = before.TryRead(out long delta);
                if (worker != 0)
                {
                    if (read && delta != 0) System.Threading.Interlocked.Add(ref Stats[0], delta);
                    System.Threading.Interlocked.Increment(ref Stats[1]);
                }
                System.Threading.Thread.SpinWait(200);
            }
        }

#pragma warning disable JAGE0001
        [PerEvent("Runs on the configured temporary job probe step")]
        private static unsafe void RunTempJobBatch()
        {
            long* stats = (long*)EngineMemory.Alloc(2 * sizeof(long), 16);
            stats[0] = 0;
            stats[1] = 0;
            try
            {
                Jobs.ScheduleParallelFor(new TempJobBatch { Stats = stats }, count: 256, batch: 1).Wait();
                Console.WriteLine("testgame temp-job: worker_bytes " + stats[0] + " worker_batches " + stats[1]);
            }
            finally { EngineMemory.Free(stats); }
        }
#pragma warning restore JAGE0001
    }

    // The loading-screen recipe of manual 11 ("Switching scenes behind the loading screen"), printed step by step for engine/player/tests.
    internal static class SceneFlow
    {
#pragma warning disable JAGE0001, JAGE0018
        private static void Say(string text) => Console.WriteLine("testgame scene flow: " + text);

        internal static async void SwitchBehindTheScreen(World world)
        {
            Scenes.SceneLoaded += (s, mode) => Say("event loaded " + s.Name + " " + mode);
            Scenes.SceneUnloaded += s => Say("event unloaded " + s.Name);
            Scenes.ActiveSceneChanged += (from, to) => Say("event active " + from.Name + " -> " + to.Name);
            // the camera rig stays through the switch
            Entity camera = Entity.Null;
            using (var q = world.Query<Jage.Components.Transform>())
            using (var all = q.CollectEntities(Jage.Collections.Allocator.Temp))
                foreach (var e in all.AsSpan()) if (Names.Get(world, e) == "Main Camera") camera = e;
            Say("kept " + Scenes.KeepAcrossLoads(world, camera));
            Scene old = Scenes.Active(world);
            SceneLoad load = Scenes.LoadAsync(world, "Arena", SceneMode.Additive, loadingScreen: true, allowActivation: false);
            Application.LoadingStatus = "Loading Arena";
            await load.Ready;
            Say("ready " + load.IsReady + " progress " + load.Progress.ToString("0.00", CultureInfo.InvariantCulture) + " in " + load.Scene.IsLoaded + " screen " + Application.LoadingScreenShown);
            load.AllowActivation = true;
            Scene arena = await load;
            Scenes.SetActive(arena);
            SceneUnload unload = Scenes.UnloadAsync(old);
            await unload;
            Say("done active " + Scenes.Active(world).Name + ", " + old.Name + " loaded " + old.IsLoaded + ", camera " + world.Exists(camera) + ", unload progress " + unload.Progress.ToString("0.00", CultureInfo.InvariantCulture));
        }
#pragma warning restore JAGE0001, JAGE0018
    }

    public sealed class Move : IChunkSystem
    {
        private readonly ulong _tempFromStep;

        public Move(ulong tempFromStep = ulong.MaxValue) { _tempFromStep = tempFromStep; }

        public void Declare(SystemBuilder b) => b.Name("tg-move").Order(1).Write<TgPosition>().Read<TgVelocity>().Doc("integrates the velocity into the position");

        public void Execute(ref SystemContext ctx, in Chunk chunk)
        {
            if (ctx.Step >= _tempFromStep)
            {
                using var scratch = new Jage.Collections.NativeArray<int>(1, Jage.Collections.Allocator.Temp);
                scratch[0] = chunk.Count;
            }
            float dt = ctx.DeltaTime;
            var p = chunk.Get<TgPosition>();
            var v = chunk.Read<TgVelocity>();
            for (int i = 0, rows = chunk.Count; i < rows; ++i)
            {
                if (!chunk.IsEnabled(i)) continue;
                p[i].value.x += v[i].value.x * dt;
                p[i].value.y += v[i].value.y * dt;
                p[i].value.z += v[i].value.z * dt;
            }
        }
    }

    public sealed class Bounce : IChunkSystem
    {
        public void Declare(SystemBuilder b) => b.Name("tg-bounce").Order(2).Write<TgPosition>().Write<TgVelocity>();

        public void Execute(ref SystemContext ctx, in Chunk chunk)
        {
            var p = chunk.Get<TgPosition>();
            var v = chunk.Get<TgVelocity>();
            for (int i = 0, rows = chunk.Count; i < rows; ++i)
            {
                if (!chunk.IsEnabled(i)) continue;
                Rules.Bounce(ref p[i].value.x, ref v[i].value.x);
                Rules.Bounce(ref p[i].value.y, ref v[i].value.y);
                Rules.Bounce(ref p[i].value.z, ref v[i].value.z);
            }
        }
    }

    public sealed class Decay : IChunkSystem
    {
        public void Declare(SystemBuilder b) => b.Name("tg-decay").Order(3).Write<TgHealth>();

        public void Execute(ref SystemContext ctx, in Chunk chunk)
        {
            float dt = ctx.DeltaTime;
            var h = chunk.Get<TgHealth>();
            var e = chunk.Entities;
            var cmd = ctx.Commands;
            for (int i = 0, rows = chunk.Count; i < rows; ++i)
            {
                if (!chunk.IsEnabled(i)) continue;
                h[i].hp -= h[i].decay * dt;
                if (h[i].hp <= 0.0f) cmd.Destroy(e[i]);
            }
        }
    }

    public sealed class TrailSystem : ISystem
    {
        private readonly bool _skipTemp;
        private Query _query;

        public TrailSystem(bool skipTemp = false) { _skipTemp = skipTemp; }

        public void Declare(SystemBuilder b) => b.Name("tg-trail").Order(4).Hz(10);
        public void OnCreate(World world) => _query = world.Query<TgTrail, TgPosition>();
        public void OnDestroy() => _query.Dispose();

        public void OnUpdate(ref SystemContext ctx)
        {
            // a frame arena block for scripting.parity, which checks that it goes back when the game leaves
            if (!_skipTemp)
            {
                using var appended = new Jage.Collections.NativeArray<int>(1, Jage.Collections.Allocator.Temp);
            }
            foreach (var chunk in _query.Chunks)
            {
                var t = chunk.Get<TgTrail>();
                var p = chunk.Read<TgPosition>();
                for (int i = 0, rows = chunk.Count; i < rows; ++i)
                {
                    if (!chunk.IsEnabled(i)) continue;
                    ref Buffer<Vec3> points = ref t[i].points;
                    points.Add(p[i].value);
                    if (points.Length > Rules.Trail) points.RemoveRange(0, points.Length - Rules.Trail);
                }
            }
        }
    }

    // Game code may allocate (CoreCLR amendment, decision 2): `bytes` of garbage per step, each kept `frames` steps, for the GC measurements.
    public sealed class Garbage : ISystem
    {
        private readonly byte[]?[][] _ring;
        private readonly int _bytes;
        private int _frame;

        public Garbage(int bytes, int frames) { _bytes = bytes; _ring = new byte[]?[Math.Max(1, frames)][]; }
        public void Declare(SystemBuilder b) => b.Name("tg-garbage").Order(5);

#pragma warning disable JAGE0001, JAGE0018
        public void OnUpdate(ref SystemContext ctx)
        {
            var slot = new byte[]?[Math.Max(1, _bytes / 1024)];
            for (int i = 0; i < slot.Length; ++i) slot[i] = new byte[1024];
            _ring[_frame++ % _ring.Length] = slot;
        }
#pragma warning restore JAGE0001, JAGE0018
    }

    // engine/player/tests: the game's suspension (manual 26, "Suspend and resume"): what Suspending and Resumed hear, and the first system after
    // a Resumed; Suspending saves for 1000 ms, 300 ms under "suspend-overrun" (its project's bound is 0.1 s); "suspend-slow-resume" stays 70 ms in Resumed.
    public sealed class SuspendTrace : ISystem
    {
        private static bool _resumed;
        private static bool _sawResumed;
        private static bool _quitAfterResume;
        private static Simulation? _sim;
        private static ulong _resumeFrame, _resumeSteps;  // the frame of the first system after a Resumed and the steps it ran there
        private static long _resumeFrameNs;               // the real time the simulation got for that frame
        private static long _pastSuspendMs;
        private static Action? _onSuspending;
        private static Action<double>? _onResumed;

        public static void Hook(GameSetup game, bool overrun, bool slowResume)
        {
            _resumed = false;
            _sawResumed = false;
            _quitAfterResume = !overrun;
            _resumeFrame = 0;
            _resumeSteps = 0;
            _resumeFrameNs = 0;
            _pastSuspendMs = 0;
            _sim = game.Simulation;
#pragma warning disable JAGE0001, JAGE0018
            _onSuspending = () =>
            {
                Console.WriteLine("testgame suspending " + Application.SuspendCause + " " + (Application.IsSuspended ? "suspended" : "active") + " save " + Application.SuspendSaveSeconds.ToString("R", System.Globalization.CultureInfo.InvariantCulture));
                System.Threading.Thread.Sleep(overrun ? 300 : 1000);
            };
            _onResumed = slept =>
            {
                _resumed = true;
                _sawResumed = true;
                if (slowResume) System.Threading.Thread.Sleep(70);
                Console.WriteLine("testgame resumed " + slept.ToString("R", System.Globalization.CultureInfo.InvariantCulture) + " " + (Application.IsSuspended ? "suspended" : "active") + " last " + Application.LastSleepSeconds.ToString("R", System.Globalization.CultureInfo.InvariantCulture));
            };
#pragma warning restore JAGE0001, JAGE0018
            Application.Suspending += _onSuspending;
            Application.Resumed += _onResumed;
            game.Add(new SuspendTrace());
        }

        public void Declare(SystemBuilder b) => b.Name("tg-suspend-trace").Order(1);

        // the runtime's events are static: a handler left in them would keep the game's context alive past its unload
        public void OnDestroy()
        {
#pragma warning disable JAGE0001
            if (_resumeSteps != 0)
            {
                Console.WriteLine("testgame resume frame steps " + _resumeSteps + " in " + _resumeFrameNs + " ns");
                _resumeSteps = 0;
            }
#pragma warning restore JAGE0001
            if (_onSuspending != null) Application.Suspending -= _onSuspending;
            if (_onResumed != null) Application.Resumed -= _onResumed;
            _onSuspending = null;
            _onResumed = null;
            _sim = null;
        }

#pragma warning disable JAGE0001, JAGE0018
        public void OnUpdate(ref SystemContext ctx)
        {
            ulong frame = _sim?.FrameCount ?? 0;
            if (_resumeSteps != 0)
            {
                if (frame == _resumeFrame) ++_resumeSteps;
                else
                {
                    Console.WriteLine("testgame resume frame steps " + _resumeSteps + " in " + _resumeFrameNs + " ns");
                    _resumeSteps = 0;
                    if (_quitAfterResume) Application.Quit(0);
                }
            }
            if (!_resumed)
            {
                if (_quitAfterResume && !_sawResumed && frame > 60)
                {
                    long now = System.Environment.TickCount64;
                    if (_pastSuspendMs == 0) _pastSuspendMs = now;
                    else if (now - _pastSuspendMs >= 60_000)
                    {
                        Console.WriteLine("testgame suspend-trace: Resumed never fired after frame 60");
                        Application.Quit(1);
                    }
                }
                return;
            }
            _resumed = false;
            _resumeFrame = frame;
            _resumeSteps = 1;
            _resumeFrameNs = (long)Math.Ceiling((_sim?.UnscaledFrameSeconds ?? 0) * 1e9);
            Console.WriteLine("testgame system after resume");
        }
#pragma warning restore JAGE0001, JAGE0018
    }

    // engine/scripting/tests: one system the engine reaches only by a function pointer; each run counts into TgHealth.hp
    public static unsafe class StaticOnly
    {
        private static Entity _counter;
        private static readonly byte[] Name = System.Text.Encoding.UTF8.GetBytes("tg-static\0");

        public static void Register(GameSetup game)
        {
            _counter = game.World.Create<TgHealth>();
            fixed (byte* name = Name)
            {
                var d = new Jage.Native.JageSystemDesc { name = name, group = (uint)SystemGroup.Simulation, main = &Run };
                if (Engine.Api->sim_add_system(game.Simulation.Handle, &d) == uint.MaxValue) throw new InvalidOperationException("tg-static was refused");
            }
        }

        [System.Runtime.InteropServices.UnmanagedCallersOnly]
        private static void Run(Jage.Native.JageWorld* w, Jage.Native.JageTick* t, void* user)
        {
            new World(w).Get<TgHealth>(_counter).hp += 1;
        }
    }

    // engine/player/tests: the hook "boot-order" records when OnStart runs against the boot scenes and the first OnUpdate (manual 22)
    public sealed class BootOrderProbe : ISystem
    {
        private readonly string _outFile;
        private int _createCameras;
        private int _startCameras;
        private int _startLights;
        private int _startCalls;
        private int _updatesBeforeStart;
        private int _updates;
        private bool _wrote;

        public BootOrderProbe(string outFile) { _outFile = outFile; }
        public void Declare(SystemBuilder b) => b.Name("tg-boot-order").Order(7);

        private static int CountNamed(World world, string expected)
        {
            int count = 0;
            using var q = world.Query<Jage.Components.Transform>();
            using var all = q.CollectEntities(Jage.Collections.Allocator.Temp);
            foreach (var e in all.AsSpan())
                if (Names.Get(world, e) == expected) ++count;
            return count;
        }

        public void OnCreate(World world)
        {
            _createCameras = CountNamed(world, "Main Camera");
        }

        public void OnStart(World world)
        {
            ++_startCalls;
            _updatesBeforeStart = _updates;
            _startCameras = CountNamed(world, "Main Camera");
            _startLights = CountNamed(world, "Directional Light");
        }

#pragma warning disable JAGE0001
        public void OnUpdate(ref SystemContext ctx)
        {
            ++_updates;
            if (!_wrote && _updates >= 3 && !string.IsNullOrEmpty(_outFile))
            {
                _wrote = true;
                System.IO.File.WriteAllText(_outFile,
                    $"create_cameras={_createCameras}\nstart_cameras={_startCameras}\nstart_lights={_startLights}\nstart_calls={_startCalls}\nupdates_before_start={_updatesBeforeStart}\nupdates={_updates}\n");
            }
        }
#pragma warning restore JAGE0001
    }

    // engine/player/tests: the throwing system of the hooks "system-throws" and "system-throws-quit" (manual 22, "Faults")
    public sealed class Thrower : ISystem
    {
        public const int Step = 0, Quit = 1, Destroy = 2, LateTask = 3, Start = 4;
        private readonly int _mode;
        public Thrower(int mode) { _mode = mode; }

        public void Declare(SystemBuilder b) => b.Name(_mode == Step ? "tg-throw" : _mode == Quit ? "tg-quit" : _mode == LateTask ? "tg-late-task" : _mode == Start ? "tg-start-throw" : "tg-destroy").Order(7);

        public void OnStart(World world)
        {
            if (_mode == Start) throw new InvalidOperationException("JAGE_TESTGAME_HOOK=onstart-throws");
        }

        public void OnUpdate(ref SystemContext ctx)
        {
            if (_mode == Start) Log.Error("script", "tg-start-throw OnUpdate ran after OnStart threw");
            if (_mode == Quit && ctx.Step == 20) Application.Quit(0);
            if (_mode == Step && ctx.Step == 3) throw new InvalidOperationException("JAGE_TESTGAME_HOOK=system-throws");
        }

        public void OnDestroy()
        {
            if (_mode == Destroy) throw new InvalidOperationException("JAGE_TESTGAME_HOOK=destroy-throws");
            if (_mode == LateTask) LateGate.Set();
        }

        private static readonly System.Threading.ManualResetEventSlim LateGate = new(false);

        public static async System.Threading.Tasks.Task FailLater()
        {
            await System.Threading.Tasks.Task.Yield();
            throw new InvalidOperationException("JAGE_TESTGAME_HOOK=task-throws");
        }

        // a thread pool segment still running as its game unloads: let go by OnDestroy, it throws 200 ms later
        public static async System.Threading.Tasks.Task FailAfterUnloadStarts()
        {
            await System.Threading.Tasks.Task.Yield();
            LateGate.Wait(TimeSpan.FromSeconds(30));
            System.Threading.Thread.Sleep(200);
            throw new InvalidOperationException("JAGE_TESTGAME_HOOK=task-throws-late");
        }
    }

    // engine/player/tests: a ball dropped from 10 m, its fall printed at step 20 (a built player steps physics and answers its C# calls)
    public sealed class Drop : ISystem
    {
        private Entity _ball;

        public void Declare(SystemBuilder b) => b.Name("tg-drop").Order(6);

        public void OnUpdate(ref SystemContext ctx)
        {
            World w = ctx.World;
            if (_ball == Entity.Null)
            {
                _ball = w.Create<Jage.Components.Transform, Jage.Components.RigidBody, Jage.Components.Collider>();
                w.Get<Jage.Components.Transform>(_ball).position = new Vec3(0, 10, 0);
            }
            else if (ctx.Step == 20 && Physics.TryGetState(w, _ball, out var s))
            {
#pragma warning disable JAGE0001, JAGE0018
                Console.WriteLine("testgame physics: the ball fell " + (10 - s.Position.y).ToString("F2", CultureInfo.InvariantCulture) + " m");
#pragma warning restore JAGE0001, JAGE0018
            }
        }
    }

    // engine/player/tests: rays down onto the colliders fixture's Mesh floor (z 30) and Convex floor (z 40), boxes at x -2..-1 and 1..2,
    // and onto the Mesh floors of the scene Late (z 50) and the prefab Spawned (z 60), loaded and spawned at step 1
    public sealed class ColliderRays : ISystem
    {
        public void Declare(SystemBuilder b) => b.Name("tg-collider-rays").Order(7);

        public void OnUpdate(ref SystemContext ctx)
        {
            World w = ctx.World;
            if (ctx.Step == 1)
            {
                Scenes.Load(w, "Late", SceneMode.Additive);
                w.Instantiate(Entity.Prefab("prefabs/Spawned"));
            }
            if (ctx.Step != 3) return;
            string Ray(float x, float z) => Physics.Raycast(w, new Vec3(x, 5, z), new Vec3(0, -1, 0), 10, out var hit) ? hit.Distance.ToString("F2", CultureInfo.InvariantCulture) : "none";
#pragma warning disable JAGE0001, JAGE0018
            Console.WriteLine("testgame colliders: mesh left " + Ray(-1.5f, 30) + ", mesh right " + Ray(1.5f, 30) + ", mesh gap " + Ray(0, 30) + ", hull gap " + Ray(0, 40) + ", late " + Ray(1.5f, 50) + ", spawned " + Ray(1.5f, 60));
#pragma warning restore JAGE0001, JAGE0018
        }
    }

    // engine/scripting/bindings/tests: an end-of-frame await of the game moves an entity to 4 5 6 and makes one at 7 8 9
    public sealed class EndOfFrameMover : IBehaviour
    {
        public Entity HostEntity { get; private set; }
        public void Attach(World world, Entity host) => HostEntity = host;
        public void Declare(SystemBuilder b) => b.Name("tg-end-of-frame");
        public void OnUpdate(ref SystemContext ctx) { }
        public void Run(BehaviourMessage message, in SystemContext ctx) { }

        public static void StartMover(GameSetup game)
        {
            Behaviours.Install(game);
            World w = game.World;
            var owner = Behaviours.Attach(w, w.Create(), new EndOfFrameMover());
            Entity moved = w.Create<Jage.Components.Transform>();
            w.Get<Jage.Components.Transform>(moved).rotation = Quat.Identity;
            w.Get<Jage.Components.Transform>(moved).scale = new Vec3(1, 1, 1);
            Behaviours.RunAsync(owner, wait => Move(wait, w, moved));
        }

        // engine/player/tests and engine/scripting/tests: a behaviour whose async loop still waits when its game ends (hook "await-loop")
        public static void StartLoop(GameSetup game)
        {
            Behaviours.Install(game);
            Behaviours.RunAsync(Behaviours.Attach(game.World, game.World.Create(), new EndOfFrameMover()), AwaitFrames);
        }

        private static async System.Threading.Tasks.Task AwaitFrames(FrameAwaitables wait)
        {
            while (true) await wait.NextFrame();
        }

        private static async System.Threading.Tasks.Task Move(FrameAwaitables wait, World w, Entity moved)
        {
            await wait.EndOfFrame();
            w.Get<Jage.Components.Transform>(moved).position = new Vec3(4, 5, 6);
            Entity made = w.Create<Jage.Components.Transform>();
            w.Get<Jage.Components.Transform>(made).position = new Vec3(7, 8, 9);
            w.Get<Jage.Components.Transform>(made).rotation = Quat.Identity;
            w.Get<Jage.Components.Transform>(made).scale = new Vec3(1, 1, 1);
        }
    }

#if JAGE_ENGINE_SERVICES
    public sealed class Relay : ISystem
    {
        private SequenceHandle _play;
        private bool _positioned;

        public void Declare(SystemBuilder b) => b.Name("tg-relay").Group(SystemGroup.Presentation).Order(400);
        private static void RelaySignal(string name, string payload, SequenceHandle handle)
        {
            if (name == "relay.received" && payload == "07") Log.Info("testgame", "relay.received 07");
        }
        private static void RelayFinished(SequenceHandle handle, SequenceResult result)
        {
            if (result == SequenceResult.Finished) Log.Info("testgame", "relay finished");
            if (result == SequenceResult.Skipped) Log.Info("testgame", "relay skipped");
        }
        public void OnCreate(World world)
        {
            Sequences.Signal += RelaySignal;
            Sequences.Finished += RelayFinished;
        }
        public void OnUpdate(ref SystemContext ctx)
        {
            if (_positioned) return;
            if (_play.State == SequenceState.Invalid)
            {
                using var directors = ctx.World.Query<Jage.Components.SequenceDirector>();
                foreach (var chunk in directors.Chunks)
                {
                    if (chunk.Count == 0) continue;
                    _play = Directors.Play(ctx.World, chunk.Entities[0]);
                    break;
                }
            }
            if (!_play.IsReady) return;
            var mark = Environment.GetEnvironmentVariable("JAGE_RELAY_MARK") ?? "play";
            _positioned = mark switch
            {
                "skip" => _play.Skip(),
                "play" => true,
                _ => long.TryParse(mark, NumberStyles.Integer, CultureInfo.InvariantCulture, out long ns) &&
                     _play.Pause() && _play.Seek(ns / 1e9)
            };
        }
        public void OnDestroy()
        {
            Sequences.Signal -= RelaySignal;
            Sequences.Finished -= RelayFinished;
            _play.Stop();
        }
    }
#endif

    public sealed class Game : IGame
    {
        public void Setup(GameSetup game)
        {
            if (!Imports.PluginImports.TidesModule.Registered) throw new InvalidOperationException("the entry ran Setup before it registered the module of a referenced assembly");
            // engine/scripting/tests: a game whose only code the engine calls is a static method behind a function pointer
            string? hook = Environment.GetEnvironmentVariable("JAGE_TESTGAME_HOOK");
#if JAGE_ENGINE_SERVICES
            if (hook == "ticket-office") { game.Add(new TicketOffice()); return; }
            if (hook == "sequence") { game.Add(new Relay()); return; }
#endif
            if (hook == "static-only") { StaticOnly.Register(game); return; }
            Spawn.TempJobAtStep = hook == "temp-job" ? 601UL : ulong.MaxValue;
            game.Add(new Spawn());
            game.Add(new Move(hook == "temp-chunk" ? 601UL : ulong.MaxValue));
            game.Add(new Bounce());
            game.Add(new Decay());
            game.Add(new TrailSystem(hook == "temp-chunk" || hook == "temp-job"));
#if JAGE_ENGINE_SERVICES
            var args = Application.CommandLineArgs;
            for (int i = 0; i + 2 < args.Length; ++i)
                if (args[i] == "--input-trace")
                {
                    // "steps": a fixed-step trace beside the frame's, written with it
                    StepTrace? steps = args[i + 1] == "steps" ? new StepTrace(game.Simulation) : null;
                    if (steps != null) game.Add(steps);
                    game.Add(new InputScriptTrace(args[i + 1], args[i + 2], steps));
                }
            for (int i = 0; i + 1 < args.Length; ++i)
                if (args[i] == "--world-default" && Environment.GetEnvironmentVariable("JAGE_TESTGAME_HOOK") == "world-default") game.Add(new WorldDefaultProbe(args[i + 1]));
            if (Environment.GetEnvironmentVariable("JAGE_TESTGAME_HOOK") is "missing-clip" or "missing-clip-quit")
                game.Add(new MissingClip(Environment.GetEnvironmentVariable("JAGE_TESTGAME_HOOK") == "missing-clip-quit"));
            if (Array.IndexOf(args, "--java-smoke") >= 0) JavaSmoke.Run(args);
            if (Array.IndexOf(args, "--audio-file-smoke") >= 0) game.Add(new AudioFileSmoke());
            if (hook == "ui-schedule" && !game.IsReload) UiSchedule.StartSchedule();
            if (hook is "quality-tier-high" or "quality-tier-round" or "quality-keys" or "quality-layers" && !game.IsReload) game.Add(new QualityTierProbe(hook));
            if (hook is "hardware-report" or "hardware-report-paced" && !game.IsReload) game.Add(new HardwareReportProbe(hook == "hardware-report-paced"));
            // engine/player/tests test_second_start.cpp: a render object made by Setup itself, with or without a screen
            if (hook == "material-in-setup" && new Jage.Rendering.Material("Lit").Id != 0) Log.Warning("testgame", "Setup made a material");
            // a bound screen (the player window): the ships drawn, see Presentation.cs
            if (Screen.Width > 0) game.Add(new Presentation());
#endif
            // engine/scripting/tests: a Setup that fails after adding systems, a context something keeps alive
            if (hook == "throw") throw new InvalidOperationException("JAGE_TESTGAME_HOOK=throw");
            // engine/player/tests: a Setup that does not come back, for a signal during the load
            if (hook == "setup-waits") { Log.Warning("testgame", "Setup waits"); System.Threading.Thread.Sleep(System.Threading.Timeout.Infinite); }
            if (hook == "leak") AppContext.SetData("Jage.TestGame.Leak", this);
            // any hook: JAGE_TESTGAME_QUIT_AFTER_SPLASH=1 ends the run 10 play updates after play_started
            if (Environment.GetEnvironmentVariable("JAGE_TESTGAME_QUIT_AFTER_SPLASH") == "1") Spawn.QuitAfterTheSplash();
            if (hook == "physics" && !game.IsReload) game.Add(new Drop());
            if (hook == "colliders" && !game.IsReload) game.Add(new ColliderRays());
            if (hook == "gc-pause" && !game.IsReload) GcPause.Add(game);
            if (hook == "gc-hijack" && !game.IsReload) GcPause.SpinWhileCollecting();
            if (hook == "end-of-frame" && !game.IsReload) EndOfFrameMover.StartMover(game);
#if JAGE_ENGINE_SERVICES
            // engine/build/tests: one clip loaded from a project asset, then a clean end (the built player's exit after an AudioClip.Load)
            if (hook == "audio-clip")
            {
                Jage.Audio.AudioClip? clip = Jage.Audio.AudioClip.Load(Assets.FindPath("sounds/tone.wav"));
#pragma warning disable JAGE0001, JAGE0018
                Console.WriteLine("testgame audio clip: " + (clip == null ? "none" : clip.length.ToString("F2", CultureInfo.InvariantCulture) + " s"));
#pragma warning restore JAGE0001, JAGE0018
            }
#endif
            // engine/player/tests: a system that throws at step 3 (with "system-throws-quit" a clean Application.Quit(0) at step 20),
            // one whose OnDestroy throws, a task that throws with nothing awaiting it (with "task-throws-late" while its game unloads)
            if (hook == "boot-order") game.Add(new BootOrderProbe(Environment.GetEnvironmentVariable("JAGE_BOOT_ORDER_OUT") ?? ""));
            if (hook == "onstart-throws") game.Add(new Thrower(Thrower.Start));
            if (hook == "system-throws" || hook == "system-throws-quit") game.Add(new Thrower(Thrower.Step));
            if (hook == "system-throws-quit") game.Add(new Thrower(Thrower.Quit));
            if (hook == "destroy-throws") game.Add(new Thrower(Thrower.Destroy));
            if (hook == "await-loop") EndOfFrameMover.StartLoop(game);
            if (hook == "task-throws") _ = Thrower.FailLater();
            if (hook == "task-throws-late") { game.Add(new Thrower(Thrower.LateTask)); _ = Thrower.FailAfterUnloadStarts(); }
            // engine/player/tests: the splash held while the game boots, let go at step 60, 100 or 300 or never ("splash-timeout": its 0.25 s run out)
            if (hook == "splash-hold") { Application.HoldSplash(); Spawn.ReleaseSplashAtStep = 60; Spawn.TraceHidden = true; }
            if (hook == "hidden-input") { Application.HoldSplash(); Spawn.ReleaseSplashAtStep = 100; Spawn.TraceHidden = true; }
            if (hook == "splash-hold-long") { Application.HoldSplash(); Spawn.ReleaseSplashAtStep = 300; }
            if (hook == "slow-frames") { Application.HoldSplash(); Spawn.SlowFrames = true; Spawn.QuitAfterTheSplash(); }
            if (hook == "splash-timeout") Application.HoldSplash(0.25f);
            // engine/player/tests: the pattern for a UI built in the first frames: held at boot with its own timeout, the window shown on
            // a held frame (step 11), the release one update later (step 12)
#if JAGE_ENGINE_SERVICES
            if (hook == "cover-frames") game.Add(new CoverFrames());
            if (hook == "ui-window-held") { Application.HoldSplash(120f); game.Add(new HeldWindow()); Spawn.QuitWhenShown = true; }
#endif
            if (hook == "ui-cover-key") Spawn.TraceHidden = true;
            if (hook == "ui-image-rehold")
            {
                // the second hold lasts JAGE_TESTGAME_REHOLD_STEPS steps (180 by default), and the run ends Spawn.QuitUpdates updates after play began
                ulong steps = ulong.TryParse(System.Environment.GetEnvironmentVariable("JAGE_TESTGAME_REHOLD_STEPS"), out ulong n) ? n : 180;
                Application.HoldSplash(600f);
                Spawn.ReleaseSplashAtStep = 12;
                Spawn.HoldAgainAtStep = 14;
                Spawn.ReleaseAgainAtStep = 14 + steps;
                Spawn.QuitWhenShown = true;
            }
            // the load outlasts the 2 s of logos by a second on any machine, and a scene load in play asks for the loading screen
            if (hook == "slow-boot") { System.Threading.Thread.Sleep(3000); Spawn.QuitAfterTheSplash(); }
            if (hook == "play-covers") Spawn.CoverProbe = true;
            if (hook == "scene-screen" || hook == "scene-screen-sky") Spawn.SceneScreenAtStep = 200;
            if (hook == "scene-screen-sky") Spawn.SkyWhenLoaded = true;
            if (hook == "scene-screen-air") { Spawn.SceneScreenAtStep = 200; Spawn.AirFromLoad = true; }
#if JAGE_ENGINE_SERVICES
            if (hook == "late-build") { Presentation.LateBuildFirst = 3; Presentation.LateBuildSecond = 9; }
            if (hook == "stream-meshes") Presentation.StreamMeshes = 200;
            if (hook == "shown-build") Presentation.BuildWhenShown = true;
            if (hook == "emission-late" || hook == "alpha-late") { Presentation.SwitchAtPlayUpdate = 15; Presentation.SwitchAlpha = hook == "alpha-late"; }
            if (hook == "outline-late" || hook == "lit-width-late") { Presentation.SwitchAtPlayUpdate = 15; Presentation.SwitchOutline = true; }
            if (hook == "clip-late") { Presentation.SwitchAtPlayUpdate = 15; Presentation.SwitchClip = true; }
            if (hook == "graph-late") { Presentation.SwitchAtPlayUpdate = 15; Presentation.SwitchGraph = true; }
            if (hook == "upload-in-play") { Presentation.SwitchAtPlayUpdate = 15; Presentation.SwitchUploads = true; }
            if (hook == "small-textures-in-play") { Presentation.SwitchAtPlayUpdate = 15; Presentation.SwitchSmallTextures = true; }
            if (hook == "script-render-objects") game.Add(new ScriptRenderObjectsProbe());
            // services.reload_ui and units_ui: probe-doc-n, probe-map-n (its BindingsChanged makes probe-bound-doc-n) and a glyph set
            if (hook == "ui-and-map-in-setup")
            {
                int n = (System.AppContext.GetData("jage.testgame.ui-probes") as int? ?? 0) + 1;
                System.AppContext.SetData("jage.testgame.ui-probes", n);
                string number = n.ToString(CultureInfo.InvariantCulture);
                new Jage.UI.Document().Root.Name = "probe-doc-" + number;
                var map = new Jage.Input.InputActionMap("probe-map-" + number);
                map.Add("jump", Jage.Input.InputActionKind.Button);
                map.BindingsChanged += _ => { new Jage.UI.Document().Root.Name = "probe-bound-doc-" + number; };
                // the n-th game's Changed records the set in use; the first game sets keyboard-mouse, the others letters
                Jage.Input.InputGlyphSets.Changed += () =>
                {
                    System.AppContext.SetData("jage.testgame.glyph-changed-" + number, Jage.Input.InputGlyphSets.Current(Jage.Input.InputDeviceClass.GamepadLetters).Name);
                    System.AppContext.SetData("jage.testgame.glyph-changes-" + number, (System.AppContext.GetData("jage.testgame.glyph-changes-" + number) as int? ?? 0) + 1);
                };
                Jage.Input.InputGlyphSets.Use(Jage.Input.InputDeviceClass.GamepadLetters, Jage.Input.InputGlyphSet.Builtin(n == 1 ? "keyboard-mouse" : "letters"));
            }
            if (hook == "units-event-and-tween") UnitsProbe.EventAndTween(game);
            if (hook == "units-nested") UnitsProbe.Nested(game);
            if (hook == "units-tween-across-reload") UnitsProbe.TweenAcrossReload(game);
            if (hook == "every-static-handler") StaticHandlersProbe.SubscribeAll(new StaticHandlersProbe(), game);
            if (hook == "async-capture-in-play") game.Add(new AsyncCaptureInPlayProbe(Environment.GetEnvironmentVariable("JAGE_TESTGAME_CAPTURE_DIR") ?? ""));
            if (hook == "prefab-in-play" || hook == "prefab-in-play-screen")
                game.Add(new PrefabInPlayProbe(hook == "prefab-in-play-screen", Environment.GetEnvironmentVariable("JAGE_TESTGAME_PREFAB_PATH") ?? "prefabs/JoinShip", Environment.GetEnvironmentVariable("JAGE_TESTGAME_PREFAB_SUMMARY") ?? ""));
            if (hook == "mesh-in-play" || hook == "mesh-in-play-screen") game.Add(new MeshInPlayProbe(Environment.GetEnvironmentVariable("JAGE_TESTGAME_PREFAB_SUMMARY") ?? "", hook == "mesh-in-play-screen"));
#endif
            if (hook == "boot-screen") Spawn.SceneScreenAtStep = 1;
            if (hook == "screen-early") { Spawn.SceneScreenAtStep = 5; Spawn.BuildWhenLoaded = 4; }
            if (hook == "screen-long") { Spawn.SceneScreenAtStep = 5; Spawn.ActivateAtStep = 40; Spawn.BuildWhenLoaded = 6; Spawn.BuildDelay = 3; }
            if (hook == "screen-in-fade") { Spawn.SceneScreenAtShownUpdate = 15; Spawn.BuildWhenLoaded = 4; }
            if (hook == "screen-in-fade-busy" || hook == "screen-in-fade-key") { Spawn.SceneScreenAtShownUpdate = 3; Spawn.BuildEveryUpdate = 15; Spawn.TraceHidden = hook == "screen-in-fade-key"; }
            if (hook == "scene-flow") Spawn.SceneFlowAtStep = 200;
            // engine/player/tests: the game's end (manual 26, "Quit and close"): what Application.CloseRequested and Ending hear
            if (hook != null && hook.StartsWith("quit-", StringComparison.Ordinal)) HookQuitProbe(hook);
            if (hook == "suspend-trace" || hook == "suspend-overrun" || hook == "suspend-slow-resume") SuspendTrace.Hook(game, hook == "suspend-overrun", hook == "suspend-slow-resume");
            // engine/build/tests: a built player is a development build only from jage build --development
#pragma warning disable JAGE0001, JAGE0018
            if (hook == "debug-build") Console.WriteLine("testgame debug build: " + (Application.IsDebugBuild ? "true" : "false"));
            if (hook == "debug-build") PrintTerms();
            if (hook == "debug-build") Console.WriteLine("testgame version: " + Application.Version);
            if (hook == "debug-build") Console.WriteLine("testgame occlusion " + Quality.Get("culling.occlusion"));
            if (hook == "debug-build") Console.WriteLine("testgame loose file: " + System.IO.File.ReadAllText(System.IO.Path.Combine(Application.LooseDataPath, "water", "application.txt")));
            // engine/player/tests, engine/build/tests: the .NET runtime's debugger pipes and diagnostic port of this process (manual 22, "Diagnostics")
            if (hook == "clr-endpoints") Console.WriteLine("testgame clr endpoints: " + ClrEndpoints());
            // engine/scripting/tests: the GC configuration variables the runtime started with (manual 22, "GC configuration per platform profile")
            if (hook == "gc-config") { GC.Collect(0, GCCollectionMode.Forced, true); int g0Before = GC.CollectionCount(0); byte[]? keep = null; for (int i = 0; i < 48 * 1024; ++i) System.Threading.Volatile.Write(ref keep, new byte[1024]); int g0Delta = GC.CollectionCount(0) - g0Before; Console.WriteLine(FormattableString.Invariant($"testgame gc-config: gen0_48m={g0Delta} max_budget={GC.GetConfigurationVariables()["GCGen0MaxBudget"]} server={System.Runtime.GCSettings.IsServerGC} env_gen0={Environment.GetEnvironmentVariable("DOTNET_GCgen0size") ?? ""} keep={keep?.Length ?? 0} one_segment={LargeArraysInOneSegment()} no_gc_region={NoGcRegionStarts()}")); }
            // engine/player/tests: the game's folders as it reads them (manual 04, "Application")
            if (hook == "app-paths") Console.WriteLine("testgame paths: data=" + Application.DataPath + " loose=" + Application.LooseDataPath);
            // engine/player/tests: the safe area jage play --safe-insets simulates (manual 26, "Simulated safe area")
            if (hook == "safe-area") { Rect safe = Screen.SafeArea; Console.WriteLine(FormattableString.Invariant($"testgame safe area: {safe.x} {safe.y} {safe.width} {safe.height} of {Screen.Width}x{Screen.Height}")); }
#pragma warning restore JAGE0001, JAGE0018
            // engine/player/tests: the frame rate the game asks for ("target-rate-40" is 40 frames a second; manual 26, "Frame pacing without a window")
            if (hook != null && hook.StartsWith("target-rate-", StringComparison.Ordinal)) Application.TargetFrameRate = int.Parse(hook.Substring("target-rate-".Length), System.Globalization.CultureInfo.InvariantCulture);
            // engine/scripting/tests: what the default world answers in Setup, as bits of a TgTag (default_world)
            if (hook == "default-world") ProbeDefaultWorld(game);
            if (hook == "label")
            {
                Entity e = game.World.Create<TgLabel>();
                ref TgLabel l = ref game.World.Get<TgLabel>(e);
                l.title = EngineMemory.Term("menu.start");
                l.icon = EngineMemory.AssetTerm("icons.logo");
            }
            // engine/editor/tests: a server and a client world over the loopback that live until the unit unloads
            if (hook == "net" && !game.IsReload)
            {
                World server = NetWorlds.CreateServer("testgame server");
                World client = NetWorlds.CreateClient("testgame client");
                if (NetWorlds.Listen(server, "loopback") == 0 || !NetWorlds.Connect(client, "loopback")) throw new InvalidOperationException("JAGE_TESTGAME_HOOK=net: no loopback session");
            }
            if (int.TryParse(Environment.GetEnvironmentVariable("JAGE_TESTGAME_HOLD_FADE_UPDATES"), out int holdFade) && holdFade > 0)
            {
                Spawn.SceneScreenAtShownUpdate = 1;
                Spawn.ActivateAfterShownUpdates = holdFade;
            }
            if (int.TryParse(Environment.GetEnvironmentVariable("JAGE_TESTGAME_GARBAGE_BYTES"), out int garbage) && garbage > 0) game.Add(new Garbage(garbage, int.TryParse(Environment.GetEnvironmentVariable("JAGE_TESTGAME_GARBAGE_FRAMES"), out int frames) ? frames : 60));
            if (!game.IsReload)
            {
                StartFleet(game.World);
                Plugin.Ask();
                CryptoAnswers.Ask();
                NewValues.Ask();
            }
        }

#pragma warning disable JAGE0001, JAGE0018
        // three 60 MiB arrays in a row: the heap's first segments held them, so the runtime's card table did not grow
        private static bool LargeArraysInOneSegment()
        {
            const int Bytes = 60 << 20;
            var arrays = new byte[3][];
            var at = new long[3];
            for (int i = 0; i < arrays.Length; ++i)
            {
                arrays[i] = GC.AllocateUninitializedArray<byte>(Bytes);
                at[i] = System.Runtime.InteropServices.Marshal.UnsafeAddrOfPinnedArrayElement(arrays[i], 0).ToInt64();
            }
            GC.KeepAlive(arrays);
            return at[1] - at[0] is >= Bytes and < Bytes + 4096 && at[2] - at[1] is >= Bytes and < Bytes + 4096;
        }

        private static bool NoGcRegionStarts()
        {
            try { return Gc.BeginNoGcRegion(Gc.NoGcRegionBytes); }
            catch (ArgumentOutOfRangeException) { return false; }
            finally { Gc.EndNoGcRegion(); }
        }

        private static string ClrEndpoints()
        {
            string pid = Environment.ProcessId.ToString(CultureInfo.InvariantCulture);
            string folder = OperatingSystem.IsWindows() ? @"\\.\pipe\" : System.IO.Path.GetTempPath();
            var found = new System.Collections.Generic.List<string>();
            foreach (string path in System.IO.Directory.EnumerateFileSystemEntries(folder))
            {
                string name = System.IO.Path.GetFileName(path);
                foreach (string kind in new[] { "dotnet-diagnostic-", "clr-debug-pipe-" })
                    if (name == kind + pid || name.StartsWith(kind + pid + "-", StringComparison.Ordinal)) found.Add(kind + "<pid>" + name.Substring(kind.Length + pid.Length));
            }
            found.Sort(StringComparer.Ordinal);
            return found.Count == 0 ? "none" : string.Join(" ", found);
        }

        // engine/build/tests: the project's terms in English and German, as a built player finds them
        private static void PrintTerms()
        {
            LocalizationManager loc = LocalizationManager.Current;
            string line = "testgame terms:";
            foreach (string language in new[] { "en", "de" })
                line += " " + language + (loc.SetLanguage(language, persist: false) ? "" : "?") + " " + loc.Localize("menu.start") + " | " + loc.Localize("menu.quit") + ";";
            Console.WriteLine(line);
#if JAGE_ENGINE_SERVICES
            // a document's loc binding follows the project's localisation and its language switch
            var document = new Jage.UI.Document(200, 100);
            string bound = "testgame document terms:";
            if (!document.Load("<UI><Label name=\"start\" loc=\"menu.start\" text=\"markup\"/></UI>")) bound += " not loaded";
            foreach (string language in new[] { "en", "de" })
            {
                loc.SetLanguage(language, persist: false);
                document.Update();
                bound += " " + language + " " + (document.Root.Find<Jage.UI.Label>("start")?.Text ?? "none") + ";";
            }
            // a text the game writes again after the binding changed it natively is written, not skipped as the one it wrote last
            if (document.Root.Find<Jage.UI.Label>("start") is Jage.UI.Label label)
            {
                label.Text = "own";
                loc.SetLanguage("en", persist: false);
                document.Update();
                label.Text = "own";
                bound += " again " + label.Text + ";";
            }
            document.Destroy();
            Console.WriteLine(bound);
#endif
        }

        // Hooks: "quit-save" allows every ask, "quit-refuse" refuses two, "quit-code" quits with 5 at step 15, "quit-first" as the game starts, "quit-hidden" holds the splash, "quit-hang" hangs in Ending.
        private static void HookQuitProbe(string hook)
        {
            int asks = 0, quits = 0;
            _probeAsked = () =>
            {
                bool allowed = hook != "quit-refuse" || ++asks > 2;
                Console.WriteLine("testgame close-requested " + Application.QuitReason + (allowed ? " allowed" : " refused"));
                return allowed;
            };
            _probeEnding = () =>
            {
                Console.WriteLine("testgame ending " + Application.QuitReason + " " + ++quits);
                if (hook == "quit-hang") System.Threading.Thread.Sleep(600000);
            };
            Application.CloseRequested += _probeAsked;
            Application.Ending += _probeEnding;
            if (hook == "quit-hang") Application.QuitGraceSeconds = 1;
            if (hook == "quit-code") Spawn.QuitAtStep = 15;
            if (hook == "quit-first") Application.Quit(5);
            if (hook == "quit-hidden") { Application.HoldSplash(); Spawn.ReleaseSplashAtStep = 300; }
        }
#pragma warning restore JAGE0001, JAGE0018

        private static Func<bool>? _probeAsked;
        private static Action? _probeEnding;

        internal static void UnhookQuitProbe()
        {
            if (_probeAsked != null) Application.CloseRequested -= _probeAsked;
            if (_probeEnding != null) Application.Ending -= _probeEnding;
            _probeAsked = null;
            _probeEnding = null;
        }

        // 1 the game's world, 2 its simulation, 4 the only world the game runs, 8 a binding over it wins, 16 its end gives the game's world back
        private static void ProbeDefaultWorld(GameSetup game)
        {
            World mine = game.World;
            int bits = 0;
            if (World.Default == mine) bits |= 1;
            if (Simulation.Default.Equals(game.Simulation)) bits |= 2;
            if (NetWorlds.Every.Count == 1) bits |= 4;
            World other = World.CreateWorld();
            World.Default = other;
            if (World.Default == other) bits |= 8;
            World.Default = default;
            if (World.Default == mine) bits |= 16;
            other.DestroyWorld();
            Entity e = mine.Create<TgTag>();
            ref TgTag t = ref mine.Get<TgTag>(e);
            t.flags = (byte)bits;
            t.wave = (ushort)NetWorlds.Every.Count;
        }

        private static void StartFleet(World w)
        {
            Entity red = w.Create<TgFleet>();
            w.Get<TgFleet>(red).team = TgTeam.Red;
            Entity blue = w.Create<TgFleet>();
            w.Get<TgFleet>(blue).team = TgTeam.Blue;
            Entity spawner = w.Create<TgSpawner>();
            ref TgSpawner s = ref w.Get<TgSpawner>(spawner);
            s.seed = 12345;
            s.red = red;
            s.blue = blue;
        }
    }
}
