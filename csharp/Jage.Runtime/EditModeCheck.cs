// source: own, manual 14 "C# components in Edit Mode"
using System;
using System.Collections.Generic;
using System.Collections.Immutable;
using System.Diagnostics.CodeAnalysis;
using System.IO;
using System.Reflection;
using System.Reflection.Emit;
using System.Reflection.Metadata;
using System.Reflection.Metadata.Ecma335;
using System.Reflection.PortableExecutable;
using System.Text;

namespace Jage.Hosting
{
    /// <summary>Reads what an assembly's Edit Mode setup can reach and names the first call that writes outside the view (manual 14, "Systems in Edit Mode").</summary>
    internal sealed class EditModeCheck
    {
        /// <summary>null when the code may run; marked is false when the assembly names no setup.</summary>
        internal static string? Run(string path, out bool marked)
        {
            var check = new EditModeCheck(Path.GetDirectoryName(Path.GetFullPath(path)) ?? ".");
            return check.Walk(path, out marked);
        }

        /// <summary>The [SceneTool] classes of the assembly that may not run beside the frame, a line each: type, tab, reason; marked is false when it has none.</summary>
        internal static string RunTools(string path, out bool marked)
        {
            var refused = new StringBuilder();
            marked = false;
            // each tool by what it reaches itself
            for (int index = 0; ; ++index)
            {
                var check = new EditModeCheck(Path.GetDirectoryName(Path.GetFullPath(path)) ?? ".") { _beside = true };
                using var scope = new Scope(check);
                var main = check.Load(Path.GetFileNameWithoutExtension(path)) ?? throw new FileNotFoundException("no assembly at " + path);
                TypeDefinitionHandle tool = default;
                int at = 0;
                foreach (var handle in main.Reader.TypeDefinitions)
                    if (check.IsTool(main, handle) && at++ == index) { tool = handle; break; }
                if (tool.IsNil) return refused.ToString();
                marked = true;
                check.Create(new Type(main, tool), null);
                foreach (var m in main.Reader.GetTypeDefinition(tool).GetMethods())
                    if (main.Reader.GetString(main.Reader.GetMethodDefinition(m).Name) == ".ctor") check.Reach(new Method(main, m), null);
                if (check.Follow() is { } reason) refused.Append(check.TypeOf(main, tool).Name).Append('\t').Append(reason.Replace('\n', ' ')).Append('\n');
            }
        }

        private bool _beside;  // on a job without the engine's table: a scene tool's Compute

        private bool IsTool(Module module, TypeDefinitionHandle type)
        {
            foreach (var handle in module.Reader.GetTypeDefinition(type).GetCustomAttributes())
            {
                var ctor = module.Reader.GetCustomAttribute(handle).Constructor;
                if (ctor.Kind == HandleKind.MemberReference && TypeOf(module, module.Reader.GetMemberReference((MemberReferenceHandle)ctor).Parent).Name == "Jage.SceneToolAttribute") return true;
            }
            return false;
        }

        // the engine's types that ask the engine nothing
        private static bool Plain(string type, string method)
        {
            if (type.StartsWith("Jage.Components.", StringComparison.Ordinal)) return true;
            foreach (string name in new[] { "SceneTool", "Vec", "Quat", "Mat2", "Mat3", "Mat4", "Maths", "Color", "Rng", "Noise", "Bounds", "Plane", "Ray", "Rect", "Int2", "Int3", "Int4", "UInt2", "UInt3", "UInt4", "Bool2", "Bool3", "Bool4" })
                if (type.StartsWith("Jage." + name, StringComparison.Ordinal) && !type.StartsWith("Jage.Raycast", StringComparison.Ordinal)) return true;
            return type is "Jage.IComponent" or "Jage.ISchemaType" || type.EndsWith("Attribute", StringComparison.Ordinal) || method is "get_TypeHash" or "get_LayoutHash";
        }

        private sealed class Module
        {
            internal required PEReader File;
            internal required MetadataReader Reader;
            internal readonly Dictionary<string, TypeDefinitionHandle> Types = new();
        }

        // a type by name; Module is null for one of the framework or the engine
        private sealed record Named(string Name, Module? Module, TypeDefinitionHandle Handle, ImmutableArray<Named> Arguments);
        private readonly record struct Method(Module Module, MethodDefinitionHandle Handle);
        private readonly record struct Type(Module Module, TypeDefinitionHandle Handle);

        private readonly string _folder;
        private readonly Dictionary<string, Module?> _modules = new();
        private readonly Dictionary<Method, Method?> _from = new();  // who reached a method first
        private readonly Queue<Method> _open = new();
        private readonly HashSet<Type> _created = new(), _touched = new();
        private readonly HashSet<string> _called = new();
        private static readonly OperandType[] One = new OperandType[256], Two = new OperandType[256];

        static EditModeCheck()
        {
            foreach (var field in typeof(OpCodes).GetFields(BindingFlags.Public | BindingFlags.Static))
                if (field.GetValue(null) is OpCode code) (code.Size == 1 ? One : Two)[(ushort)code.Value & 0xFF] = code.OperandType;
        }

        private EditModeCheck(string folder) { _folder = folder; }

        private void Dispose() { foreach (var m in _modules.Values) m?.File.Dispose(); }
        private readonly ref struct Scope { private readonly EditModeCheck _c; internal Scope(EditModeCheck c) { _c = c; } public void Dispose() => _c.Dispose(); }

        private Module? Load(string name)
        {
            if (_modules.TryGetValue(name, out var known)) return known;
            Module? module = null;
            string path = Path.Combine(_folder, name + ".dll");
            if (name != "Jage.Runtime" && !name.StartsWith("System.", StringComparison.Ordinal) && !name.StartsWith("Microsoft.", StringComparison.Ordinal) && File.Exists(path))
            {
                var file = new PEReader(ImmutableCollectionsMarshalBytes(File.ReadAllBytes(path)));
                module = new Module { File = file, Reader = file.GetMetadataReader() };
                foreach (var handle in module.Reader.TypeDefinitions) module.Types.TryAdd(NameOf(module.Reader, handle), handle);
            }
            _modules[name] = module;
            return module;
        }

        private static ImmutableArray<byte> ImmutableCollectionsMarshalBytes(byte[] bytes) => System.Runtime.InteropServices.ImmutableCollectionsMarshal.AsImmutableArray(bytes);

        private string? Walk(string path, out bool marked)
        {
            marked = false;
            using var scope = new Scope(this);
            var main = Load(Path.GetFileNameWithoutExtension(path)) ?? throw new FileNotFoundException("no assembly at " + path);
            var names = new List<Module> { main };
            foreach (var handle in main.Reader.AssemblyReferences)
                if (Load(main.Reader.GetString(main.Reader.GetAssemblyReference(handle).Name)) is { } other) names.Add(other);
            foreach (var module in names)
                foreach (var handle in module.Reader.GetAssemblyDefinition().GetCustomAttributes())
                {
                    var attribute = module.Reader.GetCustomAttribute(handle);
                    if (attribute.Constructor.Kind != HandleKind.MemberReference) continue;
                    var ctor = module.Reader.GetMemberReference((MemberReferenceHandle)attribute.Constructor);
                    if (TypeOf(module, ctor.Parent).Name != "Jage.EditModeSetupAttribute") continue;
                    marked = true;
                    var blob = module.Reader.GetBlobReader(attribute.Value);
                    blob.ReadUInt16();
                    string text = blob.ReadSerializedString() ?? "";
                    int comma = text.IndexOf(',');
                    string type = comma < 0 ? text : text[..comma];
                    var home = comma < 0 ? module : Load(text[(comma + 1)..].Split(',')[0].Trim()) ?? module;
                    if (!home.Types.TryGetValue(type, out var definition)) return $"the setup {type} is not in the game's assemblies";
                    Create(new Type(home, definition), null);
                    foreach (var m in home.Reader.GetTypeDefinition(definition).GetMethods())
                        if (home.Reader.GetString(home.Reader.GetMethodDefinition(m).Name) == ".ctor") Reach(new Method(home, m), null);
                    return Follow();
                }
            return null;
        }

        private string? Follow()
        {
            while (_open.TryDequeue(out var method))
            {
                var definition = method.Module.Reader.GetMethodDefinition(method.Handle);
                if ((definition.Attributes & MethodAttributes.PinvokeImpl) != 0) return Chain(method, "a native import");
                if (definition.RelativeVirtualAddress == 0) continue;
                string? bad = Read(method, method.Module.File.GetMethodBody(definition.RelativeVirtualAddress).GetILReader());
                if (bad != null) return Chain(method, bad);
            }
            return null;
        }

        private string? Read(Method method, BlobReader il)
        {
            while (il.RemainingBytes > 0)
            {
                byte first = il.ReadByte();
                bool wide = first == 0xFE;
                byte code = wide ? il.ReadByte() : first;
                switch (wide ? Two[code] : One[code])
                {
                    case OperandType.InlineNone: break;
                    case OperandType.ShortInlineBrTarget: case OperandType.ShortInlineI: case OperandType.ShortInlineVar: il.ReadByte(); break;
                    case OperandType.InlineVar: il.ReadInt16(); break;
                    case OperandType.InlineI8: case OperandType.InlineR: il.ReadInt64(); break;
                    case OperandType.InlineSwitch: { int n = il.ReadInt32(); il.Offset += n * 4; break; }
                    case OperandType.InlineSig: return "a call through a function pointer";
                    case OperandType.InlineMethod: case OperandType.InlineField: case OperandType.InlineType: case OperandType.InlineTok:
                    {
                        string? bad = Token(method, MetadataTokens.EntityHandle(il.ReadInt32()), wide ? code is 0x15 or 0x16 : first is 0x73 or 0x8C);
                        if (bad != null) return bad;
                        break;
                    }
                    default: il.ReadInt32(); break;
                }
            }
            return null;
        }

        private string? Token(Method from, EntityHandle token, bool creates)
        {
            var module = from.Module;
            switch (token.Kind)
            {
                case HandleKind.MethodSpecification:
                {
                    var spec = module.Reader.GetMethodSpecification((MethodSpecificationHandle)token);
                    foreach (var argument in spec.DecodeSignature(new Names(this, module), null)) Use(argument, from);
                    return Token(from, spec.Method, creates);
                }
                case HandleKind.MethodDefinition:
                {
                    var handle = (MethodDefinitionHandle)token;
                    var type = new Type(module, module.Reader.GetMethodDefinition(handle).GetDeclaringType());
                    if (creates) Create(type, from);
                    Call(new Method(module, handle), from);
                    return null;
                }
                case HandleKind.MemberReference:
                {
                    var member = module.Reader.GetMemberReference((MemberReferenceHandle)token);
                    string name = module.Reader.GetString(member.Name);
                    if (member.Parent.Kind == HandleKind.MethodDefinition) { Call(new Method(module, (MethodDefinitionHandle)member.Parent), from); return null; }
                    var type = TypeOf(module, member.Parent);
                    Use(type, from, creates);
                    if (member.GetKind() == MemberReferenceKind.Field) return null;
                    var signature = member.DecodeMethodSignature(new Names(this, module), null);
                    if (type.Module == null)
                    {
                        if (_beside && type.Name.StartsWith("Jage.", StringComparison.Ordinal) && !Plain(type.Name, name)) return Short(type.Name) + "." + name + " (Compute runs beside the frame, without the engine)";
                        return Refused(type.Name, name, signature.ParameterTypes.Length > 0 ? signature.ParameterTypes[0].Name : "");
                    }
                    for (Type? at = new Type(type.Module, type.Handle); at is { } t; at = Base(t))
                    {
                        bool found = false;
                        foreach (var m in t.Module.Reader.GetTypeDefinition(t.Handle).GetMethods())
                        {
                            var d = t.Module.Reader.GetMethodDefinition(m);
                            if (t.Module.Reader.GetString(d.Name) != name || d.DecodeSignature(new Names(this, t.Module), null).ParameterTypes.Length != signature.ParameterTypes.Length) continue;
                            found = true;
                            Call(new Method(t.Module, m), from);
                        }
                        if (found) break;
                    }
                    return null;
                }
                case HandleKind.FieldDefinition:
                    Touch(new Type(module, module.Reader.GetFieldDefinition((FieldDefinitionHandle)token).GetDeclaringType()), from);
                    return null;
                case HandleKind.TypeDefinition: case HandleKind.TypeReference: case HandleKind.TypeSpecification:
                    Use(TypeOf(module, token), from, creates);
                    return null;
                default:
                    return null;
            }
        }

        private void Reach(Method method, Method? from)
        {
            if (_from.TryAdd(method, from)) _open.Enqueue(method);
            Touch(new Type(method.Module, method.Module.Reader.GetMethodDefinition(method.Handle).GetDeclaringType()), from);
        }

        private void Call(Method method, Method from)
        {
            Reach(method, from);
            var definition = method.Module.Reader.GetMethodDefinition(method.Handle);
            if ((definition.Attributes & MethodAttributes.Virtual) == 0) return;
            string name = Short(method.Module.Reader.GetString(definition.Name));
            if (!_called.Add(name)) return;
            foreach (var type in new List<Type>(_created)) Overrides(type, from);
        }

        private void Touch(Type type, Method? from)
        {
            if (!_touched.Add(type)) return;
            foreach (var m in type.Module.Reader.GetTypeDefinition(type.Handle).GetMethods())
                if (type.Module.Reader.GetString(type.Module.Reader.GetMethodDefinition(m).Name) == ".cctor") Reach(new Method(type.Module, m), from);
        }

        private void Use(Named type, Method from, bool creates = true)
        {
            if (type.Module != null)
            {
                Touch(new Type(type.Module, type.Handle), from);
                if (creates) Create(new Type(type.Module, type.Handle), from);
            }
            foreach (var argument in type.Arguments) Use(argument, from);
        }

        private void Create(Type type, Method? from)
        {
            if (_created.Add(type)) Overrides(type, from);
        }

        // the virtual methods of a created type that run: called by the game's name for them, or known to the framework or the engine
        private void Overrides(Type type, Method? from)
        {
            for (Type? at = type; at is { } t; at = Base(t))
                foreach (var m in t.Module.Reader.GetTypeDefinition(t.Handle).GetMethods())
                {
                    var definition = t.Module.Reader.GetMethodDefinition(m);
                    if ((definition.Attributes & MethodAttributes.Virtual) == 0 || (definition.Attributes & MethodAttributes.Abstract) != 0) continue;
                    string name = Short(t.Module.Reader.GetString(definition.Name));
                    if (_called.Contains(name) || !Own(type, t, name)) Reach(new Method(t.Module, m), from);
                }
        }

        // the game itself declares the slot: a base type or an interface of its own has a method of that name
        private bool Own(Type type, Type holder, string name)
        {
            bool outside = false;  // an interface of the framework or the engine may own it
            for (Type? at = type; at is { } t; at = Base(t))
            {
                if (t != holder && Declares(t, name)) return true;
                foreach (var i in t.Module.Reader.GetTypeDefinition(t.Handle).GetInterfaceImplementations())
                {
                    var named = TypeOf(t.Module, t.Module.Reader.GetInterfaceImplementation(i).Interface);
                    if (named.Module == null) outside = true;
                    else if (Declares(new Type(named.Module, named.Handle), name)) return true;
                }
            }
            if (outside) return false;
            foreach (var m in holder.Module.Reader.GetTypeDefinition(holder.Handle).GetMethods())
            {
                var definition = holder.Module.Reader.GetMethodDefinition(m);
                if (Short(holder.Module.Reader.GetString(definition.Name)) == name) return (definition.Attributes & (MethodAttributes.NewSlot | MethodAttributes.Final)) == MethodAttributes.NewSlot;
            }
            return false;
        }

        private static bool Declares(Type type, string name)
        {
            foreach (var m in type.Module.Reader.GetTypeDefinition(type.Handle).GetMethods())
            {
                var definition = type.Module.Reader.GetMethodDefinition(m);
                if ((definition.Attributes & MethodAttributes.Virtual) != 0 && Short(type.Module.Reader.GetString(definition.Name)) == name) return true;
            }
            return false;
        }

        private Type? Base(Type type)
        {
            var parent = type.Module.Reader.GetTypeDefinition(type.Handle).BaseType;
            if (parent.IsNil) return null;
            var named = TypeOf(type.Module, parent);
            return named.Module != null ? new Type(named.Module, named.Handle) : null;
        }

        private static string Short(string name) => name[(name.LastIndexOf('.') + 1)..];

        // why the framework's method may not run in Edit Mode, null when it may
        private static string? Refused(string type, string method, string firstParameter)
        {
            bool Named(params string[] names) => Array.IndexOf(names, method) >= 0;
            bool Starts(params string[] names) => Array.Exists(names, n => method.StartsWith(n, StringComparison.Ordinal));
            string call = Short(type) + "." + method;
            switch (type)
            {
                case "System.IO.File":
                    return Named("Exists", "OpenRead", "OpenText", "ResolveLinkTarget", "GetAttributes", "GetUnixFileMode") || Starts("ReadAll", "ReadLines", "GetLast", "GetCreation") ? null : call;
                case "System.IO.Directory":
                    return Named("Exists", "GetParent", "GetDirectoryRoot", "GetLogicalDrives", "GetCurrentDirectory", "GetFiles", "GetDirectories", "GetFileSystemEntries", "ResolveLinkTarget") || Starts("Enumerate", "GetLast", "GetCreation") ? null : call;
                case "System.IO.FileInfo": case "System.IO.DirectoryInfo": case "System.IO.FileSystemInfo":
                    return Starts("Create", "Delete", "MoveTo", "CopyTo", "Append", "Replace", "Encrypt", "Decrypt", "set_", "SetAccess") || Named("Open", "OpenWrite") ? call : null;
                case "System.IO.FileStream":
                    return method == ".ctor" ? "new FileStream (File.OpenRead reads)" : null;
                case "System.IO.StreamWriter":
                    return method == ".ctor" && firstParameter == "System.String" ? "new StreamWriter of a file" : null;
                case "System.Xml.Linq.XDocument": case "System.Xml.Linq.XElement": case "System.Xml.Linq.XStreamingElement": case "System.Xml.XmlDocument":
                    return method == "Save" && firstParameter == "System.String" ? call + " to a file" : null;
                case "System.Xml.XmlWriter":
                    return method == "Create" && firstParameter == "System.String" ? call + " of a file" : null;
                case "System.Xml.XmlTextWriter":
                    return method == ".ctor" && firstParameter == "System.String" ? "new XmlTextWriter of a file" : null;
                case "System.IO.Compression.ZipFile": case "System.IO.Compression.ZipFileExtensions": case "System.Formats.Tar.TarFile":
                    return method == "OpenRead" ? null : call;
                case "System.Threading.Tasks.Task": case "System.Threading.Tasks.Task`1":
                    return Named("Run", "Start", "ContinueWith") ? call : null;
                case "System.Threading.Tasks.TaskFactory": case "System.Threading.Tasks.TaskFactory`1":
                    return Starts("StartNew", "ContinueWhen", "FromAsync") ? call : null;
                case "Jage.Jobs":
                    return Starts("Schedule") ? call + " (Jobs.ParallelFor runs on the frame)" : null;
                case "System.IO.RandomAccess":
                    return Starts("Write", "SetLength", "Flush") ? call : null;
                case "System.IO.FileSystemWatcher": case "System.Threading.Thread" when method is ".ctor" or "Start" or "UnsafeStart":
                case "System.Threading.ThreadPool": case "System.Threading.Timer": case "System.Threading.PeriodicTimer": case "System.Threading.Tasks.Parallel":
                case "System.Activator" when method == "CreateInstance" && firstParameter.Length != 0:
                case "System.Reflection.MethodBase" when method == "Invoke": case "System.Reflection.MethodInfo" when method is "Invoke" or "CreateDelegate":
                case "System.Reflection.ConstructorInfo" when method == "Invoke": case "System.Reflection.Assembly" when method.StartsWith("Load", StringComparison.Ordinal):
                case "System.Delegate" when method is "DynamicInvoke" or "CreateDelegate": case "System.Type" when method == "InvokeMember":
                case "System.Reflection.PropertyInfo" when method is "SetValue" or "GetValue": case "System.Reflection.FieldInfo" when method == "SetValue":
                case "System.Linq.ParallelEnumerable":
                case "System.Environment" when method is "Exit" or "FailFast" or "SetEnvironmentVariable" or "set_CurrentDirectory":
                case "System.Runtime.InteropServices.NativeLibrary": case "System.Runtime.InteropServices.Marshal" when method.StartsWith("GetDelegateFor", StringComparison.Ordinal):
                case "System.Diagnostics.Process": case "System.Diagnostics.ProcessStartInfo":
                    return call;
            }
            if (type.StartsWith("System.Runtime.CompilerServices.", StringComparison.Ordinal) && Named("AwaitOnCompleted", "AwaitUnsafeOnCompleted", "OnCompleted", "UnsafeOnCompleted")) return "await";
            foreach (string space in new[] { "System.Net.", "System.IO.MemoryMappedFiles.", "System.IO.Pipes.", "System.IO.IsolatedStorage.", "System.Reflection.Emit.", "System.Runtime.Loader.", "System.Timers.", "Microsoft.Win32." })
                if (type.StartsWith(space, StringComparison.Ordinal)) return call;
            return null;
        }

        private string Chain(Method method, string call)
        {
            var parts = new List<string> { call };
            for (Method? at = method; at is { } m; at = _from[m])
            {
                var definition = m.Module.Reader.GetMethodDefinition(m.Handle);
                parts.Add(Short(NameOf(m.Module.Reader, definition.GetDeclaringType())) + "." + m.Module.Reader.GetString(definition.Name));
            }
            parts.Reverse();
            if (parts.Count > 7) parts.RemoveRange(3, parts.Count - 7);
            return string.Join(" > ", parts);
        }

        private static string NameOf(MetadataReader reader, TypeDefinitionHandle handle)
        {
            var type = reader.GetTypeDefinition(handle);
            string name = reader.GetString(type.Name);
            var outer = type.GetDeclaringType();
            if (!outer.IsNil) return NameOf(reader, outer) + "+" + name;
            string space = reader.GetString(type.Namespace);
            return space.Length == 0 ? name : space + "." + name;
        }

        private Named TypeOf(Module module, EntityHandle handle)
        {
            switch (handle.Kind)
            {
                case HandleKind.TypeDefinition:
                    return new Named(NameOf(module.Reader, (TypeDefinitionHandle)handle), module, (TypeDefinitionHandle)handle, ImmutableArray<Named>.Empty);
                case HandleKind.TypeSpecification:
                    return module.Reader.GetTypeSpecification((TypeSpecificationHandle)handle).DecodeSignature(new Names(this, module), null);
                case HandleKind.TypeReference:
                {
                    var reference = module.Reader.GetTypeReference((TypeReferenceHandle)handle);
                    string name = module.Reader.GetString(reference.Name), space = module.Reader.GetString(reference.Namespace);
                    Module? home = null;
                    if (reference.ResolutionScope.Kind == HandleKind.TypeReference)
                    {
                        var outer = TypeOf(module, reference.ResolutionScope);
                        name = outer.Name + "+" + name;
                        home = outer.Module;
                    }
                    else
                    {
                        if (space.Length != 0) name = space + "." + name;
                        if (reference.ResolutionScope.Kind == HandleKind.AssemblyReference)
                            home = Load(module.Reader.GetString(module.Reader.GetAssemblyReference((AssemblyReferenceHandle)reference.ResolutionScope).Name));
                    }
                    return home != null && home.Types.TryGetValue(name, out var found) ? new Named(name, home, found, ImmutableArray<Named>.Empty) : new Named(name, null, default, ImmutableArray<Named>.Empty);
                }
                default:
                    return Unknown("");
            }
        }

        private static Named Unknown(string name) => new(name, null, default, ImmutableArray<Named>.Empty);

        private sealed class Names : ISignatureTypeProvider<Named, object?>
        {
            private readonly EditModeCheck _check;
            private readonly Module _module;
            internal Names(EditModeCheck check, Module module) { _check = check; _module = module; }
            private static Named Of(Named element) => new("", null, default, ImmutableArray.Create(element));
            public Named GetPrimitiveType(PrimitiveTypeCode code) => Unknown("System." + code);
            public Named GetTypeFromDefinition(MetadataReader reader, TypeDefinitionHandle handle, byte raw) => _check.TypeOf(_module, handle);
            public Named GetTypeFromReference(MetadataReader reader, TypeReferenceHandle handle, byte raw) => _check.TypeOf(_module, handle);
            public Named GetTypeFromSpecification(MetadataReader reader, object? context, TypeSpecificationHandle handle, byte raw) => _check.TypeOf(_module, handle);
            public Named GetSZArrayType(Named element) => Of(element);
            public Named GetArrayType(Named element, ArrayShape shape) => Of(element);
            public Named GetByReferenceType(Named element) => element;
            public Named GetPointerType(Named element) => element;
            public Named GetPinnedType(Named element) => element;
            public Named GetModifiedType(Named modifier, Named unmodified, bool required) => unmodified;
            public Named GetFunctionPointerType(MethodSignature<Named> signature) => Unknown("");
            public Named GetGenericMethodParameter(object? context, int index) => Unknown("");
            public Named GetGenericTypeParameter(object? context, int index) => Unknown("");
            public Named GetGenericInstantiation(Named generic, ImmutableArray<Named> arguments) => generic with { Arguments = arguments };
        }
    }
}
