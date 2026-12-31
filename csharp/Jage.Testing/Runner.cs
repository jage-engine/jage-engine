using System;
using System.Collections.Generic;
using System.Globalization;
using System.IO;
using System.Linq;
using System.Reflection;
using System.Runtime.InteropServices;
using System.Runtime.Loader;
using System.Text;
using System.Text.Json;

namespace Jage.Testing
{
    /// <summary>The entry `jage script test` calls: loads a test assembly and runs its fixtures frame by frame.</summary>
    public static unsafe class Runner
    {
        private sealed class Options
        {
            internal string Assembly = "";
            internal string? Filter;
            internal bool Json;
            internal bool ListOnly;
        }

        // the process's footprint when a test's result was reported, and its change since the result before
        private readonly record struct Memory(long Bytes, long Change);

        private const int MostGrown = 5;

        // the tests and their game, held for good; .NET compiles code that could be unloaded fully optimised at its first call, as a game's in play
        private static readonly AssemblyLoadContext Code = new("tests", isCollectible: true);
        private static string? _directory;

        /// <summary>NUL-separated UTF-8 options; returns 0 when every test passed, 1 when one failed, 2 on an argument or load error</summary>
        [UnmanagedCallersOnly]
        public static int Run(byte* utf8, int length)
        {
            try
            {
                string text = utf8 == null || length <= 0 ? "" : Encoding.UTF8.GetString(utf8, length);
                string[] args = text.Length == 0 ? Array.Empty<string>() : text.Split('\0');
                if (args.Length > 0 && args[^1].Length == 0) args = args[..^1];
                return Execute(args);
            }
            catch (Exception e)
            {
                return Error("the test runner failed: " + e);
            }
        }

        private static int Error(string message)
        {
            Log.Error("test", message);
            return 2;
        }

        private static int Execute(string[] args)
        {
            var options = new Options();
            Session.Hz = 60;
            Session.MaxFrames = 36000;
            for (int i = 0; i < args.Length; ++i)
            {
                string name = args[i];
                string? value = i + 1 < args.Length ? args[i + 1] : null;
                switch (name)
                {
                    case "--json": options.Json = true; break;
                    case "--list": options.ListOnly = true; break;
                    case "--assembly" when value != null: options.Assembly = value; ++i; break;
                    case "--filter" when value != null: options.Filter = value; ++i; break;
                    case "--hz" when uint.TryParse(value, NumberStyles.None, CultureInfo.InvariantCulture, out uint hz) && hz != 0: Session.Hz = hz; ++i; break;
                    // tests run in the project folder: relative paths ("Assets/...") name the project's files
                    case "--project" when value != null: System.IO.Directory.SetCurrentDirectory(value); ++i; break;
                    case "--max-frames" when int.TryParse(value, NumberStyles.None, CultureInfo.InvariantCulture, out int frames) && frames != 0: Session.MaxFrames = frames; ++i; break;
                    default: return Error("unknown or incomplete argument '" + name + "' (--assembly <path> [--project <dir>] [--filter <text>] [--list] [--json] [--hz N] [--max-frames N])");
                }
            }
            if (options.Assembly.Length == 0) return Error("--assembly <path> is required");
            string path = Path.GetFullPath(options.Assembly);
            if (!File.Exists(path)) return Error("no test assembly at " + path);

            Assembly assembly;
            try
            {
                assembly = Load(path);
            }
            catch (Exception e) when (e is IOException or BadImageFormatException or FileLoadException)
            {
                return Error("cannot load " + path + ": " + e.Message);
            }

            var assemblies = new List<Assembly>();
            if (!RegisterTypes(assembly, new HashSet<string>(), assemblies, out string failure)) return Error(failure);
            Type? gameType = null;
            if (assembly.IsDefined(typeof(PlayModeAttribute), false) && (gameType = FindGame(assemblies) ?? FindGameBeside(path, assemblies)) == null)
                return Error("[PlayMode] needs [assembly: Jage.Game(typeof(...))] in " + assembly.GetName().Name + " or an assembly it references");

            var problems = new List<string>();
            List<FixtureInfo> fixtures = Discovery.Fixtures(assembly, options.Filter, problems);
            foreach (string problem in problems) Log.Warning("test", problem);
            if (options.ListOnly) return PrintList(fixtures, options.Json);
            if (fixtures.Count == 0) return Error(options.Filter == null ? "no tests in " + path : "no test matches the filter '" + options.Filter + "'");

            var results = new List<Result>();
            var memory = new List<Memory>();
            long before = ProfilerRecorder.Memory("footprint");
            var executor = new Executor(Session.Hz, gameType, result =>
            {
                long now = ProfilerRecorder.Memory("footprint");
                results.Add(result);
                memory.Add(new Memory(now, now - before));
                before = now;
                if (!options.Json) Print(result, memory[^1]);
            });
            foreach (FixtureInfo fixture in fixtures) executor.RunFixture(fixture);

            int passed = 0, failed = 0, ignored = 0, inconclusive = 0;
            foreach (Result r in results)
            {
                if (r.Status == Status.Passed) ++passed;
                else if (r.Status == Status.Failed) ++failed;
                else if (r.Status == Status.Inconclusive) ++inconclusive;
                else ++ignored;
            }
            if (options.Json) WriteJson(results, memory, passed, failed, ignored, inconclusive);
            else
            {
                PrintMemory(results, memory);
                Console.Out.WriteLine("tests: " + passed + " passed, " + failed + " failed, " + ignored + " ignored" + (inconclusive > 0 ? ", " + inconclusive + " inconclusive" : ""));
            }
            Console.Out.Flush();
            return failed == 0 ? 0 : 1;
        }

        // --list: the fixtures and tests the run would execute (Discovery's own, inherited tests included), one per line or as JSON; nothing runs
        private static int PrintList(List<FixtureInfo> fixtures, bool json)
        {
            int tests = fixtures.Sum(f => f.Cases.Count);
            if (json)
            {
                using var stream = new MemoryStream();
                using (var writer = new Utf8JsonWriter(stream))
                {
                    writer.WriteStartObject();
                    writer.WriteStartArray("fixtures");
                    foreach (FixtureInfo fixture in fixtures)
                    {
                        writer.WriteStartObject();
                        writer.WriteString("name", fixture.Name);
                        writer.WriteStartArray("tests");
                        foreach (CaseInfo c in fixture.Cases) writer.WriteStringValue(fixture.Name + "." + c.Name);
                        writer.WriteEndArray();
                        writer.WriteEndObject();
                    }
                    writer.WriteEndArray();
                    writer.WriteEndObject();
                }
                stream.WriteByte((byte)'\n');
                using Stream stdout = Console.OpenStandardOutput();
                stdout.Write(stream.GetBuffer(), 0, (int)stream.Length);
                stdout.Flush();
                return 0;
            }
            TextWriter o = Console.Out;
            foreach (FixtureInfo fixture in fixtures)
            {
                o.WriteLine("FIXTURE " + fixture.Name);
                foreach (CaseInfo c in fixture.Cases) o.WriteLine("TEST " + fixture.Name + "." + c.Name);
            }
            o.WriteLine("fixtures: " + fixtures.Count + ", tests: " + tests);
            o.Flush();
            return 0;
        }

        // the test assembly's own dependencies come from its directory; Jage.Runtime and Jage.Testing are the loaded copies
        private static Assembly Load(string path)
        {
            if (_directory == null)
            {
                Code.Resolving += (context, name) =>
                {
                    if (name.Name == "Jage.Runtime") return typeof(World).Assembly;
                    if (name.Name == "Jage.Testing") return typeof(Runner).Assembly;
                    string candidate = Path.Combine(_directory!, name.Name + ".dll");
                    return File.Exists(candidate) ? context.LoadFromAssemblyPath(candidate) : null;
                };
            }
            _directory = Path.GetDirectoryName(path) ?? ".";
            Assembly tests = Code.LoadFromAssemblyPath(path);
            Hosting.GameAsserts.ListenFor(tests);
            return tests;
        }

        // every assembly's schema types register after the assemblies it references, once per process
        private static bool RegisterTypes(Assembly assembly, HashSet<string> seen, List<Assembly> order, out string failure)
        {
            failure = "";
            if (!seen.Add(assembly.GetName().Name ?? "")) return true;
            order.Add(assembly);
            foreach (AssemblyName reference in assembly.GetReferencedAssemblies())
            {
                string name = reference.Name ?? "";
                if (name == "mscorlib" || name == "netstandard" || name.StartsWith("System", StringComparison.Ordinal) || name.StartsWith("Microsoft", StringComparison.Ordinal)) continue;
                Assembly loaded;
                try { loaded = Code.LoadFromAssemblyName(reference); }
                catch (Exception e) when (e is IOException or BadImageFormatException) { continue; }
                if (!RegisterTypes(loaded, seen, order, out failure)) return false;
            }
            MethodInfo? register = assembly.GetType("Jage.Generated.Types", false)?.GetMethod("Register", BindingFlags.Static | BindingFlags.Public | BindingFlags.NonPublic);
            if (register != null && register.Invoke(null, null) is not true)
            {
                failure = "registering the schema types of " + assembly.GetName().Name + " failed (the console names the reason)";
                return false;
            }
            return true;
        }

        private static Type? FindGame(List<Assembly> assemblies)
        {
            foreach (Assembly a in assemblies)
                if (a.GetCustomAttribute<GameAttribute>() is { } game) return game.Game;
            return null;
        }

        // a project reference the compiler dropped (no type of it is used): the game's assembly beside the test assembly
        private static Type? FindGameBeside(string path, List<Assembly> assemblies)
        {
            var seen = new HashSet<string>(assemblies.Select(a => a.GetName().Name ?? ""));
            foreach (string dll in Directory.GetFiles(Path.GetDirectoryName(path) ?? ".", "*.dll").OrderBy(f => f, StringComparer.Ordinal))
            {
                string name = Path.GetFileNameWithoutExtension(dll);
                if (seen.Contains(name) || name.StartsWith("System", StringComparison.Ordinal) || name.StartsWith("Microsoft", StringComparison.Ordinal) || name.StartsWith("Jage", StringComparison.Ordinal)) continue;
                Assembly candidate;
                try { candidate = Load(dll); }
                catch (Exception e) when (e is IOException or BadImageFormatException or FileLoadException) { continue; }
                if (candidate.GetCustomAttribute<GameAttribute>() is not { } game) continue;
                if (!RegisterTypes(candidate, seen, assemblies, out _)) return null;
                return game.Game;
            }
            return null;
        }

        private static string Megabytes(long bytes, string format) => (bytes / 1048576.0).ToString(format, CultureInfo.InvariantCulture) + " MB";

        // the footprint at the end, its peak, and the tests after which it had grown most
        private static void PrintMemory(List<Result> results, List<Memory> memory)
        {
            if (memory.Count == 0 || memory[^1].Bytes == 0) return;
            Console.Out.WriteLine("memory: " + Megabytes(memory[^1].Bytes, "0.0") + " at the end, " + Megabytes(ProfilerRecorder.Memory("footprint-peak"), "0.0") + " at most");
            foreach (int i in Enumerable.Range(0, memory.Count).Where(i => memory[i].Change >= 1 << 20).OrderByDescending(i => memory[i].Change).Take(MostGrown))
                Console.Out.WriteLine("    " + Megabytes(memory[i].Change, "+0.0") + " " + results[i].Name);
        }

        private static void Print(Result r, Memory m)
        {
            TextWriter o = Console.Out;
            string word = r.Status switch { Status.Passed => "PASS", Status.Failed => "FAIL", Status.Inconclusive => "INCONCLUSIVE", _ => "IGNORED" };
            o.WriteLine(word + " " + r.Name + " " + (long)r.Milliseconds + " ms" + (m.Bytes == 0 ? "" : " " + Megabytes(m.Bytes, "0.0") + " " + Megabytes(m.Change, "+0.0;-0.0;+0.0")));
            Indent(o, r.Message, "    ");
            Indent(o, r.Output, "    | ");
            o.Flush();
        }

        private static void Indent(TextWriter o, string text, string prefix)
        {
            if (text.Length == 0) return;
            foreach (string line in text.TrimEnd('\r', '\n').Split('\n')) o.WriteLine(prefix + line.TrimEnd('\r'));
        }

        private static void WriteJson(List<Result> results, List<Memory> memory, int passed, int failed, int ignored, int inconclusive)
        {
            using var stream = new MemoryStream();
            using (var json = new Utf8JsonWriter(stream))
            {
                json.WriteStartObject();
                json.WriteNumber("passed", passed);
                json.WriteNumber("failed", failed);
                json.WriteNumber("ignored", ignored);
                json.WriteNumber("inconclusive", inconclusive);
                json.WriteNumber("memory_peak_bytes", ProfilerRecorder.Memory("footprint-peak"));
                json.WriteStartArray("tests");
                for (int i = 0; i < results.Count; ++i)
                {
                    Result r = results[i];
                    json.WriteStartObject();
                    json.WriteString("name", r.Name);
                    json.WriteString("result", r.Status switch { Status.Passed => "passed", Status.Failed => "failed", Status.Inconclusive => "inconclusive", _ => "ignored" });
                    json.WriteNumber("ms", Math.Round(r.Milliseconds, 1));
                    json.WriteNumber("memory_bytes", memory[i].Bytes);
                    json.WriteNumber("memory_change_bytes", memory[i].Change);
                    json.WriteString("message", r.Message);
                    if (r.Output.Length != 0) json.WriteString("output", r.Output);
                    json.WriteEndObject();
                }
                json.WriteEndArray();
                json.WriteEndObject();
            }
            stream.WriteByte((byte)'\n');
            using Stream stdout = Console.OpenStandardOutput();
            stdout.Write(stream.GetBuffer(), 0, (int)stream.Length);
            stdout.Flush();
        }
    }
}
