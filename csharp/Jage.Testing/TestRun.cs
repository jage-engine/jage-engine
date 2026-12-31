using System;
using System.Diagnostics;
using System.IO;

namespace Jage.Testing
{
    // The runner's settings for the whole run.
    internal static class Session
    {
        internal static uint Hz = 60;
        internal static int MaxFrames = 36000;
    }

    /// <summary>The running test: its names, its output and its world.</summary>
    public sealed class TestRun
    {
        private static readonly TestRun Idle = new("", "", "");
        private static TestRun _current = Idle;
        private static TextWriter? _out;
        private static World _world;
        private static Simulation _simulation;
        private static Action? _make;  // a fixture set-up runs and has asked for no world yet
        private static int _makeThread;

        private TestRun(string name, string fullName, string fixture)
        {
            Name = name;
            FullName = fullName;
            Fixture = fixture;
        }

        /// <summary>the case's name: the method name with its arguments, e.g. Add[1,2], or the TestName of its [TestCase]</summary>
        public string Name { get; }
        public string FullName { get; }
        public string Fixture { get; }

        public static TestRun Current => _current;

        /// <summary>the test's captured output, the console outside a test</summary>
        public static TextWriter Out => _out ?? Console.Out;

        public static void WriteLine(string text) => Out.WriteLine(text);

        public static void WriteLine(object? value) => Out.WriteLine(value);

        /// <summary>the world of the running test, default outside a test; a fixture set-up that reads it makes the world all tests of its fixture share</summary>
        public static World World
        {
            get { if (_make != null) MakeWorld(); return _world; }
        }

        public static Simulation Simulation
        {
            get { if (_make != null) MakeWorld(); return _simulation; }
        }

        // from here to EndSetUp the first question for a world calls `make`, which binds one
        internal static void BeginSetUp(Action make)
        {
            _make = make;
            _makeThread = Environment.CurrentManagedThreadId;
            WorldSims.Missing = MakeWorld;
        }

        internal static void EndSetUp()
        {
            _make = null;
            WorldSims.Missing = null;
        }

        private static void MakeWorld()
        {
            if (Environment.CurrentManagedThreadId != _makeThread) throw new InvalidOperationException("a [FixtureSetUp] asks for its world first on the thread it started on, before its first await");
            Action make = _make!;
            EndSetUp();
            make();
        }

        internal static void Begin(string name, string fullName, string fixture, TextWriter output)
        {
            _current = new TestRun(name, fullName, fixture);
            Jage.Input.InputActionMap.TestPolling = true;
            _out = output;
        }

        internal static void Bind(World world, Simulation simulation)
        {
            _world = world;
            _simulation = simulation;
            World.Default = world;
            Simulation.Default = simulation;
        }

        internal static void End()
        {
            Jage.Input.InputActionMap.TestPolling = false;
            _current = Idle;
            _out = null;
            Unbind();
        }

        internal static void Unbind()
        {
            _world = default;
            _simulation = default;
            World.Default = default;
            Simulation.Default = default;
        }
    }

    // The wall-clock limit of one test.
    internal sealed class Deadline
    {
        internal static readonly Deadline Unlimited = new(0);
        private readonly Stopwatch _clock = Stopwatch.StartNew();
        private readonly int _milliseconds;

        internal Deadline(int milliseconds) { _milliseconds = milliseconds; }

        internal void Check()
        {
            if (_milliseconds > 0 && _clock.ElapsedMilliseconds > _milliseconds)
                throw new ExpectationFailedException("The test ran longer than its timeout of " + _milliseconds + " ms");
        }
    }
}
