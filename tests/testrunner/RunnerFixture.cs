// The frame-stepped test runner's acceptance (manual chapter 22, "Test runner"): fixtures that pass, and one that fails on purpose.
using System;
using System.Collections;
using System.Collections.Generic;
using System.Text.RegularExpressions;
using Jage;
using Jage.Components;
using Jage.Input;
using Jage.Testing;

[assembly: PlayMode]
[assembly: Game(typeof(RunnerFixture.FixtureGame))]
[assembly: GameSystem(typeof(RunnerFixture.AutomaticCounter))]
[assembly: GameSystem(typeof(RunnerFixture.AutomaticCounter))]

namespace RunnerFixture
{
    [SchemaStruct("RfListEntry")] public partial struct RfListEntry { public StringId id; public int level; }
    [Component("RfSettings")] public partial struct RfSettings
    {
        [Keyed(nameof(RfListEntry.id))] public Jage.Buffer<RfListEntry> entries;
    }

    [Component("RfCounter")] public partial struct RfCounter { public int value; }

    // Adds one to every counter per base step.
    public sealed class CountSystem : ISystem
    {
        private Query _query;

        public void Declare(SystemBuilder b) => b.Name("rf-count").Write<RfCounter>();

        public void OnCreate(World world) { _query = world.Query<RfCounter>(); }

        public void OnUpdate(ref SystemContext ctx)
        {
            foreach (var row in _query.Rows<RfCounter>()) row.Item1.value += 1;
        }

        public void OnDestroy() { _query.Dispose(); }
    }

    public sealed class AutomaticCounter : ISystem
    {
        public int Updates { get; private set; }
        public void Declare(SystemBuilder b) => b.Name("rf-automatic-counter");
        public void OnCreate(World world) { }
        public void OnUpdate(ref SystemContext ctx) => ++Updates;
        public void OnDestroy() { }
    }

    public sealed class FixtureGame : IGame
    {
        public void Setup(GameSetup game)
        {
            if (!game.IsReload) game.World.Create<RfCounter>();
            game.Add(new CountSystem());
            game.Add(new RfStunFlip());
            game.Add(new RfDependencyWriter());
            game.Add(new RfDependencyReader());
            game.Add(new RfDependencyMain());
            game.Add(new TweenChunkStarter());
            game.Add(new TweenChunkBadQueueStarter());
            game.Add(new TweenChunkHoldProbe());
            game.Add(new TweenStageChunkBadStarter());
        }
    }

    public abstract class RunnerBase
    {
        public static readonly List<string> SetUps = new();
        public static readonly List<string> TearDowns = new();

        [SetUp] public void BaseSetUp() { SetUps.Clear(); SetUps.Add("base-set-up"); }

        [TearDown] public void BaseTearDown() { TearDowns.Add("base-tear-down"); }
    }

    public class RunnerPassing : RunnerBase
    {
        private static readonly HashSet<string> Combinations = new();
        private static int _repeats;

        [SetUp] public void SetUp() { SetUps.Add("set-up"); }

        [TearDown] public void TearDown() { TearDowns.Add("tear-down"); }

        [Test]
        public void PrefabEntryPaths()
        {
            Expect.Equal("entries[a%2Eb%5B%2F%5D%25.level]", KeyedAttribute.Path(nameof(RfSettings.entries), "a.b[/]%", nameof(RfListEntry.level)));
            Expect.Equal("slots[-2]", KeyedAttribute.Path("slots", -2));
            Expect.Equal("slots[18446744073709551615]", KeyedAttribute.Path("slots", ulong.MaxValue));
        }

        [Test]
        public void ExpectChecks()
        {
            Expect.Equal(5, 5L);
            Expect.Equal(5, 5.0);
            Expect.NotEqual(5, 6);
            Expect.Near(1.0, 1.0004, 0.001);
            Expect.True(true);
            Expect.False(false);
            Expect.Null(null);
            Expect.NotNull("x");
            Expect.Greater(5, 3L);
            Expect.GreaterOrEqual(3, 3.0);
            Expect.Less(1, 2.5);
            Expect.LessOrEqual(2, 2);
            Expect.InRange(5, 1, 10);
            var thrown = Expect.Throws<ArgumentException>(() => throw new ArgumentException("bad"));
            Expect.Equal("bad", thrown.Message);
            Expect.NoThrow(() => { });
            Expect.Contains(2, new[] { 1, 2, 3 });
            Expect.Contains("ell", "hello");
            Expect.NotContains(9, new[] { 1, 2 });
            Expect.Empty(new int[0]);
            Expect.NotEmpty("x");
            var same = new object();
            Expect.Same(same, same);
            Expect.NotSame(new object(), new object());
            Expect.SequenceEqual(new[] { 1, 2 }, new List<long> { 1, 2 });
            Expect.Equivalent(new[] { 1, 2, 3 }, new[] { 3, 1, 2 });
            Expect.Unique(new[] { 1, 2, 3 });
            Expect.Ordered(new[] { 1, 2, 2, 5 });
            Expect.InstanceOf<string>("x");
            Expect.NotInstanceOf<int>("x");
            Expect.StartsWith("he", "hello");
            Expect.EndsWith("lo", "hello");
            Expect.Matches("^h.l+o$", "hello");
            Expect.NotMatches("^x", "hello");
            Expect.None(new[] { 1, 2 }, x => (int)x! > 5);
            Expect.All(new[] { 1, 2 }, x => (int)x! < 5);
            Expect.Throws<ExpectationFailedException>(() => Expect.Equal(1, 2));
        }

        // the arguments convert to the parameter types: int to long and double, float to double
        [TestCase(1, 2, 3)]
        [TestCase(5, 0.5, 5)]
        [TestCase(2L, 3f, 5)]
        public void NumericCases(long a, double b, int sum) => Expect.Equal(sum, (int)(a + b));

        [TestCase("Warning", 2)]
        [TestCase("Error", 3)]
        public void EnumFromText(Severity severity, int value) => Expect.Equal(value, (int)severity);

        [Test]
        public void Combinatorial([Values(1, 2)] int a, [Values("x", "y")] string b, [Values] bool flag)
        {
            Expect.True(Combinations.Add(a + b + flag));
        }

        [Test]
        public void CombinatorialRan()
        {
            if (Combinations.Count == 0) Expect.Ignore("runs after Combinatorial");
            Expect.Equal(8, Combinations.Count);
        }

        [Test]
        public void LifecycleA_SetUpsRunBaseFirst() => Expect.SequenceEqual(new[] { "base-set-up", "set-up" }, SetUps);

        [Test]
        public void LifecycleB_TearDownsRanDerivedFirst()
        {
            if (TearDowns.Count < 2) Expect.Ignore("runs after LifecycleA");
            Expect.Equal("tear-down", TearDowns[^2]);
            Expect.Equal("base-tear-down", TearDowns[^1]);
        }

        [Test]
        [Ignore("shows an ignored test")]
        public void IgnoredByAttribute() => Expect.Fail("never runs");

        [Test]
        public void IgnoredByExpect() => Expect.Ignore("ignored while running");

        [Test]
        public void PassedEarly()
        {
            Expect.Pass("passes before the failing line");
            Expect.Fail("never reached");
        }

        [Test]
        [Repeat(3)]
        [Timeout(30000)]
        public void Repeated() { ++_repeats; }

        [Test]
        public void RepeatedRan()
        {
            if (_repeats == 0) Expect.Ignore("runs after Repeated");
            Expect.Equal(3, _repeats);
        }

        [Test]
        public void TestRunNamesAndOutput()
        {
            Expect.Equal("TestRunNamesAndOutput", TestRun.Current.Name);
            Expect.EndsWith(".RunnerPassing.TestRunNamesAndOutput", TestRun.Current.FullName);
            Expect.EndsWith(".RunnerPassing", TestRun.Current.Fixture);
            Expect.True(TestRun.World.IsValid);
            TestRun.WriteLine("written to the test's output");
        }
    }

    public class RunnerPassingControls : InputFixture
    {
        private static void Check(InputAction action, ulong step, bool held, bool pressed, bool released)
        {
            Expect.Equal(held, action.IsPressed);
            Expect.Equal(pressed, action.WasPressed);
            Expect.Equal(released, action.WasReleased);
            Expect.Equal(pressed, action.WasPressedAt(step));
            Expect.Equal(released, action.WasReleasedAt(step));
            Expect.Equal(pressed, action.WasPressedAt(step));
            Expect.False(action.WasPressedAt(step + 1));
            Expect.False(action.WasReleasedAt(step + 1));
        }

        [FrameTest]
        public IEnumerator TheTestSeesThePollItYielded()
        {
            var pad = Gamepad.AddVirtual();
            try
            {
                using var map = new InputActionMap { GamepadSlot = (int)pad.Slot };
                var action = map.Add("jump", InputActionKind.Button).Bind("<Gamepad>/buttonSouth");
                map.Enable();
                var down = new GamepadState().WithButton(GamepadButton.South);
                Expect.True(Input.Inject(pad, down));
                yield return null;
                Check(action, TestRun.Simulation.Step, true, true, false);
                Expect.True(Input.Inject(pad, down));
                yield return null;
                Check(action, TestRun.Simulation.Step, true, false, false);
                Expect.True(Input.Inject(pad, default));
                yield return null;
                Check(action, TestRun.Simulation.Step, false, false, true);
                yield return null;
                Check(action, TestRun.Simulation.Step, false, false, false);
            }
            finally { pad.RemoveVirtual(); }
        }

        [Test]
        public void EachManualPollCanDeliverANewEdge()
        {
            var pad = Gamepad.AddVirtual();
            try
            {
                using var map = new InputActionMap { GamepadSlot = (int)pad.Slot };
                var action = map.Add("jump", InputActionKind.Button).Bind("<Gamepad>/buttonSouth");
                map.Enable();
                var down = new GamepadState().WithButton(GamepadButton.South);
                for (ulong step = 1; step <= 6; ++step)
                {
                    bool held = step % 3 != 0;
                    Expect.True(Input.Inject(pad, held ? down : default));
                    Input.Update();
                    Check(action, step, held, step % 3 == 1, !held);
                }
            }
            finally { pad.RemoveVirtual(); }
        }

        private sealed class Probe : ISystem
        {
            public int Updates, Ends;
            public void Declare(SystemBuilder b) => b.Name("rf-case-probe");
            public void OnCreate(World world) { }
            public void OnUpdate(ref SystemContext ctx) => ++Updates;
            public void OnDestroy() => ++Ends;
        }

        private Probe? _previous;

        [FrameTest, Repeat(2)]
        public IEnumerator ASystemCanLeaveExplicitlyOrWithItsWorld()
        {
            if (_previous != null) Expect.Equal(1, _previous.Ends);
            Expect.Null(SystemGroups.Find(TestRun.World, typeof(Probe)));
            var first = new Probe();
            uint id = SystemGroups.Add(TestRun.World, first);
            yield return null;
            Expect.Equal(1, first.Updates);
            Expect.True(TestRun.Simulation.RemoveSystem(id));
            Expect.Equal(1, first.Ends);
            Expect.Null(SystemGroups.Find(TestRun.World, typeof(Probe)));
            var last = new Probe();
            SystemGroups.Add(TestRun.World, last);
            yield return null;
            Expect.Equal(1, first.Updates);
            Expect.Equal(1, last.Updates);
            _previous = last;
        }

        [Test]
        public void AWorldWithoutAGameExplainsHowToRunSystems()
        {
            using var empty = World.CreateWorld();
            var why = Expect.Throws<InvalidOperationException>(() => SystemGroups.Add(empty, new Probe()));
            Expect.True(why.Message.Contains("TestRun.World") && why.Message.Contains("PlayMode"));
        }
    }

    public class RunnerPassingFrames
    {
        private static int Count() => TestRun.World.GetSingleton<RfCounter>().value;

        private sealed class AutomaticOnly : IGame
        {
            public void Setup(GameSetup game) { }
        }

        private static unsafe void RegisterOnServer(World server)
        {
            var setup = new GameSetup(NetWorlds.SimulationOf(server).Handle, false, Jage.Hosting.GameRunner.Current!);
            setup.RunSetup(new AutomaticOnly());
        }

        private static void CheckCounter(World world, ulong steps)
        {
            Expect.Greater(steps, 0UL);
            int found = 0;
            foreach (var system in world.Systems)
                if (system is AutomaticCounter counter)
                {
                    ++found;
                    Expect.Equal(steps, (ulong)counter.Updates);
                }
            Expect.Equal(1, found);
        }

        [FrameTest]
        public IEnumerator AutomaticSystemsRunOnceInEachSimulation()
        {
            World server = NetWorlds.CreateServer("registration server", 60);
            RegisterOnServer(server);
            yield return null;
            yield return null;
            CheckCounter(TestRun.World, TestRun.Simulation.Step);
            CheckCounter(server, NetWorlds.SimulationOf(server).Step);
            NetWorlds.Destroy(server);
        }

        [FrameTest]
        public IEnumerator OneStepPerYield()
        {
            Expect.Equal(0, Count());
            for (int i = 0; i < 10; ++i) yield return null;
            Expect.Equal(10, Count());
        }

        [FrameTest]
        [TestCase(3)]
        [TestCase(8)]
        public IEnumerator StepsPerArgument(int steps)
        {
            for (int i = 0; i < steps; ++i) yield return null;
            Expect.Equal(steps, Count());
        }

        // 600 frames at 60 Hz are 10 s on the networked worlds' clock as well: a 30 Hz server takes 300 steps, not 299
        [FrameTest]
        public IEnumerator NetworkedWorldsFollowTheFramesExactly()
        {
            World server = NetWorlds.CreateServer("runner server", 30);
            yield return null;
            ulong first = NetWorlds.SimulationOf(server).Step;
            for (int i = 0; i < 600; ++i) yield return null;
            ulong taken = NetWorlds.SimulationOf(server).Step - first;
            NetWorlds.Destroy(server);
            Expect.Equal(300UL, taken);
        }

        // 0.5 s at 60 Hz is 30 steps
        [FrameTest]
        public IEnumerator WaitSeconds()
        {
            yield return Wait.Seconds(0.5f);
            Expect.Equal(30, Count());
            yield return Wait.Seconds(0.1f);
            Expect.Equal(36, Count());
        }

        [FrameTest]
        public IEnumerator WaitUntilWhileAndFrames()
        {
            yield return Wait.Until(() => Count() >= 7);
            Expect.Equal(7, Count());
            yield return Wait.While(() => Count() < 12);
            Expect.Equal(12, Count());
            yield return Wait.Frames(3);
            Expect.Equal(15, Count());
        }

        [FrameTest]
        public IEnumerator WaitRealSeconds()
        {
            yield return Wait.RealSeconds(0.02f);
            Expect.Greater(Count(), 0);
        }

        [FrameTest]
        public IEnumerator NestedEnumerators()
        {
            yield return Steps(5);
            Expect.Equal(5, Count());
            yield return Steps(2);
            Expect.Equal(7, Count());
        }

        [FrameTest]
        public IEnumerator LogExpectConsumesMessages()
        {
            LogExpect.Message(Severity.Error, "expected error");
            Log.Error("fixture", "expected error");
            yield return null;
            LogExpect.Message(Severity.Warning, new Regex(@"^slow frame \d+$"));
            Log.Warning("fixture", "slow frame 12");
            Log.Info("fixture", "an info message never fails a test");
            LogExpect.NoUnexpected();
            LogExpect.IgnoreFailing = true;
            Log.Error("fixture", "ignored while IgnoreFailing is set");
        }

        // the engine's own Error (persist's kv_open under a file) is a message an expectation consumes
        [Test]
        public void LogExpectConsumesEngineDiagnostics()
        {
            string file = System.IO.Path.GetTempFileName();
            LogExpect.Message(Severity.Error, new Regex("^kv_open: cannot create "));
            Expect.Null(KeyValueStore.Open(System.IO.Path.Combine(file, "store")), "a store under a file does not open");
            LogExpect.NoUnexpected();
            System.IO.File.Delete(file);
        }

        private static IEnumerator Steps(int count)
        {
            for (int i = 0; i < count; ++i) yield return null;
        }
    }

    public class RunnerPassingFrameSetUp
    {
        private static int _cooled;
        private int _prepared;

        private static int Count() => TestRun.World.GetSingleton<RfCounter>().value;

        [FixtureSetUp] public void Once() { ++_prepared; }

        [FrameSetUp] public IEnumerator WarmUp() { yield return Wait.Frames(3); }

        [FrameTearDown] public IEnumerator CoolDown() { ++_cooled; yield return null; }

        [FrameTest]
        public IEnumerator A_StartsAfterTheWarmUp()
        {
            Expect.Equal(1, _prepared);
            Expect.Equal(3, Count());
            yield return null;
            Expect.Equal(4, Count());
        }

        [FrameTest]
        public IEnumerator B_PreviousTestWasCooledDown()
        {
            Expect.Equal(1, _prepared);
            if (_cooled == 0) Expect.Ignore("runs after A_StartsAfterTheWarmUp");
            Expect.Equal(1, _cooled);
            yield break;
        }
    }

    // What a fixture set-up builds in TestRun.World is there in every test of the fixture, with one game set up in it.
    public class RunnerPassingFixtureWorld
    {
        internal static bool Closed;
        internal static World Ended;
        private World _world;
        private Entity _built, _added, _dropped;
        private AwaitProbe? _behaviour;

        private static int Count() => TestRun.World.GetSingleton<RfCounter>().value;

        [FixtureSetUp]
        public void Build()
        {
            _world = TestRun.World;
            Expect.True(_world.IsValid && World.Default == _world && Simulation.Default.IsValid);
            Expect.Equal(0, Count());
            _built = _world.Create<Transform>();
            _world.Get<Transform>(_built).position = new Vec3(1, 2, 3);
            _behaviour = Behaviours.Attach(_world, _world.Create(), new AwaitProbe());
        }

        [FixtureTearDown]
        public void Close()
        {
            Expect.True(TestRun.World == _world && _world.Exists(_built));
            Ended = _world;
            Closed = true;
        }

        [Test]
        public void A_ReadsWhatTheSetUpBuilt()
        {
            Expect.True(TestRun.World == _world && World.Default == _world);
            Expect.Equal(new Vec3(1, 2, 3), TestRun.World.Read<Transform>(_built).position);
            _added = _world.Create();
            _dropped = _world.Create();
            _world.Commands.Destroy(_dropped);  // no step follows here: the runner plays it back at the test's end
        }

        [Test]
        public void B_StartsWithTheWorldAsTheTestBeforeLeftIt()
        {
            if (_added.IsNull) Expect.Ignore("runs after A_ReadsWhatTheSetUpBuilt");
            Expect.True(_world.Exists(_built) && _world.Exists(_added));
            Expect.False(_world.Exists(_dropped));
        }

        [FrameTest]
        public IEnumerator C_TheGameAndTheBehavioursOfTheSetUpRunOnce()
        {
            int count = Count(), updates = _behaviour!.Updates;
            yield return Wait.Frames(2);
            Expect.Equal(count + 2, Count());
            Expect.True(_behaviour.Updates > updates);
        }
    }

    // Code of the game that reads World.Default in a fixture set-up gets the same world.
    public class RunnerPassingFixtureWorldByDefault
    {
        private Entity _built;

        [FixtureSetUp] public void Build() => _built = World.Default.Create();

        [Test] public void ATestReadsIt() => Expect.True(TestRun.World.Exists(_built));

        [Test]
        public void TheWorldOfTheFixtureBeforeIsGone()
        {
            if (!RunnerPassingFixtureWorld.Closed) Expect.Ignore("runs after RunnerPassingFixtureWorld");
            Expect.False(RunnerPassingFixtureWorld.Ended.IsValid);
        }
    }

    // Every test here fails; the acceptance runs them with --filter RunnerFailing and requires exit code 1.
    public class RunnerFailing
    {
        [Test] public void UnexpectedLogError() => Log.Error("fixture", "nobody expects this");

        [Test] public void UnconsumedExpectation() => LogExpect.Message(Severity.Error, "never logged");

        [Test]
        public void UnexpectedEngineError()
        {
            string file = System.IO.Path.GetTempFileName();
            KeyValueStore.Open(System.IO.Path.Combine(file, "store"));
            System.IO.File.Delete(file);
        }

        [Test] public void FailedExpect() => Expect.Equal(5, 6, "the answer is {0}", 42);

        [Test] public void ThrownException() => throw new InvalidOperationException("thrown on purpose");

        [TestCase("x")]
        public void ArgumentDoesNotFit(int number) { }

        [FrameTest]
        public IEnumerator FailedAfterAFrame()
        {
            yield return null;
            Expect.Equal(2, TestRun.World.GetSingleton<RfCounter>().value);
        }

        [FrameTest]
        public IEnumerator WaitGivesUp()
        {
            yield return Wait.Until(() => TestRun.World.GetSingleton<RfCounter>().value < 0);
        }

        [FrameTest]
        [Timeout(100)]
        public IEnumerator TimesOut()
        {
            while (true) yield return null;
        }

        [FrameTest]
        public IEnumerator YieldsSomethingElse()
        {
            yield return 42;
        }

        public static int[] NoItems => Array.Empty<int>();

        [Test]
        public void AnEmptySourceIsAnError([ValueSource(nameof(NoItems))] int n) { }
    }

    // NUnit's Assume: an assumption that holds lets the test pass, one that does not ends it inconclusive, not failed
    public class RunnerAssuming
    {
        [Test]
        public void TheAssumptionHolds() => Assume.That(() => Expect.Greater(3, 2, "three is more"));

        [Test]
        public void TheAssumptionDoesNotHold()
        {
            Assume.That(() => Expect.Equal(1, 2, "the start ship carries cannons"));
            Expect.Fail("not reached");
        }
    }

    // --project binds a project to the services: its scene loads in the test world
    public class RunnerProject
    {
        [Test]
        public void TheProjectsSceneLoads()
        {
            Expect.True(System.IO.File.Exists("project.json"), "tests run in the project folder");
            var scene = Scenes.Load(TestRun.World, "Main");
            Expect.True(scene.IsValid && scene.IsLoaded, "the scene Main of the bound project loads: " + scene.Issues);
        }
    }

    // the runner steps on a fixed clock: a scene load ends at the frame after it, never between frames by its worker's speed
    public class RunnerProjectSceneClock
    {
        [FrameTest]
        public IEnumerator ASceneLoadEndsAtTheFrameAfterItAndNeverBetweenFrames()
        {
            var load = Scenes.LoadAsync(TestRun.World, "Arena", SceneMode.Additive);
            long deadline = System.Environment.TickCount64 + 2000;
            while (!load.IsDone && System.Environment.TickCount64 < deadline) System.Threading.Thread.Sleep(10);
            Expect.False(load.IsDone, $"the load ended between frames, at its worker's speed (valid {load.Scene.IsValid}, failed {load.Failed}, loaded {load.Scene.IsLoaded})");
            yield return Wait.Frames(1);
            Expect.True(load.IsDone && load.Scene.IsLoaded, "the load is in at the frame after it");
        }
    }

    // the bound project's time.base_rate_hz is the runner's rate where the call names none: a second is 40 steps (player.project_settings)
    public class RunnerRateOfTheProject
    {
        [FrameTest]
        public IEnumerator ASecondIsTheProjectsBaseRate()
        {
            ulong before = TestRun.Simulation.Step;
            yield return Wait.Seconds(1);
            Expect.Equal(40UL, TestRun.Simulation.Step - before);
        }
    }

    // the bound project's own asset, also when --project named the project relative to the folder the command ran in
    public class RunnerOwnAsset
    {
        [Test]
        public void TheProjectsAssetReads() => Expect.Equal("notes from the asset database\n", Assets.Text(Assets.FindPath("notes.txt")));
    }

#if JAGE_ENGINE_SERVICES
    // an Ogg clip of the bound project, its package kit and Resources load under script test; every null load logs one warning naming key and reason
    public class RunnerAudioClip
    {
        [FrameTest]
        public IEnumerator TheProjectsAndThePackagesClipsLoad()
        {
            yield return null;
            Jage.Audio.AudioClip? own = Jage.Audio.AudioClip.Load(Assets.FindPath("tone.ogg"));
            Jage.Audio.AudioClip? kit = Jage.Audio.AudioClip.Load(Assets.FindPath("kit/tone.ogg"));
            Expect.NotNull(own, "the project's clip loads");
            Expect.NotNull(kit, "the package's clip loads");
            Expect.Equal(0.25f, own!.length);
            Expect.Equal(0.25f, kit!.length);
        }

        [Test]
        public void ResourcesClipLoadsAndNullLoadsLogOneWarning()
        {
            var warnings = new List<string>();
            Action<int, string, string> onLog = (sev, sub, msg) => { if (sev == 2) warnings.Add(sub + ": " + msg); };
            Application.LogReceived += onLog;
            try
            {
                Jage.Audio.AudioClip? clip = Jage.Audio.AudioClip.LoadResource("Sfx/ping");
                Expect.NotNull(clip, "the Resources clip loads");
                Expect.Greater(clip!.samples, 0);
                Expect.Equal(0, warnings.Count, "a valid Resources clip emits no warnings");

                warnings.Clear();
                Jage.Audio.AudioClip? missing = Jage.Audio.AudioClip.LoadResource("Sfx/no_such_clip");
                Expect.Null(missing, "an unknown Resources key returns null");
                Expect.Equal(1, warnings.Count, "exactly one warning for an unknown Resources key");
                Expect.Contains("Sfx/no_such_clip", warnings[0]);
                Expect.Contains("key not in the manifest", warnings[0]);

                warnings.Clear();
                Jage.Audio.AudioClip? broken = Jage.Audio.AudioClip.LoadResource("Sfx/broken");
                Expect.Null(broken, "a corrupt Resources clip returns null");
                Expect.Equal(1, warnings.Count, "exactly one warning for a corrupt clip");
                Expect.Contains("Sfx/broken", warnings[0]);
                Expect.Contains("decode failed", warnings[0]);

                warnings.Clear();
                Jage.Audio.AudioClip? empty = Jage.Audio.AudioClip.Load(default(AssetRef));
                Expect.Null(empty, "an empty AssetRef returns null");
                Expect.Equal(1, warnings.Count, "exactly one warning for an empty AssetRef");

                warnings.Clear();
                Expect.Equal(0UL, Assets.Find("0000000000009999").id);
                Expect.Equal(1, warnings.Count);
                Expect.Contains("0000000000009999", warnings[0]);

                warnings.Clear();
                Expect.Equal(0UL, Assets.FindLegacy("missing-legacy-guid").id);
                Expect.Equal(1, warnings.Count);
                Expect.Contains("missing-legacy-guid", warnings[0]);

                warnings.Clear();
                Expect.Equal(0UL, Assets.FindResource("Sfx/missing_resource").id);
                Expect.Equal(1, warnings.Count);
                Expect.Contains("Sfx/missing_resource", warnings[0]);

                warnings.Clear();
                Expect.Equal(0UL, Assets.FindPath("missing/asset.txt").id);
                Expect.Equal(1, warnings.Count);
                Expect.Contains("missing/asset.txt", warnings[0]);
            }
            finally
            {
                Application.LogReceived -= onLog;
            }
        }
    }

    // a bound project without assets.manifest.json: LoadResource returns null and logs one warning naming the key and manifest path
    public class RunnerMissingManifestAudio
    {
        [Test]
        public void MissingManifestLogsOneWarningWithPath()
        {
            var warnings = new List<string>();
            Action<int, string, string> onLog = (sev, sub, msg) => { if (sev == 2) warnings.Add(sub + ": " + msg); };
            Application.LogReceived += onLog;
            try
            {
                Jage.Audio.AudioClip? clip = Jage.Audio.AudioClip.LoadResource("Sfx/ping");
                Expect.Null(clip, "without a manifest LoadResource returns null");
                Expect.Equal(1, warnings.Count, "exactly one warning when the manifest is missing");
                Expect.Contains("Sfx/ping", warnings[0]);
                Expect.Contains("no manifest at ", warnings[0]);
                Expect.Contains("assets.manifest.json", warnings[0]);
            }
            finally
            {
                Application.LogReceived -= onLog;
            }
        }
    }
#endif

    // an asset of a package the bound project adds under the prefix kit, read through Assets.Text and Assets.Bytes as jage play reads it
    public class RunnerPackageAsset
    {
        [Test]
        public void ThePackagesAssetReads()
        {
            AssetRef greeting = Assets.FindPath("kit/greeting.txt");
            Expect.Equal("greeting from the kit\n", Assets.Text(greeting));
            Expect.Equal(22, Assets.Bytes(greeting)?.Length);
        }
    }
}

namespace RunnerFixture.BrokenScopes
{
    // a scope whose set-up throws fails every fixture under it with that reason, and its tear-down never runs
    [SetUpFixture]
    public class BrokenOpen
    {
        [FixtureSetUp]
        public void Open() => throw new InvalidOperationException("the scope would not open");

        [FixtureTearDown]
        public void Close() => throw new InvalidOperationException("closed a scope that never opened");
    }

    public class RunnerFailingBrokenOpen
    {
        [Test]
        public void NeverStarts() { }
    }
}

namespace RunnerFixture.TornScopes
{
    // a scope's tear-down runs once after the last of its fixtures, and a failure of it is a result of its own
    [SetUpFixture]
    public class TornClose
    {
        public static int Ran;

        [FixtureTearDown]
        public void Close() => throw new InvalidOperationException("the scope closed after " + Ran + " tests");
    }

    public class RunnerFailingTornOne
    {
        [Test]
        public void First() { ++TornClose.Ran; Expect.Equal(1, 2, "the first fixture of the scope"); }
    }

    public class RunnerFailingTornTwo
    {
        [Test]
        public void Second() { ++TornClose.Ran; Expect.Equal(1, 2, "the second fixture of the scope"); }
    }
}
