using System;
using System.Collections;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.Reflection;
using System.Runtime.ExceptionServices;
using System.Text;
using System.Threading.Tasks;
using Jage.Collections;
using Jage.Hosting;

namespace Jage.Testing
{
    internal enum Status { Passed, Failed, Ignored, Inconclusive }

    internal sealed record Result(string Name, Status Status, double Milliseconds, string Message, string Output);

    // How one test ended: the first non-pass outcome wins, further failures add to the message.
    internal sealed class Outcome
    {
        private readonly StringBuilder _message = new();

        internal Status Status { get; private set; } = Status.Passed;

        // Expect.Pass ended the test, the tear-down still runs
        internal bool Stopped { get; set; }

        internal string Message => _message.ToString();

        internal bool Continues => Status == Status.Passed && !Stopped;

        // reflection wraps what a constructor or a method throws
        internal static Exception Unwrap(Exception e)
        {
            while (e is TargetInvocationException && e.InnerException != null) e = e.InnerException;
            return e;
        }

        internal void Add(Exception e, string? phase)
        {
            e = Unwrap(e);
            switch (e)
            {
                case PassException pass:
                    if (Status == Status.Passed) { Stopped = true; Note(pass.Message); }
                    break;
                case IgnoreException ignore:
                    if (Status == Status.Passed) { Status = Status.Ignored; Note(ignore.Message); }
                    break;
                case InconclusiveException inconclusive:
                    if (Status == Status.Passed) { Status = Status.Inconclusive; Note(inconclusive.Message); }
                    break;
                default:
                    Fail(Describe(e, phase));
                    break;
            }
        }

        internal void Fail(string text)
        {
            Status = Status.Failed;
            Note(text);
        }

        private void Note(string text)
        {
            if (text.Length == 0) return;
            if (_message.Length != 0) _message.Append('\n');
            _message.Append(text);
        }

        internal static string Describe(Exception e, string? phase)
        {
            string head = phase == null ? "" : phase + " failed: ";
            if (e is not ExpectationFailedException) return head + WithoutRunnerFrames(e.ToString());
            foreach (string raw in (e.StackTrace ?? "").Split('\n'))
            {
                string line = raw.Trim();
                if (line.Length != 0 && !line.StartsWith("at Jage.Testing.", StringComparison.Ordinal)) return head + e.Message + "\n" + line;
            }
            return head + e.Message;
        }

        // the exception text without the runner's own and reflection's stack frames
        private static string WithoutRunnerFrames(string text)
        {
            var kept = new StringBuilder();
            foreach (string raw in text.Split('\n'))
            {
                string line = raw.TrimEnd('\r');
                string frame = line.TrimStart();
                if (frame.StartsWith("at Jage.Testing.", StringComparison.Ordinal) || frame.StartsWith("at System.Reflection.", StringComparison.Ordinal) || frame.StartsWith("--- End of stack trace", StringComparison.Ordinal)) continue;
                kept.Append(kept.Length == 0 ? "" : "\n").Append(line);
            }
            return kept.ToString();
        }
    }

    // Runs the cases of the fixtures: a fresh world per test or the one the fixture's set-up asked for, the lifecycle methods around it.
    internal sealed unsafe class Executor
    {
        private static readonly object?[] None = Array.Empty<object?>();
        private readonly uint _hz;
        private readonly Type? _gameType;
        private readonly Action<Result> _report;
        private readonly Dictionary<SetUpScope, HashSet<World>> _scopeWorlds = new();

        // A world, its simulation and the unit that owns what the game and the tests make in it, networked worlds and their installer too.
        private sealed class TestWorld
        {
            internal World World;
            internal Simulation Simulation;
            internal Unit? Unit;
            private bool _made;

            internal void Make(uint hz, string unit)
            {
                World = World.CreateWorld();
                Simulation = Simulation.Create(World, hz);
                _made = true;
                Unit = new Unit(unit);
                Bind();
            }

            internal void Bind()
            {
                TestRun.Bind(World, Simulation);
                GameRunner.Current = Unit;
            }

            internal void Destroy()
            {
                if (!_made) return;
                Simulation.Destroy();
                World.DestroyWorld();
            }
        }

        internal Executor(uint hz, Type? gameType, Action<Result> report)
        {
            _hz = hz;
            _gameType = gameType;
            _report = report;
        }

        internal void RunFixture(FixtureInfo fixture)
        {
            object? instance = null;
            Exception? setUpFailure = null;
            TestWorld? shared = null;
            HashSet<World> fixtureWorlds = NetWorldsNow();
            if (!fixture.Ignored)
            {
                foreach (SetUpScope scope in fixture.Scopes)
                {
                    if (!scope.Started)
                    {
                        scope.Started = true;
                        _scopeWorlds[scope] = NetWorldsNow();
                        try
                        {
                            scope.Instance = Activator.CreateInstance(scope.Type);
                            foreach (MethodInfo m in scope.SetUps) Call(m, scope.Instance, None);
                        }
                        catch (Exception e)
                        {
                            scope.Failure = Outcome.Unwrap(e);
                        }
                    }
                    setUpFailure ??= scope.Failure;
                }
                try
                {
                    if (setUpFailure != null) throw setUpFailure;
                    if (fixture.FixtureSetUps.Count != 0)
                        TestRun.BeginSetUp(() =>
                        {
                            shared = new TestWorld();
                            shared.Make(_hz, UnitName);
                            StartGame(shared);
                        });
                    instance = Activator.CreateInstance(fixture.Type);
                    foreach (MethodInfo m in fixture.FixtureSetUps) Call(m, instance, None);
                }
                catch (Exception e)
                {
                    setUpFailure = Outcome.Unwrap(e);
                }
                TestRun.EndSetUp();
                if (shared != null)
                {
                    TestRun.Unbind();
                    GameRunner.Current = null;
                }
            }
            foreach (CaseInfo c in fixture.Cases)
            {
                string name = fixture.Name + "." + c.Name;
                if (fixture.Ignored) _report(new Result(name, Status.Ignored, 0, fixture.IgnoreReason, ""));
                else if (c.Ignored) _report(new Result(name, Status.Ignored, 0, c.IgnoreReason, ""));
                else if (setUpFailure is IgnoreException ignore) _report(new Result(name, Status.Ignored, 0, ignore.Message, ""));
                else if (setUpFailure != null) _report(new Result(name, Status.Failed, 0, Outcome.Describe(setUpFailure, "FixtureSetUp"), ""));
                else _report(RunTest(fixture, instance, shared, c, name));
            }
            if (instance != null)
            {
                try
                {
                    shared?.Bind();
                    foreach (MethodInfo m in fixture.FixtureTearDowns) Call(m, instance, None);
                    (instance as IDisposable)?.Dispose();
                }
                catch (Exception e)
                {
                    _report(new Result(fixture.Name + ".[FixtureTearDown]", Status.Failed, 0, Outcome.Describe(Outcome.Unwrap(e), "FixtureTearDown"), ""));
                }
            }
            if (shared == null) EndNetWorlds(fixtureWorlds);
            else EndShared(fixture, shared, fixtureWorlds);
            for (int k = fixture.Scopes.Count - 1; k >= 0; --k)
            {
                SetUpScope scope = fixture.Scopes[k];
                if (--scope.Remaining > 0) continue;
                if (scope.Instance != null && scope.Failure == null)
                {
                    try
                    {
                        foreach (MethodInfo m in scope.TearDowns) Call(m, scope.Instance, None);
                        (scope.Instance as IDisposable)?.Dispose();
                    }
                    catch (Exception e)
                    {
                        _report(new Result((scope.Type.FullName ?? scope.Type.Name) + ".[FixtureTearDown]", Status.Failed, 0, Outcome.Describe(Outcome.Unwrap(e), "FixtureTearDown"), ""));
                    }
                }
                if (_scopeWorlds.Remove(scope, out HashSet<World>? kept)) EndNetWorlds(kept);
            }
        }

        // the fixture's world ends in the order a test's own does: its unit, the networked worlds, the simulation and the world
        private void EndShared(FixtureInfo fixture, TestWorld shared, HashSet<World> kept)
        {
            var outcome = new Outcome();
            Guard(outcome, "Clean-up", () => shared.Unit?.Release());
            GameRunner.Current = null;
            Guard(outcome, "Clean-up", () => EndNetWorlds(kept));
            Guard(outcome, "Clean-up", shared.Destroy);
            TestRun.Unbind();
            if (outcome.Status == Status.Failed) _report(new Result(fixture.Name + ".[FixtureTearDown]", Status.Failed, 0, outcome.Message, ""));
        }

        private static HashSet<World> NetWorldsNow() => new(NetWorlds.All);

        // the networked worlds made since the snapshot end newest first, clients before their server, each closing its socket
        private static void EndNetWorlds(HashSet<World> kept)
        {
            var all = new List<World>(NetWorlds.All);
            for (int i = all.Count - 1; i >= 0; --i)
                if (!kept.Contains(all[i])) NetWorlds.Destroy(all[i]);
        }

        private Result RunTest(FixtureInfo fixture, object? instance, TestWorld? shared, CaseInfo c, string name)
        {
            var output = new StringWriter();
            var outcome = new Outcome();
            var clock = Stopwatch.StartNew();
            if (c.Error != null) outcome.Fail(c.Error);
            for (int round = 0; round < c.Repeat && c.Error == null && outcome.Status == Status.Passed; ++round)
                RunOnce(fixture, instance, shared, c, name, outcome, TextWriter.Synchronized(output));
            return new Result(name, outcome.Status, clock.Elapsed.TotalMilliseconds, outcome.Message, output.ToString());
        }

        private void RunOnce(FixtureInfo fixture, object? instance, TestWorld? shared, CaseInfo c, string name, Outcome outcome, TextWriter output)
        {
            outcome.Stopped = false;
            var deadline = new Deadline(c.TimeoutMs);
            TestRun.Begin(c.Name, name, fixture.Name, output);
            LogExpect.Begin();
            TestWorld used = shared ?? new TestWorld();
            HashSet<World> kept = NetWorldsNow();
            try
            {
                if (shared != null) shared.Bind();
                else
                {
                    used.Make(_hz, UnitName);
                    Guard(outcome, "Game set-up", () => StartGame(used));
                }
                if (outcome.Continues) Stages(fixture, instance, c, outcome, deadline);
                string? log = outcome.Status is Status.Ignored or Status.Inconclusive ? null : LogExpect.Finish();
                if (log != null) outcome.Fail(log);
            }
            catch (Exception e)
            {
                outcome.Add(e, "Test world");
            }
            finally
            {
                // the networked worlds end before the test's own world, which their systems may still read
                if (shared == null) Guard(outcome, "Clean-up", () => used.Unit?.Release());
                GameRunner.Current = null;
                Guard(outcome, "Clean-up", () => EndNetWorlds(kept));
                // a shared world carries no command of this test into the next one's first step
                if (shared == null) used.Destroy();
                else Guard(outcome, "Clean-up", shared.World.Playback);
                LogExpect.End();
                TestRun.End();
                TempArena.EndTest();
            }
        }

        private string UnitName => _gameType?.Assembly.GetName().Name ?? "frame test";

        private void StartGame(TestWorld world)
        {
            var setup = new GameSetup(world.Simulation.Handle, false, world.Unit!);
            Behaviours.Install(setup);
            if (_gameType == null) return;
            WorldSims.Register(world.World, world.Simulation.Handle, world.Unit!);
            Scenes.Install(setup);
            Type? entry = _gameType.Assembly.GetType("Jage.Generated.GameEntry");
            foreach (IEngineModule module in entry?.GetMethod("EngineModules", BindingFlags.Public | BindingFlags.Static)?.Invoke(null, null) as IEngineModule[] ?? [])
                if (module.Register() is { } why) throw new InvalidOperationException($"the module {module.GetType().FullName} says: {why}");
            entry?.GetMethod("RegisterScreens", BindingFlags.Public | BindingFlags.Static)?.Invoke(null, [setup]);
            setup.RunSetup((IGame)Activator.CreateInstance(_gameType)!);
        }

        private static void Stages(FixtureInfo fixture, object? instance, CaseInfo c, Outcome outcome, Deadline deadline)
        {
            Guard(outcome, "SetUp", () => { foreach (MethodInfo m in fixture.SetUps) Call(m, instance, None); });
            if (outcome.Continues)
            {
                if (c.Frame)
                {
                    Guard(outcome, "FrameSetUp", () => { foreach (MethodInfo m in fixture.FrameSetUps) Frames.Run(Routine(m, instance, None, required: false), deadline); });
                    if (outcome.Continues) Guard(outcome, null, () => Frames.Run(Routine(c.Method, instance, c.Arguments, required: true), deadline));
                    Guard(outcome, "FrameTearDown", () => { foreach (MethodInfo m in fixture.FrameTearDowns) Frames.Run(Routine(m, instance, None, required: false), Deadline.Unlimited); });
                }
                else
                {
                    Guard(outcome, null, () => { Call(c.Method, instance, c.Arguments); deadline.Check(); });
                }
            }
            Guard(outcome, "TearDown", () => { foreach (MethodInfo m in fixture.TearDowns) Call(m, instance, None); });
        }

        private static void Guard(Outcome outcome, string? phase, Action action)
        {
            try { action(); }
            catch (Exception e) { outcome.Add(e, phase); }
        }

        private static object? Invoke(MethodInfo method, object? instance, object?[] arguments)
        {
            try
            {
                return method.Invoke(instance, arguments);
            }
            catch (TargetInvocationException e) when (e.InnerException != null)
            {
                ExceptionDispatchInfo.Capture(e.InnerException).Throw();
                throw;
            }
        }

        private static void Call(MethodInfo method, object? instance, object?[] arguments)
        {
            if (Invoke(method, instance, arguments) is Task task) task.GetAwaiter().GetResult();
        }

        // a frame method returns its steps as an IEnumerator; a set-up or tear-down without frames returns nothing
        private static IEnumerator Routine(MethodInfo method, object? instance, object?[] arguments, bool required)
        {
            object? result = Invoke(method, instance, arguments);
            if (result is IEnumerator routine) return routine;
            if (required) throw new InvalidOperationException(method.Name + " is a frame method and must return IEnumerator");
            return Array.Empty<object>().GetEnumerator();
        }
    }
}
