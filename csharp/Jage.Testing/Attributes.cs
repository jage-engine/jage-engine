using System;

namespace Jage.Testing
{
    [AttributeUsage(AttributeTargets.Method)]
    public sealed class TestAttribute : Attribute { }

    /// <summary>One test per attribute; the arguments convert to the parameter types numerically; TestName is the case's name in place of Method[arguments].</summary>
    [AttributeUsage(AttributeTargets.Method, AllowMultiple = true)]
    public sealed class TestCaseAttribute : Attribute
    {
        public TestCaseAttribute(params object?[] arguments) { Arguments = arguments ?? new object?[] { null }; }
        public object?[] Arguments { get; }
        public string? TestName { get; set; }
    }

    [AttributeUsage(AttributeTargets.Method, AllowMultiple = true)]
    public sealed class SetUpAttribute : Attribute { }

    [AttributeUsage(AttributeTargets.Method, AllowMultiple = true)]
    public sealed class TearDownAttribute : Attribute { }

    [AttributeUsage(AttributeTargets.Method, AllowMultiple = true)]
    public sealed class FixtureSetUpAttribute : Attribute { }

    [AttributeUsage(AttributeTargets.Method, AllowMultiple = true)]
    public sealed class FixtureTearDownAttribute : Attribute { }

    [AttributeUsage(AttributeTargets.Method | AttributeTargets.Class)]
    public sealed class IgnoreAttribute : Attribute
    {
        public IgnoreAttribute(string reason = "") { Reason = reason; }
        public string Reason { get; }
    }

    /// <summary>A parameter takes each listed value; several parameters combine into every combination.</summary>
    [AttributeUsage(AttributeTargets.Parameter)]
    public sealed class ValuesAttribute : Attribute
    {
        public ValuesAttribute(params object?[] values) { Values = values ?? new object?[] { null }; }
        public object?[] Values { get; }
    }

    /// <summary>A parameter takes each item of a static or instance member (field, property or method) of the fixture, or of `sourceType`.</summary>
    [AttributeUsage(AttributeTargets.Parameter, AllowMultiple = true)]
    public sealed class ValueSourceAttribute : Attribute
    {
        public ValueSourceAttribute(string sourceName) { SourceName = sourceName; }
        public ValueSourceAttribute(Type sourceType, string sourceName) { SourceType = sourceType; SourceName = sourceName; }
        public Type? SourceType { get; }
        public string SourceName { get; }
    }

    /// <summary>One test per item of a member of the fixture (or `sourceType`): an object[] of the right length is the argument list, any other item the one argument.</summary>
    [AttributeUsage(AttributeTargets.Method, AllowMultiple = true)]
    public sealed class TestCaseSourceAttribute : Attribute
    {
        public TestCaseSourceAttribute(string sourceName) { SourceName = sourceName; }
        public TestCaseSourceAttribute(Type sourceType, string sourceName) { SourceType = sourceType; SourceName = sourceName; }
        public Type? SourceType { get; }
        public string SourceName { get; }
    }

    /// <summary>On a class: its fixture set-up runs once before the first fixture of its namespace (or of the assembly, in the global namespace) and its tear-down after the last.</summary>
    [AttributeUsage(AttributeTargets.Class)]
    public sealed class SetUpFixtureAttribute : Attribute { }

    /// <summary>A test method returning IEnumerator, stepped one frame per yield.</summary>
    [AttributeUsage(AttributeTargets.Method)]
    public sealed class FrameTestAttribute : Attribute { }

    [AttributeUsage(AttributeTargets.Method)]
    public sealed class FrameSetUpAttribute : Attribute { }

    [AttributeUsage(AttributeTargets.Method)]
    public sealed class FrameTearDownAttribute : Attribute { }

    /// <summary>Wall-clock limit of one test, checked between frames and after the test.</summary>
    [AttributeUsage(AttributeTargets.Method | AttributeTargets.Class)]
    public sealed class TimeoutAttribute : Attribute
    {
        public TimeoutAttribute(int milliseconds) { Milliseconds = milliseconds; }
        public int Milliseconds { get; }
    }

    [AttributeUsage(AttributeTargets.Method)]
    public sealed class RepeatAttribute : Attribute
    {
        public RepeatAttribute(int count) { Count = count; }
        public int Count { get; }
    }

    /// <summary>On the assembly: the game runs in each test world. Add a system with SystemGroups.Add(TestRun.World, system) and remove its id with TestRun.Simulation.RemoveSystem(id).</summary>
    [AttributeUsage(AttributeTargets.Assembly)]
    public sealed class PlayModeAttribute : Attribute { }
}
