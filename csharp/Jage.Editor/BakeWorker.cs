// source: own, manual 28 "Bake steps in C#"
using System;
using System.Buffers.Binary;
using System.Collections.Generic;
using System.Globalization;
using System.IO;
using System.Reflection;
using System.Reflection.Emit;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Runtime.Loader;
using System.Text;
using System.Text.Json;

namespace Jage.Editor
{
    public sealed partial class EditorRegistration
    {
        private sealed class BakeUnit : AssemblyLoadContext
        {
            private readonly string _folder;

            internal BakeUnit(string folder) => _folder = folder;

            protected override Assembly? Load(AssemblyName name)
            {
                if (name.Name is "Jage.Runtime" or "Jage.Editor") return null;
                string path = Path.Combine(_folder, name.Name + ".dll");
                return File.Exists(path) ? LoadFromAssemblyPath(path) : null;
            }
        }

        /// <summary>Build worker entry. The first call describes the requested steps. Each run gets a fresh process.</summary>
        [UnmanagedCallersOnly]
        public static unsafe int Bake(byte* data, int length)
        {
            try
            {
                CultureInfo.CurrentCulture = CultureInfo.InvariantCulture;
                CultureInfo.CurrentUICulture = CultureInfo.InvariantCulture;
                using var input = JsonDocument.Parse(Encoding.UTF8.GetString(data, length));
                var request = input.RootElement;
                string path = request.GetProperty("assembly").GetString()!;
                var unit = new BakeUnit(Path.GetDirectoryName(path)!);
                var assembly = unit.LoadFromAssemblyPath(path);
                var entries = assembly.GetType("Jage.Generated.EditorEntries")?.GetMethod("FindBake");
                var find = entries?.CreateDelegate<Func<string, Action<BakeContext>?>>();
                using var output = File.Create("result.json");
                using var json = new Utf8JsonWriter(output);
                json.WriteStartArray();
                foreach (var item in request.GetProperty("commands").EnumerateArray())
                {
                    string name = item.GetString()!;
                    var call = find?.Invoke(name);
                    if (call == null) throw new InvalidOperationException($"No [BakeStep(\"{name}\")] in editor/. Check settings.build.bake_steps.");
                    var step = call.Method.GetCustomAttribute<BakeStepAttribute>()!;
                    string inputs = request.GetProperty("inputs").GetString()!;
                    if (step.Inputs == null || step.Outputs == null)
                    {
                        string property = step.Inputs == null ? nameof(step.Inputs) : nameof(step.Outputs);
                        throw new InvalidOperationException($"{call.Method.DeclaringType}.{call.Method.Name}: {property} must be a list of file names.");
                    }
                    var context = new BakeContext(step, inputs);
                    if (inputs.Length != 0)
                    {
                        BakeChecks.Check(call.Method, unit);
                        call(context);
                        context.Finish();
                    }
                    json.WriteStartObject();
                    json.WriteString("command", name);
                    json.WriteStartArray("inputs");
                    foreach (string file in context.Inputs) json.WriteStringValue(file);
                    json.WriteEndArray();
                    json.WriteStartArray("outputs");
                    foreach (string file in context.Outputs) json.WriteStringValue(file);
                    json.WriteEndArray();
                    json.WriteEndObject();
                }
                json.WriteEndArray();
                return 0;
            }
            catch (Exception error)
            {
                try
                {
                    string text = Describe(error);
                    File.WriteAllText("failure.txt", text.Length > 1300 ? text[..648] + "..." + text[^648..] : text);
                }
                catch (Exception) { return 2; }
                return 1;
            }
        }
    }

    // Follow the calls of this step, including helpers in the game and method groups passed to other methods.
    internal static class BakeChecks
    {
        private static readonly Dictionary<short, OperandType> Operands = new();

        static BakeChecks()
        {
            foreach (var field in typeof(OpCodes).GetFields(BindingFlags.Static | BindingFlags.Public))
                if (field.GetValue(null) is OpCode op) Operands[op.Value] = op.OperandType;
        }

        private static string? Refusal(MemberInfo member, string literal)
        {
            string? type = member.DeclaringType?.FullName;
            string name = member.Name;
            return type switch
            {
                "System.DateTime" or "System.DateTimeOffset" when name is "get_Now" or "get_UtcNow" or "get_Today" => "Use BakeContext.UtcNow.",
                "System.TimeProvider" or "System.Diagnostics.Stopwatch" or "System.TimeZoneInfo" => "Use BakeContext.UtcNow.",
                "System.Guid" when name.StartsWith("New", StringComparison.Ordinal) || name == "CreateVersion7" => "Use BakeContext.Random.",
                "System.Random" or "System.Security.Cryptography.RandomNumberGenerator" => "Use BakeContext.Random.",
                "System.IO.File" or "System.IO.Directory" or "System.IO.FileStream" or "System.IO.FileInfo" or "System.IO.DirectoryInfo" or
                "System.IO.FileSystemInfo" or "System.IO.RandomAccess" or "System.IO.MemoryMappedFiles.MemoryMappedFile" =>
                    $"Declare the file '{literal}' and use BakeContext.Read or Write.",
                "System.IO.StreamReader" or "System.IO.StreamWriter" when member is ConstructorInfo ctor && ctor.GetParameters()[0].ParameterType == typeof(string)
                    => $"Declare the file '{literal}' and use BakeContext.Read or Write.",
                "System.Environment" => "Use a declared input instead of the host environment.",
                _ => null
            };
        }

        internal static void Check(MethodInfo entry, AssemblyLoadContext unit)
        {
            var pending = new Stack<MethodBase>();
            var seen = new HashSet<(Module, int)>();
            var constructed = new HashSet<Type>();
            void Inspect(Type? type)
            {
                const BindingFlags flags = BindingFlags.Public | BindingFlags.NonPublic | BindingFlags.Instance | BindingFlags.Static | BindingFlags.DeclaredOnly;
                while (type != null && AssemblyLoadContext.GetLoadContext(type.Assembly) == unit && constructed.Add(type))
                {
                    foreach (var member in type.GetMethods(flags)) pending.Push(member);
                    if (type.TypeInitializer is { } start) pending.Push(start);
                    type = type.BaseType;
                }
            }

            pending.Push(entry);
            while (pending.TryPop(out var method))
            {
                if (!seen.Add((method.Module, method.MetadataToken))) continue;
                if (method.GetCustomAttribute<StateMachineAttribute>() is { } state) Inspect(state.StateMachineType);
                if (method.DeclaringType?.TypeInitializer is { } init) pending.Push(init);
                if (method.GetMethodBody()?.GetILAsByteArray() is not byte[] body) continue;
                string literal = "";
                ReadOnlySpan<byte> code = body;
                while (!code.IsEmpty)
                {
                    short opcode = code[0] == 0xfe ? BinaryPrimitives.ReadInt16BigEndian(code) : code[0];
                    code = code[(code[0] == 0xfe ? 2 : 1)..];
                    var kind = Operands[opcode];
                    int size = kind switch
                    {
                        OperandType.InlineNone => 0,
                        OperandType.ShortInlineBrTarget or OperandType.ShortInlineI or OperandType.ShortInlineVar => 1,
                        OperandType.InlineVar => 2,
                        OperandType.InlineI8 or OperandType.InlineR => 8,
                        OperandType.InlineSwitch => checked(4 + 4 * BinaryPrimitives.ReadInt32LittleEndian(code)),
                        _ => 4
                    };
                    if (kind == OperandType.InlineString) literal = method.Module.ResolveString(BinaryPrimitives.ReadInt32LittleEndian(code));
                    if (opcode == OpCodes.Initobj.Value)
                        Inspect(method.Module.ResolveType(BinaryPrimitives.ReadInt32LittleEndian(code),
                            method.DeclaringType?.GetGenericArguments(), method.IsGenericMethod ? method.GetGenericArguments() : null));
                    if (kind is OperandType.InlineMethod or OperandType.InlineField)
                    {
                        var member = method.Module.ResolveMember(BinaryPrimitives.ReadInt32LittleEndian(code),
                            method.DeclaringType?.GetGenericArguments(), method.IsGenericMethod ? method.GetGenericArguments() : null)!;
                        // Iterator bookkeeping records the creating thread so GetEnumerator can reuse the object.
                        bool iteratorThread = member.DeclaringType == typeof(Environment) && member.Name == "get_CurrentManagedThreadId" &&
                            method.DeclaringType is { } owner && owner.IsDefined(typeof(CompilerGeneratedAttribute), false) &&
                            typeof(System.Collections.IEnumerator).IsAssignableFrom(owner);
                        if (!iteratorThread && Refusal(member, literal) is string why)
                            throw new InvalidOperationException($"{method.Name} uses {member.DeclaringType}.{member.Name}. {why}");
                        if (AssemblyLoadContext.GetLoadContext(member.Module.Assembly) == unit)
                        {
                            if (member is ConstructorInfo) Inspect(member.DeclaringType);
                            if (member is MethodBase target) pending.Push(target);
                            else if (member.DeclaringType?.TypeInitializer is { } start) pending.Push(start);
                        }
                    }
                    code = code[size..];
                }
            }
        }
    }
}
