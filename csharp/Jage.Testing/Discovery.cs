using System;
using System.Collections.Generic;
using System.Globalization;
using System.Linq;
using System.Reflection;
using System.Text;

namespace Jage.Testing
{
    internal sealed class CaseInfo
    {
        internal required MethodInfo Method;
        internal object?[] Arguments = Array.Empty<object?>();
        internal string Name = "";
        internal string? TestName;
        internal string? ClashedName;  // a TestName taken away by a clash; the filter still matches it
        internal bool Frame;
        internal bool Ignored;
        internal string IgnoreReason = "";
        internal string? Error;
        internal int TimeoutMs;
        internal int Repeat = 1;
    }

    internal sealed class FixtureInfo
    {
        internal required Type Type;
        internal string Name = "";
        internal bool Ignored;
        internal string IgnoreReason = "";
        internal readonly List<CaseInfo> Cases = new();
        internal List<MethodInfo> FixtureSetUps = new(), FixtureTearDowns = new(), SetUps = new(), TearDowns = new(), FrameSetUps = new(), FrameTearDowns = new();
        internal List<SetUpScope> Scopes = new();
    }

    // A [SetUpFixture] class: its set-up runs before the first fixture in its namespace, its tear-down after the last.
    internal sealed class SetUpScope
    {
        internal required Type Type;
        internal List<MethodInfo> SetUps = new(), TearDowns = new();
        internal int Remaining;
        internal bool Started;
        internal object? Instance;
        internal Exception? Failure;
    }

    // Finds the fixtures of an assembly and expands every test method into its cases.
    internal static class Discovery
    {
        private const BindingFlags Members = BindingFlags.Public | BindingFlags.Instance | BindingFlags.Static | BindingFlags.FlattenHierarchy;

        internal static List<FixtureInfo> Fixtures(Assembly assembly, string? filter, List<string> problems)
        {
            var result = new List<FixtureInfo>();
            foreach (Type type in TypesOf(assembly, problems).OrderBy(t => t.FullName, StringComparer.Ordinal))
            {
                if (!type.IsClass || type.IsAbstract || !type.IsVisible || type.IsGenericTypeDefinition) continue;
                var fixture = new FixtureInfo { Type = type, Name = (type.FullName ?? type.Name).Replace('+', '.') };
                IgnoreAttribute? ignore = type.GetCustomAttribute<IgnoreAttribute>();
                fixture.Ignored = ignore != null;
                fixture.IgnoreReason = ignore?.Reason ?? "";
                int fixtureTimeout = type.GetCustomAttribute<TimeoutAttribute>()?.Milliseconds ?? 0;
                foreach (MethodInfo method in type.GetMethods(Members).Where(m => !m.IsSpecialName).OrderBy(m => m.Name, StringComparer.Ordinal))
                {
                    bool frame = method.IsDefined(typeof(FrameTestAttribute), true);
                    if (!frame && !method.IsDefined(typeof(TestAttribute), true) && !method.IsDefined(typeof(TestCaseAttribute), true)) continue;
                    bool wholeMethod = filter == null || (fixture.Name + "." + method.Name).Contains(filter, StringComparison.Ordinal);
                    if (!wholeMethod && !method.GetCustomAttributes<TestCaseAttribute>().Any(a => a.TestName != null && (fixture.Name + "." + a.TestName).Contains(filter!, StringComparison.Ordinal))) continue;
                    IgnoreAttribute? methodIgnore = method.GetCustomAttribute<IgnoreAttribute>();
                    foreach (CaseInfo c in Expand(method, frame))
                    {
                        string? byName = c.TestName ?? c.ClashedName;
                        if (!wholeMethod && !(byName != null && (fixture.Name + "." + byName).Contains(filter!, StringComparison.Ordinal))) continue;
                        c.Ignored = methodIgnore != null;
                        c.IgnoreReason = methodIgnore?.Reason ?? "";
                        c.TimeoutMs = method.GetCustomAttribute<TimeoutAttribute>()?.Milliseconds ?? fixtureTimeout;
                        c.Repeat = Math.Max(1, method.GetCustomAttribute<RepeatAttribute>()?.Count ?? 1);
                        fixture.Cases.Add(c);
                    }
                }
                if (fixture.Cases.Count == 0) continue;
                fixture.FixtureSetUps = Lifecycle<FixtureSetUpAttribute>(type, baseFirst: true);
                fixture.FixtureTearDowns = Lifecycle<FixtureTearDownAttribute>(type, baseFirst: false);
                fixture.SetUps = Lifecycle<SetUpAttribute>(type, baseFirst: true);
                fixture.TearDowns = Lifecycle<TearDownAttribute>(type, baseFirst: false);
                fixture.FrameSetUps = Lifecycle<FrameSetUpAttribute>(type, baseFirst: true);
                fixture.FrameTearDowns = Lifecycle<FrameTearDownAttribute>(type, baseFirst: false);
                result.Add(fixture);
            }
            AssignScopes(assembly, result, problems);
            return result;
        }

        // every [SetUpFixture] covers the fixtures whose namespace is its own or below it, the outermost scope first
        private static void AssignScopes(Assembly assembly, List<FixtureInfo> fixtures, List<string> problems)
        {
            var scopes = new List<SetUpScope>();
            foreach (Type type in TypesOf(assembly, problems).OrderBy(t => t.FullName, StringComparer.Ordinal))
            {
                if (!type.IsClass || type.IsAbstract || !type.IsDefined(typeof(SetUpFixtureAttribute), false)) continue;
                scopes.Add(new SetUpScope { Type = type, SetUps = Lifecycle<FixtureSetUpAttribute>(type, baseFirst: true), TearDowns = Lifecycle<FixtureTearDownAttribute>(type, baseFirst: false) });
            }
            foreach (SetUpScope scope in scopes.OrderBy(s => (s.Type.Namespace ?? "").Length))
            {
                string ns = scope.Type.Namespace ?? "";
                foreach (FixtureInfo fixture in fixtures)
                {
                    string fns = fixture.Type.Namespace ?? "";
                    if (ns.Length != 0 && fns != ns && !fns.StartsWith(ns + ".", StringComparison.Ordinal)) continue;
                    fixture.Scopes.Add(scope);
                    ++scope.Remaining;
                }
            }
        }

        private static IEnumerable<Type> TypesOf(Assembly assembly, List<string> problems)
        {
            try
            {
                return assembly.GetTypes();
            }
            catch (ReflectionTypeLoadException e)
            {
                foreach (Exception? inner in e.LoaderExceptions) problems.Add(inner?.Message ?? "a type did not load");
                return e.Types.OfType<Type>();
            }
        }

        // set-up methods run base class first, tear-down methods derived class first; an override runs once
        private static List<MethodInfo> Lifecycle<TAttribute>(Type type, bool baseFirst) where TAttribute : Attribute
        {
            var chain = new List<Type>();
            for (Type? t = type; t != null && t != typeof(object); t = t.BaseType) chain.Add(t);
            if (baseFirst) chain.Reverse();
            var seen = new HashSet<MethodInfo>();
            var list = new List<MethodInfo>();
            const BindingFlags all = BindingFlags.Public | BindingFlags.NonPublic | BindingFlags.Instance | BindingFlags.Static | BindingFlags.DeclaredOnly;
            foreach (Type t in chain)
                foreach (MethodInfo m in t.GetMethods(all).OrderBy(m => m.MetadataToken))
                    if (m.IsDefined(typeof(TAttribute), false) && seen.Add(m.GetBaseDefinition())) list.Add(m);
            return list;
        }

        private static IEnumerable<CaseInfo> Expand(MethodInfo method, bool frame)
        {
            List<CaseInfo> cases = ExpandCases(method, frame);
            foreach (IGrouping<string, CaseInfo> same in cases.GroupBy(c => c.Name, StringComparer.Ordinal))
            {
                if (same.Count() < 2 || !same.Any(c => c.TestName != null)) continue;
                string clash = "The test name '" + same.Key + "' is the name of " + same.Count() + " cases of " + method.Name + "; a test name is unique per test method";
                foreach (CaseInfo c in same.ToList())
                {
                    c.Error ??= clash;
                    c.Name = NameOf(method, c.Arguments);
                    c.ClashedName = c.TestName;
                    c.TestName = null;
                }
            }
            return cases;
        }

        private static List<CaseInfo> ExpandCases(MethodInfo method, bool frame)
        {
            ParameterInfo[] parameters = method.GetParameters();
            var cases = new List<CaseInfo>();
            if (method.IsGenericMethodDefinition)
            {
                cases.Add(Broken(method, frame, Array.Empty<object?>(), "A generic test method is not supported"));
                return cases;
            }
            TestCaseAttribute[] attributes = method.GetCustomAttributes<TestCaseAttribute>().ToArray();
            TestCaseSourceAttribute[] sources = method.GetCustomAttributes<TestCaseSourceAttribute>().ToArray();
            if (attributes.Length != 0 || sources.Length != 0)
            {
                foreach (TestCaseAttribute attribute in attributes) cases.Add(FromArguments(method, frame, parameters, attribute.Arguments, attribute.TestName));
                foreach (TestCaseSourceAttribute source in sources)
                {
                    if (!Items(method.DeclaringType!, source.SourceType, source.SourceName, out List<object?> items, out string problem))
                    {
                        cases.Add(Broken(method, frame, Array.Empty<object?>(), problem));
                        continue;
                    }
                    foreach (object? item in items)
                        cases.Add(FromArguments(method, frame, parameters, item is object?[] list && (list.Length == parameters.Length || parameters.Length != 1) ? list : new[] { item }));
                }
                return cases;
            }
            if (parameters.Length == 0)
            {
                cases.Add(new CaseInfo { Method = method, Frame = frame, Name = method.Name });
                return cases;
            }
            var domains = new List<object?[]>();
            foreach (ParameterInfo p in parameters)
            {
                object?[]? values = ValuesOf(p, out string problem);
                if (values == null)
                {
                    cases.Add(Broken(method, frame, Array.Empty<object?>(), problem.Length != 0 ? problem : "The parameter '" + p.Name + "' of " + method.Name + " has no [TestCase] or [Values]"));
                    return cases;
                }
                domains.Add(values);
            }
            var at = new int[parameters.Length];
            while (domains.All(d => d.Length != 0))
            {
                cases.Add(FromArguments(method, frame, parameters, at.Select((index, p) => domains[p][index]).ToArray()));
                int k = parameters.Length - 1;
                while (k >= 0 && ++at[k] == domains[k].Length) at[k--] = 0;
                if (k < 0) break;
            }
            return cases;
        }

        // [Values] and [ValueSource] on one parameter combine; a source with no item is an error, never a fall back to the defaults
        private static object?[]? ValuesOf(ParameterInfo p, out string problem)
        {
            problem = "";
            var all = p.GetCustomAttributes<ValuesAttribute>().SelectMany(a => a.Values).ToList();
            foreach (ValueSourceAttribute source in p.GetCustomAttributes<ValueSourceAttribute>())
            {
                if (!Items(p.Member.DeclaringType!, source.SourceType, source.SourceName, out List<object?> items, out problem)) return null;
                if (items.Count == 0)
                {
                    problem = "The source '" + source.SourceName + "' of the parameter '" + p.Name + "' of " + p.Member.Name + " has no item";
                    return null;
                }
                all.AddRange(items);
            }
            if (all.Count != 0) return all.ToArray();
            Type type = Nullable.GetUnderlyingType(p.ParameterType) ?? p.ParameterType;
            if (type == typeof(bool)) return new object?[] { false, true };
            if (type.IsEnum) return Enum.GetValues(type).Cast<object?>().ToArray();
            return null;
        }

        // the items of a field, property or method named by a source attribute (static, or of a fixture instance made for the read)
        private static bool Items(Type fixture, Type? sourceType, string name, out List<object?> items, out string problem)
        {
            items = new List<object?>();
            problem = "";
            Type owner = sourceType ?? fixture;
            const BindingFlags all = BindingFlags.Public | BindingFlags.NonPublic | BindingFlags.Instance | BindingFlags.Static | BindingFlags.FlattenHierarchy;
            MemberInfo? member = owner.GetMember(name, MemberTypes.Field | MemberTypes.Property | MemberTypes.Method, all).FirstOrDefault(m => m is not MethodInfo { } mi || mi.GetParameters().Length == 0);
            if (member == null) { problem = "No source member '" + name + "' in " + owner.Name; return false; }
            try
            {
                bool isStatic = member switch { FieldInfo f => f.IsStatic, PropertyInfo pr => pr.GetMethod?.IsStatic ?? false, MethodInfo mi => mi.IsStatic, _ => true };
                object? target = isStatic ? null : Activator.CreateInstance(owner);
                object? value = member switch { FieldInfo f => f.GetValue(target), PropertyInfo pr => pr.GetValue(target), MethodInfo mi => mi.Invoke(target, null), _ => null };
                if (value is not System.Collections.IEnumerable list) { problem = "The source '" + name + "' of " + owner.Name + " is no sequence"; return false; }
                foreach (object? item in list) items.Add(item);
                return true;
            }
            catch (Exception e) when (e is TargetInvocationException or MissingMethodException or ArgumentException or InvalidOperationException)
            {
                problem = "The source '" + name + "' of " + owner.Name + " failed: " + (e.InnerException ?? e).Message;
                return false;
            }
        }

        private static CaseInfo FromArguments(MethodInfo method, bool frame, ParameterInfo[] parameters, object?[] given, string? testName = null)
        {
            if (testName != null && string.IsNullOrWhiteSpace(testName))
                return Broken(method, frame, given, "The TestName of a [TestCase] of " + method.Name + " is empty");
            if (given.Length > parameters.Length)
                return Broken(method, frame, given, given.Length + " arguments for " + parameters.Length + " parameters of " + method.Name, testName);
            var arguments = new object?[parameters.Length];
            for (int i = 0; i < parameters.Length; ++i)
            {
                if (i >= given.Length)
                {
                    if (!parameters[i].HasDefaultValue) return Broken(method, frame, given, "No argument for the parameter '" + parameters[i].Name + "' of " + method.Name, testName);
                    arguments[i] = parameters[i].DefaultValue is DBNull ? null : parameters[i].DefaultValue;
                    continue;
                }
                try
                {
                    arguments[i] = ConvertArgument(given[i], parameters[i].ParameterType);
                }
                catch (Exception e) when (e is ArgumentException or FormatException or OverflowException or InvalidCastException)
                {
                    return Broken(method, frame, given, "The argument " + Expect.Describe(given[i]) + " does not fit the parameter '" + parameters[i].Name + "' (" + parameters[i].ParameterType.Name + "): " + e.Message, testName);
                }
            }
            return new CaseInfo { Method = method, Frame = frame, Arguments = arguments, Name = testName ?? NameOf(method, arguments), TestName = testName };
        }

        private static CaseInfo Broken(MethodInfo method, bool frame, object?[] arguments, string error, string? testName = null) =>
            new() { Method = method, Frame = frame, Name = testName ?? NameOf(method, arguments), TestName = testName, Error = error };

        private static string NameOf(MethodInfo method, object?[] arguments)
        {
            if (arguments.Length == 0) return method.Name;
            var name = new StringBuilder(method.Name).Append('[');
            for (int i = 0; i < arguments.Length; ++i) name.Append(i == 0 ? "" : ",").Append(Expect.Describe(arguments[i]));
            return name.Append(']').ToString();
        }

        // numbers convert across primitive types like NUnit's TestCase; a fraction does not fit an integer
        internal static object? ConvertArgument(object? value, Type target)
        {
            Type type = Nullable.GetUnderlyingType(target) ?? target;
            if (value == null)
            {
                if (target.IsValueType && type == target) throw new ArgumentException("null is not a " + target.Name);
                return null;
            }
            if (type.IsEnum)
            {
                if (value is string name) return Enum.Parse(type, name);
                return value.GetType() == type ? value : Enum.ToObject(type, value);
            }
            if (type.IsInstanceOfType(value)) return value;
            if (value is IConvertible && typeof(IConvertible).IsAssignableFrom(type))
            {
                bool integer = type == typeof(sbyte) || type == typeof(byte) || type == typeof(short) || type == typeof(ushort) || type == typeof(int) || type == typeof(uint) || type == typeof(long) || type == typeof(ulong);
                if (integer && value is float or double or decimal)
                {
                    double d = Convert.ToDouble(value, CultureInfo.InvariantCulture);
                    if (d != Math.Floor(d)) throw new ArgumentException(Expect.Describe(value) + " has a fraction");
                }
                return Convert.ChangeType(value, type, CultureInfo.InvariantCulture);
            }
            throw new ArgumentException(value.GetType().Name + " is not convertible to " + target.Name);
        }
    }
}
