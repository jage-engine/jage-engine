// source: own, manual 22 "Tools"
using System;
using System.Collections.Generic;
using System.Diagnostics.CodeAnalysis;
using System.IO;
using System.Reflection;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Runtime.Loader;
using System.Text;
using System.Text.Json;

namespace Jage
{
    /// <summary>A static method the editor's Tools menu, `jage tool run` and the MCP tool `tools.run` call without a world (manual 22, "Tools").</summary>
    [AttributeUsage(AttributeTargets.Method, AllowMultiple = false, Inherited = false)]
    public sealed class ToolAttribute : Attribute
    {
        public ToolAttribute(string name) { Name = name; }
        /// <summary>the menu path, "My Game/Export voice list": what the Tools menu shows and `jage tool run` takes</summary>
        public string Name { get; }
        public string Description { get; init; } = "";
    }

    /// <summary>What a running tool may ask: its project, its arguments and the game assembly it was found with.</summary>
    public static class ToolRun
    {
        public static bool IsRunning { get; internal set; }
        public static string Name { get; internal set; } = "";
        public static string ProjectPath { get; internal set; } = "";
        public static IReadOnlyList<string> Arguments { get; internal set; } = Array.Empty<string>();
        public static Assembly? GameAssembly { get; internal set; }

        // the text of a world service's refusal: a tool says so, a game or test without a world keeps its own words
        internal static string NoWorld(string text) => IsRunning
            ? "the tool '" + Name + "' runs without a world: World.Default and the services that take a world need a running game (jage play) or a test (jage script test); a tool reaches the project's files, its assets and the services that take no world"
            : text;
    }
}

namespace Jage.Hosting
{
    /// <summary>The entry `jage tool`, the editor's tools.* commands and their MCP twins call: finds [Tool] methods and runs one.</summary>
    public static unsafe class ToolRunner
    {
        private sealed class ToolContext : AssemblyLoadContext
        {
            private readonly string _dir;
            public ToolContext(string dir) : base("tools", isCollectible: true) { _dir = dir; }

            [UnconditionalSuppressMessage("Trimming", "IL2026", Justification = "CoreCLR hosting only; NativeAOT links games statically")]
            protected override Assembly? Load(AssemblyName name)
            {
                if (name.Name == "Jage.Runtime") return null;
                string path = Path.Combine(_dir, name.Name + ".dll");
                if (!File.Exists(path)) return null;
                using var asm = new MemoryStream(File.ReadAllBytes(path));
                string pdb = Path.ChangeExtension(path, ".pdb");
                if (!File.Exists(pdb)) return LoadFromStream(asm);
                using var sym = new MemoryStream(File.ReadAllBytes(pdb));
                return LoadFromStream(asm, sym);
            }
        }

        private sealed class Found
        {
            public required string Name;
            public required string Description;
            public required MethodInfo Method;
            public required bool TakesArguments;
            public string FullName => Method.DeclaringType?.FullName + "." + Method.Name;
            public string Assembly => Method.Module.Assembly.GetName().Name ?? "";
        }

        private sealed class Options
        {
            public string Assembly = "";
            public string Project = "";
            public string? Run;
            public string Result = "";
            public bool Capture;
            public readonly List<string> Arguments = new();
        }

        /// <summary>NUL-separated UTF-8 options; returns the tool's exit code, 1 when it threw, 2 when nothing ran (the result file says why)</summary>
        [UnmanagedCallersOnly]
        [RequiresUnreferencedCode("loads game code")]
        public static int Run(byte* utf8, int length)
        {
            var options = new Options();
            var result = new Result();
            try
            {
                // every element ends in a NUL, so an empty last argument stays an argument
                string text = utf8 == null || length <= 0 ? "" : Encoding.UTF8.GetString(utf8, length);
                if (text.EndsWith('\0')) text = text[..^1];
                string[] args = text.Length == 0 ? Array.Empty<string>() : text.Split('\0');
                if (!Parse(args, options, out string problem)) result.Error = problem;
                else Execute(options, result);
                if (options.Result.Length != 0) WriteResult(options.Result, result);
                return result.Code;
            }
            catch (Exception e)
            {
                return Failed(options, result, e);
            }
        }

        // an exception must not leave an [UnmanagedCallersOnly] entry: that ends the editor or the MCP server
        private static int Failed(Options options, Result result, Exception e)
        {
            var failed = new Result { Code = 2, Tool = result.Tool, Error = "the tool runner failed: " + e };
            try
            {
                if (options.Result.Length != 0) WriteResult(options.Result, failed);
            }
            catch (Exception)
            {
                // the caller reports the missing result file
            }
            return failed.Code;
        }

        private sealed class Result
        {
            public int Code = 2;
            public string Error = "";
            public string Output = "";
            public string Tool = "";
            public (string Id, string Rule, uint Seed)? Bank;
            public List<Found> Tools = new();
            public List<string> Problems = new();
        }

        private static bool Parse(string[] args, Options o, out string problem)
        {
            problem = "";
            for (int i = 0; i < args.Length; ++i)
            {
                string name = args[i];
                string? value = i + 1 < args.Length ? args[i + 1] : null;
                switch (name)
                {
                    case "--": for (++i; i < args.Length; ++i) o.Arguments.Add(args[i]); break;
                    case "--capture": o.Capture = true; break;
                    case "--assembly" when value != null: o.Assembly = value; ++i; break;
                    case "--project" when value != null: o.Project = value; ++i; break;
                    case "--run" when value != null: o.Run = value; ++i; break;
                    case "--result" when value != null: o.Result = value; ++i; break;
                    default:
                        problem = "unknown or incomplete argument '" + name + "' (--assembly <path> --project <dir> [--run <name>] [--result <file>] [--capture] [-- <args>])";
                        return false;
                }
            }
            if (o.Assembly.Length == 0) { problem = "--assembly <path> is required"; return false; }
            return true;
        }

        [RequiresUnreferencedCode("loads game code")]
        private static void Execute(Options o, Result result)
        {
            string path = Path.GetFullPath(o.Assembly);
            if (!File.Exists(path))
            {
                result.Error = "no game assembly at " + path;
                return;
            }
            var context = new ToolContext(Path.GetDirectoryName(path) ?? ".");
            try
            {
                Assembly game = context.LoadFromAssemblyName(new AssemblyName(Path.GetFileNameWithoutExtension(path)));
                foreach (Assembly a in Candidates(context, game, path)) Discover(a, result);
                Duplicates(result);
                result.Tools.Sort((a, b) => string.CompareOrdinal(a.Name, b.Name));
                if (o.Run == null)
                {
                    result.Code = 0;
                    return;
                }
                Found? tool = Pick(o.Run, result);
                if (tool == null) return;
                result.Tool = tool.Name;
                Invoke(tool, game, o, result);
            }
            finally
            {
                Host.LetGo(context);
            }
        }

        // the game first, then every library beside it that builds on Jage.Runtime: packages and project references
        [RequiresUnreferencedCode("loads game code")]
        private static List<Assembly> Candidates(ToolContext context, Assembly game, string path)
        {
            var list = new List<Assembly> { game };
            string own = game.GetName().Name ?? "";
            var files = Directory.GetFiles(Path.GetDirectoryName(path) ?? ".", "*.dll");
            Array.Sort(files, StringComparer.Ordinal);
            foreach (string dll in files)
            {
                string name = Path.GetFileNameWithoutExtension(dll);
                if (name == own || name == "Jage.Runtime" || name == "Jage.Testing" || name.StartsWith("System.", StringComparison.Ordinal) || name.StartsWith("Microsoft.", StringComparison.Ordinal)) continue;
                Assembly candidate;
                try { candidate = context.LoadFromAssemblyName(new AssemblyName(name)); }
                catch (Exception e) when (e is IOException or BadImageFormatException or FileLoadException) { continue; }
                foreach (AssemblyName reference in candidate.GetReferencedAssemblies())
                {
                    if (reference.Name != "Jage.Runtime") continue;
                    list.Add(candidate);
                    break;
                }
            }
            return list;
        }

        [RequiresUnreferencedCode("reads game types")]
        private static void Discover(Assembly assembly, Result result)
        {
            Type?[] types;
            try { types = assembly.GetTypes(); }
            catch (ReflectionTypeLoadException e) { types = e.Types; }
            const BindingFlags all = BindingFlags.Public | BindingFlags.NonPublic | BindingFlags.Static | BindingFlags.Instance | BindingFlags.DeclaredOnly;
            foreach (Type? type in types)
            {
                if (type == null) continue;
                foreach (MethodInfo method in type.GetMethods(all))
                {
                    ToolAttribute? mark = method.GetCustomAttribute<ToolAttribute>();
                    if (mark == null) continue;
                    string where = type.FullName + "." + method.Name + " (" + assembly.GetName().Name + ")";
                    ParameterInfo[] parameters = method.GetParameters();
                    bool takesArguments = parameters.Length == 1 && parameters[0].ParameterType == typeof(string[]);
                    if (!method.IsStatic || method.ContainsGenericParameters || type.ContainsGenericParameters || (parameters.Length != 0 && !takesArguments) ||
                        (method.ReturnType != typeof(void) && method.ReturnType != typeof(int)))
                    {
                        result.Problems.Add(where + ": a [Tool] method is static and not generic, returns void or int and takes nothing or a string[]");
                        continue;
                    }
                    if (string.IsNullOrWhiteSpace(mark.Name))
                    {
                        result.Problems.Add(where + ": [Tool] needs a name");
                        continue;
                    }
                    result.Tools.Add(new Found { Name = mark.Name, Description = mark.Description, Method = method, TakesArguments = takesArguments });
                }
            }
        }

        private static void Duplicates(Result result)
        {
            var seen = new Dictionary<string, Found>(StringComparer.Ordinal);
            foreach (Found f in result.Tools)
            {
                if (seen.TryGetValue(f.Name, out Found? first)) result.Problems.Add("two [Tool] methods are named '" + f.Name + "': " + first.FullName + " (" + first.Assembly + ") and " + f.FullName + " (" + f.Assembly + ")");
                else seen.Add(f.Name, f);
            }
        }

        // by its [Tool] name, or by the method's full name as -executeMethod takes it
        private static Found? Pick(string name, Result result)
        {
            var hits = result.Tools.FindAll(f => f.Name == name);
            if (hits.Count == 0) hits = result.Tools.FindAll(f => f.FullName == name);
            if (hits.Count == 1) return hits[0];
            if (hits.Count == 0) result.Error = "no tool is named '" + name + "' (`jage tool list` names them)";
            else result.Error = "'" + name + "' names " + hits.Count + " tools: " + string.Join(", ", hits.ConvertAll(f => f.FullName + " (" + f.Assembly + ")"));
            return null;
        }

        [RequiresUnreferencedCode("calls game code")]
        private static void Invoke(Found tool, Assembly game, Options o, Result result)
        {
            TextWriter stdout = Console.Out, stderr = Console.Error;
            var captured = new StringWriter { NewLine = "\n" };  // one line end on every platform
            TextWriter sink = TextWriter.Synchronized(captured);
            if (o.Capture)
            {
                Console.SetOut(sink);
                Console.SetError(sink);
            }
            ToolRun.Name = tool.Name;
            ToolRun.ProjectPath = o.Project.Length != 0 ? Path.GetFullPath(o.Project) : "";
            ToolRun.Arguments = o.Arguments.ToArray();
            ToolRun.GameAssembly = game;
            WaterBanks.Pending = null;
            WaterBanks.InEditor = o.Capture;
            ToolRun.IsRunning = true;
            try
            {
                object?[]? args = tool.TakesArguments ? new object?[] { o.Arguments.ToArray() } : null;
                object? value = tool.Method.Invoke(null, BindingFlags.DoNotWrapExceptions, null, args, null);
                result.Code = value is int code ? code : 0;
            }
            catch (Exception e)
            {
                result.Code = 1;
                result.Error = "the tool '" + tool.Name + "' threw " + Trace(e);
            }
            finally
            {
                if (result.Code == 0) result.Bank = WaterBanks.Pending;
                WaterBanks.Pending = null;
                WaterBanks.InEditor = false;
                ToolRun.IsRunning = false;
                ToolRun.Name = "";
                ToolRun.ProjectPath = "";
                ToolRun.Arguments = Array.Empty<string>();
                ToolRun.GameAssembly = null;
                Console.Out.Flush();
                Console.Error.Flush();
                if (o.Capture)
                {
                    Console.SetOut(stdout);
                    Console.SetError(stderr);
                    result.Output = captured.ToString();
                }
            }
        }

        // the exception as it prints, without the frames of the runner's reflection call under the tool
        private static string Trace(Exception e)
        {
            var kept = new List<string>();
            foreach (string line in e.ToString().Split('\n'))
            {
                string at = line.TrimStart();
                if (at.StartsWith("at System.Reflection.", StringComparison.Ordinal) || at.StartsWith("at Jage.Hosting.ToolRunner.", StringComparison.Ordinal)) continue;
                kept.Add(line.TrimEnd('\r'));
            }
            return string.Join("\n", kept);
        }

        private static void WriteResult(string file, Result result)
        {
            using var stream = new MemoryStream();
            using (var json = new Utf8JsonWriter(stream))
            {
                json.WriteStartObject();
                json.WriteNumber("exit_code", result.Code);
                json.WriteString("tool", result.Tool);
                json.WriteString("error", result.Error);
                json.WriteString("output", result.Output);
                if (result.Bank is { } bank)
                {
                    json.WriteStartObject("bank");
                    json.WriteString("id", bank.Id);
                    json.WriteString("rule", bank.Rule);
                    json.WriteNumber("seed", bank.Seed);
                    json.WriteEndObject();
                }
                json.WriteStartArray("tools");
                foreach (Found f in result.Tools)
                {
                    json.WriteStartObject();
                    json.WriteString("name", f.Name);
                    json.WriteString("method", f.FullName);
                    json.WriteString("assembly", f.Assembly);
                    json.WriteString("description", f.Description);
                    json.WriteBoolean("arguments", f.TakesArguments);
                    json.WriteEndObject();
                }
                json.WriteEndArray();
                json.WriteStartArray("problems");
                foreach (string p in result.Problems) json.WriteStringValue(p);
                json.WriteEndArray();
                json.WriteEndObject();
            }
            File.WriteAllBytes(file, stream.ToArray());
        }
    }
}
